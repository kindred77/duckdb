#include "duckdb/selfevol/evaluation/set_cost.hpp"
#include "duckdb/selfevol/evaluation/kernel_evaluation.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/exception.hpp"
#include <chrono>
#include "duckdb/main/query_result.hpp"
#include "duckdb/execution/perfect_hash_join_table.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"

namespace duckdb {
namespace selfevol {

static double CalibrateGroups(BigIntAggregateKernel &code, MaintenanceReport &report) {
	using Clock = std::chrono::steady_clock;
	constexpr idx_t groups = 12;
	std::array<uint64_t, STANDARD_VECTOR_SIZE> gids;
	Vector payload(LogicalType::BIGINT);
	{
		auto writer = FlatVector::Writer<int64_t>(payload, STANDARD_VECTOR_SIZE);
		for (idx_t j = 0; j < gids.size(); j++) {
			gids[j] = (j * 17) % groups;
			if (code.operation == BigIntReduction::COUNT && j % 5 == 1) {
				writer.WriteNull();
			} else {
				writer.WriteValue(int64_t(j % 103) - 51);
			}
		}
	}
	ClusteredAggrState state;
	state.Initialize();
	GroupScratch scratch;
	scratch.slots.resize(groups);
	sel_t reps[STANDARD_VECTOR_SIZE], ids[STANDARD_VECTOR_SIZE];
	if (code.ProbeGroups({gids.data(), gids.size()}, {reps, gids.size()}, {ids, gids.size()}) != groups) {
		throw InternalException("Invalid group probe cardinality");
	}
	for (idx_t j = 0; j < gids.size(); j++) {
		if (ids[j] >= groups || reps[ids[j]] > j || gids[j] != gids[reps[ids[j]]]) {
			throw InternalException("Invalid group probe");
		}
	}
	for (idx_t rep = 0; rep < 16; rep++) {
		std::array<uint64_t, groups> expected {};
		auto begin = Clock::now();
		ClusteredAggr clustered;
		if (!state.TryBuild(clustered, gids.data(), gids.size())) {
			throw InternalException("No calibration runs");
		}
		auto values = payload.Values<int64_t>();
		for (auto &run : clustered.runs()) {
			int64_t sum = 0;
			idx_t present = 0;
			for (idx_t j = 0; j < run.count; j++) {
				auto entry = values[run.sel ? run.sel[j] : j];
				if (entry.IsValid()) {
					present++;
					if (code.operation == BigIntReduction::SUM) {
						sum += entry.GetValue();
					}
				}
			}
			expected[run.gid] += (uint64_t(sum) << 24) + (present << 12) + run.count;
		}
		auto middle = Clock::now();
		if (!code.Group(payload, nullptr, gids.data(), scratch)) {
			throw InternalException("Rejected calibration groups");
		}
		auto end = Clock::now();
		if (scratch.used != groups || !std::equal(expected.begin(), expected.end(), scratch.slots.begin())) {
			throw InternalException("Grouped differential failed");
		}
		for (idx_t j = 0; j < scratch.used; j++) {
			scratch.slots[scratch.active[j]] = 0;
		}
		report.native_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(middle - begin).count();
		report.fixed_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(end - middle).count();
		report.validation_rows += gids.size();
	}
	return report.native_ns > 0 ? 1 - report.fixed_ns / report.native_ns : 0;
}

bool EvaluateCandidate(ClientContext &context, MaintenanceSource source, idx_t epoch, const DirectProbeReplay &probe,
                       const shared_ptr<JitPageBudget> &pages, KernelArtifact &artifact, MaintenanceReport &report) {
	auto hot = &*report.selected;
	if (hot->graph.IsGroupedReduction()) {
		auto started = std::chrono::steady_clock::now();
		bool counting = hot->graph.IsGroupedCount();
		artifact.summary = CompileBigIntAggregate(counting ? BigIntReduction::COUNT : BigIntReduction::SUM, pages);
		auto calibration = std::chrono::steady_clock::now();
		report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(calibration - started).count();
		auto gain = CalibrateGroups(*artifact.summary, report);
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(gain);
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		KernelABI abi {counting ? 33U : 29U,
		               counting ? KernelLayout::BIGINT_GROUPED_COUNT : KernelLayout::BIGINT_GROUPED_SUM};
		artifact.descriptor = make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
	} else if (hot->graph.IsRankedKeys()) {
		auto started = std::chrono::steady_clock::now();
		artifact.summary = CompileBigIntAggregate(BigIntReduction::TOP_KEYS, pages);
		auto calibration = std::chrono::steady_clock::now();
		report.compilation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(calibration - started).count();
		auto gain = AggregateExperiment::CalibrateRank(context, *artifact.summary, report.validation_rows,
		                                               report.native_ns, report.fixed_ns);
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(gain);
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		KernelABI abi {36U, KernelLayout::BIGINT_RANKED_KEYS};
		artifact.descriptor = make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
	} else if (hot->graph.IsDictionarySummary()) {
		auto text = hot->graph.Values().front().type == LogicalType::VARCHAR;
		artifact.summary = EvaluateSummary(text, report, pages);
		if (artifact.summary) {
			KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
			auto abi = text ? KernelABI {24U, KernelLayout::VARCHAR_SMALL_DICTIONARY}
			                : KernelABI {21U, KernelLayout::BIGINT_SMALL_DICTIONARY};
			artifact.descriptor =
			    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
		}
	} else if (source == MaintenanceSource::PROJECTION) {
		artifact.projection = EvaluateProjection(context, *hot, report, pages);
		if (artifact.projection) {
			KernelABI abi;
			switch (ProjectionPrograms::Classify(hot->graph)) {
			case ProjectionKind::PAIRED_BANDS:
				abi = {32U, KernelLayout::MIXED_PACKED_LABELS};
				break;
			case ProjectionKind::TEXT_EQUAL:
				abi = {30U, KernelLayout::VARCHAR_EQUAL};
				break;
			case ProjectionKind::WIDE_PRODUCT:
				abi = {25U, KernelLayout::WIDE_PRODUCT_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DATE_BANDS:
				abi = {27U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DOUBLE_BANDS:
				abi = {26U, KernelLayout::DOUBLE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::PACKED_BANDS:
				abi = {23U, KernelLayout::BIGINT_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::MONTH:
				abi = {11U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::PRODUCT:
				abi = {12U, KernelLayout::PRODUCT_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::WIDEN:
				abi = {13U, KernelLayout::INTEGER_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DATE_DIFFERENCE:
				abi = {14U, KernelLayout::DATE_PAIR_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::DAY_OF_WEEK:
				abi = {16U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			case ProjectionKind::QUARTER:
				abi = {15U, KernelLayout::DATE_FLAT_DICTIONARY_OR_CONSTANT};
				break;
			default:
				throw InternalException("Missing calibrated projection ABI");
			}
			KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
			artifact.descriptor =
			    make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, abi});
		}
	} else {
		unique_ptr<SetCostModel> cost;
		artifact.code = EvaluateFilter(context, *hot, report, pages, cost);
		artifact.cardinality_cost = std::move(cost);
	}
	if (artifact.code && hot->graph.IsDirectProbe()) {
		if (!probe) {
			report.status = MaintenanceStatus::UNSUPPORTED;
			return false;
		}
		auto calibration = std::chrono::steady_clock::now();
		// Larger domains replace native hashing, so price the complete join including directory construction.
		double worst = 1;
		for (idx_t rep = 0; rep < 2; rep++) {
			unique_ptr<QueryResult> results[2];
			double ns[2];
			for (idx_t j = 0; j < 2; j++) {
				auto arm = j ^ rep;
				auto begin = std::chrono::steady_clock::now();
				results[arm] = probe(arm ? artifact.code.get() : nullptr);
				ns[arm] = std::chrono::duration<double, std::nano>(std::chrono::steady_clock::now() - begin).count();
			}
			if (!results[0] || !results[1] || results[0]->HasError() || results[1]->HasError() ||
			    !results[0]->Equals(*results[1])) {
				report.status = MaintenanceStatus::INVALID;
				return false;
			}
			report.native_ns += ns[0];
			report.fixed_ns += ns[1];
			worst = std::min(worst, ns[0] > 0 ? 1 - ns[1] / ns[0] : 0.);
		}
		report.calibration_ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - calibration)
		        .count();
		report.savings_ns = report.forecast.Estimate(worst);
	}
	if (artifact.code) {
		auto abi = KernelABI::PublishedFilter(artifact.code->Graph(), report.flat_scan);
		if (!abi || artifact.code->Variant() != SetVariant::LINEAR || !artifact.code->Graph().Matches(hot->graph)) {
			report.status = MaintenanceStatus::UNSUPPORTED;
			return false;
		}
		KernelEvidence evidence {hot->work, report.validation_rows, report.native_ns, report.fixed_ns};
		auto descriptor = make_shared_ptr<KernelCandidate>(KernelCandidate {hot->graph, epoch + 1, evidence, *abi});
		descriptor->dictionary_scan = report.dictionary_scan;
		descriptor->small_direct = source == MaintenanceSource::SMALL_DIRECT;
		descriptor->integer_heads = source == MaintenanceSource::INTEGER_HEADS;
		artifact.descriptor = std::move(descriptor);
	}
	return true;
}

} // namespace selfevol
} // namespace duckdb
