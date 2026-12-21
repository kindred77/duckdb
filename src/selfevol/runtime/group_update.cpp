#include "duckdb/selfevol/runtime/filtered_counts.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "duckdb/common/row_operations/row_operations.hpp"
#include "duckdb/common/clustered_aggregate.hpp"
#include "duckdb/execution/operator/aggregate/aggregate_object.hpp"
#include "duckdb/common/vector_operations/vector_operations.hpp"
#include "duckdb/common/vector/constant_vector.hpp"
#include "duckdb/common/vector/dictionary_vector.hpp"
#include "duckdb/selfevol/kernel/input/nullable_input.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/common/vector/vector_writer.hpp"

namespace duckdb {
namespace selfevol {

bool ClusteredReduction::TryFilteredCounts(const Vector &addresses, const DataChunk &payload,
                                           const unsafe_vector<idx_t> &filter, idx_t count) {
	if (!code || !TryUpdateFilteredCounts(addresses, payload, count_filters, filter, count)) {
		return false;
	}
	code->accepted += count;
	code->filtered_rows += count;
	return true;
}

bool ClusteredReduction::Scatter(RowOperationsState &state, vector<AggregateObject> &aggregates, DataChunk &payload,
                                 idx_t capacity, const sel_t *dictionary, const uint64_t *slots,
                                 const std::function<data_ptr_t(idx_t)> &address,
                                 optional_ptr<AggregateFilterData> filter) {
	if (!capacity || capacity > (1 << 18) || filtered != bool(filter) ||
	    payload.ColumnCount() != (star_only  ? 0
	                              : filtered ? 2
	                                         : 1) ||
	    (!payload.size() || (payload.size() < 64 && !dictionary))) {
		return false;
	}
	if (scratch.slots.size() != capacity) {
		scratch.slots.resize(capacity);
	}
	if (star_only) {
		if (!dictionary || payload.size() > STANDARD_VECTOR_SIZE) {
			return false;
		}
		Vector rows(LogicalType::BIGINT, 0);
		rows.Slice(partial.data[0], 0, payload.size());
		if (!code->Group(rows, dictionary, slots, scratch)) {
			return false;
		}
		CommitGroups(state, aggregates, payload, address);
		return true;
	}
	auto &input = payload.data[0];
	if (filter && !filter->all_selected) {
		if (input.GetVectorType() != VectorType::FLAT_VECTOR) {
			return false;
		}
		ValidityMask allowed;
		allowed.Initialize(payload.size());
		allowed.SetAllInvalid(payload.size());
		for (idx_t j = 0; j < filter->selected_count; j++) {
			auto row = filter->true_sel.get_index(j);
			if (row >= payload.size()) {
				return false;
			}
			allowed.SetValid(row);
		}
		allowed.Combine(FlatVector::Validity(input), payload.size());
		Vector conditional(LogicalType::BIGINT, 0);
		conditional.Slice(input, 0, payload.size());
		FlatVector::SetValidity(conditional, allowed);
		if (!code->Group(conditional, dictionary, slots, scratch)) {
			return false;
		}
	} else if (!code->Group(input, dictionary, slots, scratch)) {
		return false;
	}
	CommitGroups(state, aggregates, payload, address);
	return true;
}
void ClusteredReduction::CommitGroups(RowOperationsState &state, vector<AggregateObject> &aggregates,
                                      DataChunk &payload, const std::function<data_ptr_t(idx_t)> &address) {
	idx_t writes = 0;
	auto counting = code->operation == BigIntReduction::COUNT;
	if (!counting) {
		for (idx_t i = 0; i < scratch.used; i++) {
			writes += ((scratch.slots[scratch.active[i]] >> 12) & 4095) != 0;
		}
	}
	for (idx_t i = 0; i < scratch.used; i++) {
		auto id = scratch.active[i];
		auto packed = scratch.slots[id];
		auto target = address(id);
		ClusteredAggr run;
		run.SetSingleRun(target, packed & 4095);
		RowOperations::UpdateStates(state, aggregates[0], targets, payload, 0, run);
		if (counting) {
			auto valid = star_only ? 0 : (packed >> 12) & 4095;
			if (valid) {
				ClusteredAggr present;
				present.SetSingleRun(target + aggregates[0].payload_size, valid);
				partial.data[0].BufferMutable().SetVectorSize(valid);
				partial.CheckCardinality(valid);
				RowOperations::UpdateStates(state, aggregates[1], targets, partial, 0, present);
			}
			scratch.slots[id] = 0;
		}
	}
	if (!counting) {
		{
			auto values = FlatVector::Writer<int64_t>(partial.data[0], writes);
			auto groups = FlatVector::Writer<data_ptr_t>(targets, writes);
			for (idx_t i = 0; i < scratch.used; i++) {
				auto id = scratch.active[i];
				auto packed = scratch.slots[id];
				scratch.slots[id] = 0;
				if ((packed >> 12) & 4095) {
					values.WriteValue(static_cast<int64_t>(packed) >> 24);
					groups.WriteValue(address(id) + aggregates[0].payload_size);
				}
			}
		}
		if (writes) {
			partial.CheckCardinality(writes);
			RowOperations::UpdateStates(state, aggregates[1], targets, partial, 0);
		}
	}
	code->accepted += payload.size();
	code->grouped += payload.size();
}
bool ClusteredReduction::Update(RowOperationsState &state, vector<AggregateObject> &aggregates, Vector &addresses,
                                DataChunk &payload, const ClusteredAggr &clustered) {
	auto n = clustered.runs().size();
	int64_t sums[ClusteredAggr::MAX_RUNS];
	if (!n || n > ClusteredAggr::MAX_RUNS || payload.ColumnCount() != 1 ||
	    !code->PartialRuns(payload.data[0], clustered, array_ptr<int64_t>(sums, n))) {
		return false;
	}
	// All groups must succeed before modifying any host state.
	if (code->operation == BigIntReduction::COUNT) {
		auto runs = clustered.runs();
		for (idx_t i = 0; i < n; i++) {
			if (sums[i] < 0 || static_cast<idx_t>(sums[i]) > runs[i].count) {
				throw InternalException("Invalid clustered count");
			}
		}
		RowOperations::UpdateStates(state, aggregates[0], addresses, payload, 0, clustered);
		for (idx_t i = 0; i < n; i++) {
			if (!sums[i]) {
				continue;
			}
			auto count = NumericCast<idx_t>(sums[i]);
			ClusteredAggr valid;
			valid.SetSingleRun(runs[i].state + aggregates[0].payload_size, count);
			partial.data[0].BufferMutable().SetVectorSize(count);
			partial.CheckCardinality(count);
			RowOperations::UpdateStates(state, aggregates[1], addresses, partial, 0, valid);
		}
		code->accepted += payload.size();
		return true;
	}
	{
		auto values = FlatVector::Writer<int64_t>(partial.data[0], n);
		auto groups = FlatVector::Writer<data_ptr_t>(targets, n);
		idx_t pos = 0;
		for (auto &run : clustered.runs()) {
			values.WriteValue(sums[pos++]);
			groups.WriteValue(run.state + aggregates[0].payload_size);
		}
	}
	partial.CheckCardinality(n);
	RowOperations::UpdateStates(state, aggregates[0], addresses, payload, 0, clustered);
	RowOperations::UpdateStates(state, aggregates[1], targets, partial, 0);
	code->accepted += payload.size();
	return true;
}

} // namespace selfevol
} // namespace duckdb
