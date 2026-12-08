#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/storage/table/column_segment.hpp"

#include <algorithm>

namespace duckdb {
namespace rocks_storage {
namespace {
struct RocksScanBind final : public FunctionData {
	explicit RocksScanBind(shared_ptr<RocksTableEntry> entry) : entry(std::move(entry)) {
	}
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<RocksScanBind>(entry);
	}
	bool Equals(const FunctionData &other) const override {
		const auto &scan = other.Cast<RocksScanBind>();
		return entry->oid == scan.entry->oid && entry->Owner().GetOid() == scan.entry->Owner().GetOid();
	}
	shared_ptr<RocksTableEntry> entry;
};

struct RocksScanState final : public GlobalTableFunctionState {
	explicit RocksScanState(StorageTransaction &storage) : storage(storage) {
	}
	StorageTransaction &storage;
	vector<TabletId> tablets;
	vector<uint32_t> columns;
	vector<idx_t> output_positions;
	vector<pair<idx_t, unique_ptr<TableFilterState>>> filters;
	idx_t tablet = 0;
	idx_t first = 0;
	idx_t batch_rows = 0;
};

unique_ptr<GlobalTableFunctionState> InitializeScan(ClientContext &context, TableFunctionInitInput &input) {
	const auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto &catalog = bind.entry->Owner();
	auto &storage = catalog.TransactionFor(context).Storage();
	auto state = make_uniq<RocksScanState>(storage);
	state->tablets = storage.Table(bind.entry->oid).definition.tablets;
	for (auto column : input.column_ids) {
		if (column == COLUMN_IDENTIFIER_EMPTY) {
			state->output_positions.push_back(DConstants::INVALID_INDEX);
			continue;
		}
		if (column >= bind.entry->GetColumns().PhysicalColumnCount()) {
			throw NotImplementedException("Rocks scan does not support this virtual column");
		}
		const auto id = uint32_t(column + 1);
		const auto found = std::find(state->columns.begin(), state->columns.end(), id);
		state->output_positions.push_back(found - state->columns.begin());
		if (found == state->columns.end()) {
			state->columns.push_back(id);
		}
	}
	if (input.filters) {
		for (const auto &filter : input.filters->ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			if (index >= state->output_positions.size()) {
				throw InternalException("Rocks scan filter column is out of range");
			}
			state->filters.emplace_back(index, TableFilterState::Initialize(context, filter.Filter()));
		}
		// Multi-column filters are optional pruning hints; their residual expression remains in the plan.
	}
	const auto &options = catalog.Domain()->Options();
	const idx_t overhead = options.delta_defer_overwrites ? 512 : 128;
	if (state->columns.size() > (options.max_metadata_bytes - overhead) / 96) {
		throw OutOfMemoryException("Rocks scan projection exceeds metadata budget");
	}
	state->batch_rows = MinValue<idx_t>(STANDARD_VECTOR_SIZE, options.base.max_read_rows);
	state->batch_rows =
	    MinValue(state->batch_rows, options.max_metadata_bytes / (overhead + state->columns.size() * 96));
	if (!state->batch_rows) {
		throw OutOfMemoryException("Rocks scan has no row capacity");
	}
	return std::move(state);
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto &state = input.global_state->Cast<RocksScanState>();
	while (state.tablet < state.tablets.size()) {
		context.InterruptCheck();
		const auto tablet = state.tablets[state.tablet];
		const auto rowset = state.storage.Rowset(bind.entry->oid, tablet);
		if (state.first == rowset.row_count) {
			++state.tablet;
			state.first = 0;
			continue;
		}
		const auto count = MinValue(MinValue(state.batch_rows, output.GetCapacity()), rowset.row_count - state.first);
		auto batch = state.storage.Read(bind.entry->oid, tablet, 1, state.first, count, state.columns);
		state.first += count;
		if (!batch.data.size()) {
			continue;
		}
		for (idx_t index = 0; index < state.output_positions.size(); ++index) {
			if (state.output_positions[index] == DConstants::INVALID_INDEX) {
				output.data[index].Reference(Value::BOOLEAN(true), count_t(batch.data.size()));
			} else {
				output.data[index].Reference(batch.data.data[state.output_positions[index]]);
			}
		}
		output.SetChildCardinality(batch.data.size());
		idx_t remaining = output.size();
		SelectionVector selection;
		selection.Initialize(nullptr);
		for (auto &filter : state.filters) {
			if (remaining == 0) {
				break;
			}
			ColumnSegment::FilterSelection(selection, output.data[filter.first], *filter.second, output.size(),
			                               remaining);
		}
		if (remaining == 0) {
			output.Reset();
			continue;
		}
		if (remaining != output.size()) {
			output.Slice(selection, remaining);
		}
		return;
	}
	output.SetChildCardinality(0);
}
} // namespace

TableFunction RocksTableEntry::GetScanFunction(ClientContext &, unique_ptr<FunctionData> &bind_data) {
	bind_data = make_uniq<RocksScanBind>(shared_from_this());
	TableFunction function("rocks_scan", {}, Scan, nullptr, InitializeScan);
	function.projection_pushdown = true;
	function.supports_bind_data_copy = true;
	function.get_table_entry = [](optional_ptr<const FunctionData> data) -> optional_ptr<TableCatalogEntry> {
		return data->Cast<RocksScanBind>().entry.get();
	};
	function.filter_pushdown = true;
	return function;
}

} // namespace rocks_storage
} // namespace duckdb
