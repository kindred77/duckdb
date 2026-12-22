#include "duckdb/selfevol/maintenance/automatic_maintenance.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/main/query_result.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/selfevol/kernel/aggregate.hpp"

namespace duckdb {
namespace selfevol {

AutomaticMaintenance::AutomaticMaintenance(ClientContext &ctx, Family kind, idx_t count, MaintenanceLimits budget,
                                           bool reverse_p)
    : origin(ctx), catalog(KernelCatalog::Get(ctx, kind)), family(kind), train_pairs(count), reverse(reverse_p),
      limits(budget) {
	if (count < 2 || count > 64 || catalog->LiveSlots()) {
		throw InvalidInputException("Automatic maintenance needs a fresh catalog and 2 to 64 training pairs");
	}
}
AutomaticMaintenance::~AutomaticMaintenance() {
	if (phase == Phase::VERIFY) {
		catalog->RetireIfCurrent(report);
	}
}

void AutomaticMaintenance::Cool() {
	phase = Phase::COOLDOWN;
	cooldown = train_pairs;
	window = {};
	window_hits = 0;
	aggregate.reset();
}
void AutomaticMaintenance::Submit(const Replay &execute, uint64_t noise_ns) {
	SubmitOn(origin, execute, noise_ns);
}
void AutomaticMaintenance::SubmitOn(ClientContext &context, const Replay &execute, uint64_t noise_ns,
                                    const Replay &calibrate) {
	if (calibrate && family != Family::SMALL_DIRECT_JOIN) {
		throw InvalidInputException("Independent replay requires small directory");
	}
	if (KernelCatalog::Get(context, family) != catalog) {
		throw InvalidInputException("Foreign automatic maintenance context");
	}
	using Clock = std::chrono::steady_clock;
	if (phase == Phase::STOPPED) {
		throw InvalidInputException("Stopped maintenance cycle");
	}
	if (phase == Phase::COOLDOWN) {
		auto native = execute();
		if (!native || native->HasError()) {
			throw InvalidInputException("Failed native cooldown query");
		}
		if (!--cooldown) {
			phase = Phase::TRAIN;
		}
		return;
	}
	if (phase == Phase::VERIFY && (!report.retention || report.retention->Released())) {
		Cool();
		SubmitOn(context, execute, noise_ns);
		return;
	}
	unique_ptr<QueryResult> results[2];
	uint64_t elapsed[2];
	auto before = catalog->ExecutedRows(report);
	for (idx_t j = 0; j < 2; j++) {
		auto arm = j ^ (window.pairs % 2) ^ reverse;
		auto begin = Clock::now();
		if (arm) {
			Install(context);
		}
		bool priced = false;
		try {
			if (arm && phase == Phase::VERIFY && limits.operator_setup_work) {
				using Target = FilterExperiment::Target;
				if (!IsDirect() && !IsProjection() && family != Family::SUMMARY) {
					throw InvalidInputException("Unsupported operator pricing");
				}
				auto target = IsDirect() ? Target::JOIN : IsProjection() ? Target::PROJECTION : Target::SUMMARY;
				FilterExperiment::EnableOperatorPricing(context, target,
				                                        catalog->OperatorPrice(report, *limits.operator_setup_work));
				priced = true;
			}
			results[arm] = execute();
		} catch (...) {
			if (priced) {
				FilterExperiment::DisableOperatorPricing(context);
			}
			if (arm) {
				Uninstall(context);
			}
			throw;
		}
		if (priced) {
			FilterExperiment::DisableOperatorPricing(context);
		}
		if (arm) {
			Uninstall(context);
		}
		elapsed[arm] = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
	}
	if (!results[0] || !results[1] || results[0]->HasError() || results[1]->HasError() ||
	    !results[0]->Equals(*results[1])) {
		if (phase == Phase::VERIFY) {
			review = catalog->Review(report, {window.sequence + 1, 0, 0, 0, 0, false});
		}
		aggregate.reset();
		phase = Phase::STOPPED;
		throw InvalidInputException("Maintenance differential failed");
	}
	window.pairs++;
	window.native_ns += elapsed[0];
	window.specialized_ns += elapsed[1];
	window.noise_ns = MaxValue<uint64_t>(window.noise_ns, noise_ns);
	if (phase == Phase::TRAIN) {
		auto merge_start = Clock::now();
		if (IsScan()) {
			WorkloadProfile local;
			for (auto &entry : scans) {
				local.Merge(entry->graph, 0, entry->work);
			}
			for (auto &entry : local.Entries()) {
				catalog->Commit(entry.graph, 0, entry.work);
			}
			scans.clear();
		}
		if (work.rows && IsDirect()) {
			auto binding = FilterBinding::LowerRow(*FilterExperiment::DirectPredicate());
			if (!binding) {
				throw InternalException("Missing direct probe contract");
			}
			catalog->Commit(binding->Graph(), 0, work);
		} else if (work.rows) {
			auto graph = IsRank()                        ? ProgramBuilder::RankedKeys()
			             : family == Family::GROUP_COUNT ? ProgramBuilder::GroupedCount()
			             : family == Family::GROUP_SUM
			                 ? ProgramBuilder::GroupedSum()
			                 : ProgramBuilder::DictionarySummary(
			                       family == Family::TEXT_EXTREMA ? LogicalTypeId::VARCHAR : LogicalTypeId::BIGINT);
			catalog->Commit(graph, 0, work);
		}
		window.specialized_ns +=
		    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - merge_start).count();
		if (window.pairs < train_pairs) {
			return;
		}
		auto source = family == Family::SMALL_DIRECT_JOIN ? MaintenanceSource::SMALL_DIRECT
		              : family == Family::SCAN            ? MaintenanceSource::FLAT_SCAN
		              : family == Family::FILTER          ? MaintenanceSource::OBSERVED
		              : IsProjection()                    ? MaintenanceSource::PROJECTION
		                                                  : MaintenanceSource::REPLAY;
		auto budget = limits;
		if (window.specialized_ns > window.native_ns) {
			auto cost = window.specialized_ns - window.native_ns;
			budget.observation_ns += MinValue<uint64_t>(cost, UINT64_MAX - budget.observation_ns);
		}
		training = window;
		auto prepare_start = Clock::now();
		KernelCatalog::DirectReplay validate;
		if (IsDirect()) {
			validate = [&](optional_ptr<const CompiledFilter> code) -> unique_ptr<QueryResult> {
				auto &replay = calibrate ? calibrate : execute;
				if (!code) {
					return replay();
				}
				FilterWork sample;
				InstallDirectTrial(context, sample, code);
				unique_ptr<QueryResult> result;
				try {
					result = replay();
				} catch (...) {
					FilterExperiment::Disable(context);
					throw;
				}
				FilterExperiment::Disable(context);
				if (!sample.rows) {
					return nullptr;
				}
				return result;
			};
		}
		report = catalog->RunMaintenance(context, source, train_pairs, budget, validate);
		preparation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - prepare_start).count();
		window = {};
		if (report.status == MaintenanceStatus::PUBLISHED) {
			phase = Phase::VERIFY;
		} else {
			Cool();
		}
		return;
	}
	auto after = catalog->ExecutedRows(report);
	auto rows = aggregate ? aggregate->accepted.load() : after >= before ? after - before : 0;
	aggregate.reset();
	hits += rows;
	window_hits += rows;
	if (window.pairs < 2) {
		return;
	}
	window.sequence++;
	last = window;
	if (!window_hits) {
		window = {window.sequence, 0, 0, 0, 0};
	}
	review = catalog->Review(report, window);
	window = {window.sequence, 0, 0, 0, 0};
	window_hits = 0;
	if (review != ReviewStatus::KEPT && review != ReviewStatus::WATCH) {
		Cool();
	}
}

} // namespace selfevol
} // namespace duckdb
