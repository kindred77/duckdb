#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/selfevol/evaluation/kernel_evaluation.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"

namespace duckdb {
namespace selfevol {

struct KernelCatalog::ReplayWindow {
	WorkloadProfile profile;
};

void KernelCatalog::Commit(const Program &graph, idx_t version, const FilterWork &work) {
	lock_guard<mutex> lock(guard);
	if (!replay) {
		replay = make_shared_ptr<ReplayWindow>();
	}
	replay->profile.Merge(graph, version, work);
}

MaintenanceReport KernelCatalog::RunMaintenance(ClientContext &context, MaintenanceSource source,
                                                std::optional<idx_t> reuse_limit, MaintenanceLimits limits,
                                                const DirectReplay &probe) {
	if (Get(context, family).get() != this) {
		throw InvalidInputException("Foreign maintenance context");
	}
	MaintenanceReport report;
	report.limits = limits;
	if ((limits.max_wall_ns && !*limits.max_wall_ns) ||
	    (limits.max_worker_cpu_ns && (!pages || !*limits.max_worker_cpu_ns)) ||
	    (limits.max_worker_rss && (!pages || !*limits.max_worker_rss)) ||
	    (limits.max_resident_bytes && (!pages || !*limits.max_resident_bytes)) ||
	    (limits.lifetime_ns && !*limits.lifetime_ns) ||
	    (limits.max_byte_seconds && (!pages || !limits.lifetime_ns || !*limits.max_byte_seconds))) {
		report.status = MaintenanceStatus::RESOURCE_LIMIT;
		return report;
	}
	unique_lock<mutex> task(maintenance_guard, std::try_to_lock);
	if (!task.owns_lock()) {
		report.status = MaintenanceStatus::BUSY;
		return report;
	}
	WorkloadProfile frozen;
	shared_ptr<KernelVersion> expired;
	idx_t epoch;
	{
		lock_guard<mutex> lock(guard);
		if (quarantined) {
			report.status = MaintenanceStatus::INVALID;
			return report;
		}
		expired = ExpireLocked();
		epoch = generation;
		report.flat_scan = source == MaintenanceSource::FLAT_SCAN;
		report.small_direct = source == MaintenanceSource::SMALL_DIRECT;
		report.dictionary_scan = source == MaintenanceSource::DICTIONARY_SCAN;
		if (source == MaintenanceSource::REPLAY || source == MaintenanceSource::SMALL_DIRECT ||
		    source == MaintenanceSource::INTEGER_HEADS || report.flat_scan || report.dictionary_scan) {
			if (replay) {
				frozen = std::move(replay->profile);
				replay.reset();
			}
		}
	}
	expired.reset();
	auto start = std::chrono::steady_clock::now();
	if (source == MaintenanceSource::OBSERVED) {
		// Transfer the entire window. Replaying each entry through Commit would
		// collapse the number of completed queries to one.
		auto window = FilterObservation::Take(context);
		report.unsupported_blocks = window.unsupported_blocks;
		report.dropped = window.dropped_local;
		frozen = std::move(window.profile);
	}
	report.dropped += frozen.Dropped();
	std::optional<HotFilter> projection;
	if (source == MaintenanceSource::PROJECTION) {
		auto window = ProjectionObservation::Take(context);
		report.observed_graphs = window.entries.size();
		if (auto entry = SelectHotProjection(window)) {
			if (family == MaintenanceFamily::DOUBLE_BANDS &&
			    ProjectionPrograms::Classify(*entry->pattern.graph) != ProjectionKind::DOUBLE_BANDS) {
				report.status = MaintenanceStatus::UNSUPPORTED;
				return report;
			}
			projection = HotFilter {*entry->pattern.graph, 0, entry->work};
			report.forecast.SetWindow(entry->work.executions, entry->work.eligible_ns, reuse_limit);
			for (idx_t i = 0; i < report.forecast.layouts.size(); i++) {
				auto &layout = entry->layouts[i];
				report.forecast.layouts[i] = {layout.eligible_native_rows, layout.eligible_native_ns};
			}
		}
	}
	auto hot = projection ? &*projection : SelectHotFilter(frozen, report);
	if (!hot) {
		if (report.rejected_graphs) {
			report.status = MaintenanceStatus::UNSUPPORTED;
		}
		return report;
	}
	if (((source == MaintenanceSource::SMALL_DIRECT || source == MaintenanceSource::INTEGER_HEADS) &&
	     !hot->graph.IsDirectProbe()) ||
	    (report.flat_scan && !hot->graph.IsBigIntThreshold()) ||
	    (report.dictionary_scan && !hot->graph.IsIndexedComparison())) {
		report.status = MaintenanceStatus::UNSUPPORTED;
		return report;
	}
	report.selected = *hot;
	if (!projection) {
		report.forecast.SetWindow(hot->work.executions, hot->work.eligible_ns, reuse_limit);
	}
	const bool can_amortize = report.forecast.MaximumSavings() > limits.observation_ns;
	auto candidate = Reserve(epoch, source, can_amortize, report);
	if (!candidate) {
		return report;
	}
	if (pages) {
		pages->last_worker_rss = 0;
		pages->worker_cpu_ns = 0;
	}
	// The task mutex is never acquired by lookup, binding or query execution.
	KernelArtifact artifact;
	if (!EvaluateCandidate(context, source, epoch, probe, pages, artifact, report)) {
		return report;
	}
	report.reserved_jit_bytes = ReservedJitBytes();
	if (limits.lifetime_ns && report.reserved_jit_bytes) {
		report.projected_byte_seconds = double(report.reserved_jit_bytes) * double(*limits.lifetime_ns) / 1e9;
	}
	if (pages) {
		report.worker_peak_rss = pages->last_worker_rss.load();
		report.worker_cpu_ns = pages->worker_cpu_ns.load();
	}
	report.elapsed_ns =
	    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
	if (artifact.descriptor) {
		if (limits.peer_ns_per_row) {
			report.savings_ns =
			    report.forecast.GuardSavings(report.savings_ns, *limits.peer_ns_per_row, hot->work.eligible_rows,
			                                 double(report.elapsed_ns) + double(limits.observation_ns));
		}
		if ((limits.max_worker_cpu_ns && report.worker_cpu_ns > *limits.max_worker_cpu_ns) ||
		    (limits.max_wall_ns && report.elapsed_ns > *limits.max_wall_ns) ||
		    (limits.max_worker_rss && report.worker_peak_rss > *limits.max_worker_rss) ||
		    (limits.max_resident_bytes && report.reserved_jit_bytes > *limits.max_resident_bytes) ||
		    (limits.max_byte_seconds &&
		     (!report.projected_byte_seconds || *report.projected_byte_seconds > *limits.max_byte_seconds))) {
			report.status = MaintenanceStatus::RESOURCE_LIMIT;
			artifact.descriptor.reset();
		} else if (!(report.savings_ns > double(report.elapsed_ns) + double(limits.observation_ns))) {
			report.status = MaintenanceStatus::UNPROFITABLE;
			artifact.descriptor.reset();
		}
	}
	Publish(epoch, candidate, std::move(artifact), report);
	return report;
}

} // namespace selfevol
} // namespace duckdb
