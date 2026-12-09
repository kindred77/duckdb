#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "../storage/storage_reservation.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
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
	struct ProjectionColumn {
		column_t column_id;
		idx_t storage_index;
	};
	explicit RocksScanState(shared_ptr<StorageSnapshot> storage) : storage(std::move(storage)) {
	}
	shared_ptr<StorageSnapshot> storage;
	vector<TabletId> tablets;
	vector<RowGroupId> groups;
	idx_t group = 0;
	vector<uint32_t> columns;
	vector<ProjectionColumn> projection;
	vector<idx_t> output_projection;
	vector<LogicalType> scan_types;
	vector<bool> initialize_columns;
	vector<pair<idx_t, unique_ptr<TableFilterState>>> filters;
	bool include_targets = false;
	idx_t tablet = 0;
	idx_t first = 0;
	idx_t batch_rows = 0;
};

unique_ptr<GlobalTableFunctionState> InitializeScan(ClientContext &context, TableFunctionInitInput &input) {
	const auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto &catalog = bind.entry->Owner();
	auto storage = catalog.TransactionFor(context).ReadView(context);
	auto state = make_uniq<RocksScanState>(storage);
	state->tablets = storage->Table(bind.entry->oid).definition.tablets;
	for (const auto &column : input.column_indexes) {
		if (column.HasChildren()) {
			throw NotImplementedException("Rocks scan requires flat columns");
		}
	}
	for (auto column : input.column_ids) {
		if (column == COLUMN_IDENTIFIER_EMPTY || column == COLUMN_IDENTIFIER_ROW_ID) {
			state->projection.push_back({column, DConstants::INVALID_INDEX});
			state->include_targets |= column == COLUMN_IDENTIFIER_ROW_ID;
			state->scan_types.push_back(column == COLUMN_IDENTIFIER_ROW_ID ? LogicalType::BLOB : LogicalType::BOOLEAN);
			state->initialize_columns.push_back(column == COLUMN_IDENTIFIER_ROW_ID);
			continue;
		}
		if (column >= bind.entry->GetColumns().PhysicalColumnCount()) {
			throw NotImplementedException("Rocks scan does not support this virtual column");
		}
		state->scan_types.push_back(bind.entry->GetColumns().GetColumn(PhysicalIndex(column)).Type());
		state->initialize_columns.push_back(false);
		const auto id = uint32_t(column + 1);
		const auto found = std::find(state->columns.begin(), state->columns.end(), id);
		state->projection.push_back({column, idx_t(found - state->columns.begin())});
		if (found == state->columns.end()) {
			state->columns.push_back(id);
		}
	}
	const bool zero_output = input.op && input.op->GetTypes().empty();
	if (input.projection_ids.empty() && !zero_output) {
		for (idx_t index = 0; index < state->projection.size(); ++index) {
			state->output_projection.push_back(index);
		}
	} else {
		for (auto index : input.projection_ids) {
			if (index >= state->projection.size()) {
				throw InternalException("Rocks output projection is out of range");
			}
			state->output_projection.push_back(index);
		}
	}
	if (input.filters) {
		for (const auto &filter : input.filters->ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			if (index >= state->projection.size()) {
				throw InternalException("Rocks scan filter column is out of range");
			}
			state->filters.emplace_back(index, TableFilterState::Initialize(context, filter.Filter()));
		}
		// Multi-column filters are optional pruning hints; their residual expression remains in the plan.
	}
	const auto &options = catalog.Domain()->Options();
	state->batch_rows = MinValue<idx_t>(STANDARD_VECTOR_SIZE,
	                                    StorageReadRowCapacity(options, storage->Table(bind.entry->oid).definition,
	                                                           state->columns, state->include_targets));
	if (!state->batch_rows) {
		throw OutOfMemoryException("Rocks scan has no row capacity");
	}
	return std::move(state);
}

void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto &state = input.global_state->Cast<RocksScanState>();
	if (output.ColumnCount() != state.output_projection.size()) {
		throw InternalException("Rocks output schema differs from its requested projection");
	}
	while (state.tablet < state.tablets.size()) {
		context.InterruptCheck();
		const auto tablet = state.tablets[state.tablet];
		if (state.groups.empty()) {
			state.groups = state.storage->RowGroups(bind.entry->oid, tablet);
		}
		if (state.group == state.groups.size()) {
			++state.tablet;
			state.groups.clear();
			state.group = 0;
			continue;
		}
		const auto id = state.groups[state.group];
		const auto row_group = state.storage->RowGroup(bind.entry->oid, tablet, id);
		if (state.first == row_group.row_count) {
			++state.group;
			state.first = 0;
			continue;
		}
		auto count = MinValue(MinValue(state.batch_rows, output.GetCapacity()), row_group.row_count - state.first);
		auto batch = [&]() {
			while (true) {
				context.InterruptCheck();
				try {
					return state.storage->Read(bind.entry->oid, tablet, id, state.first, count, state.columns,
					                           state.include_targets);
				} catch (const StorageReadCapacityException &capacity) {
					if (!capacity.rows || capacity.rows >= count) {
						throw;
					}
					count = capacity.rows;
				}
			}
		}();
		state.first += count;
		if (!batch.data.size()) {
			continue;
		}
		DataChunk scanned;
		scanned.Initialize(BufferManager::GetBufferManager(*context.db).GetBufferAllocator(), state.scan_types,
		                   state.initialize_columns, MaxValue<idx_t>(batch.data.size(), 1));
		for (idx_t index = 0; index < state.projection.size(); ++index) {
			const auto &column = state.projection[index];
			if (column.column_id == COLUMN_IDENTIFIER_EMPTY) {
				scanned.data[index].Reference(Value::BOOLEAN(true), count_t(batch.data.size()));
			} else if (column.column_id == COLUMN_IDENTIFIER_ROW_ID) {
				idx_t largest = 0;
				for (const auto &target : batch.targets) {
					largest =
					    MaxValue<idx_t>(largest, ROW_TARGET_FIXED_BYTES + target.identity.encoded_primary_key.size());
				}
				StorageReservation scratch(BufferManager::GetBufferManager(*context.db), largest * 2 + 256);
				auto writer = FlatVector::Writer<string_t>(scanned.data[index], batch.data.size());
				for (const auto &target : batch.targets) {
					writer.WriteValue(EncodeRowTarget(target));
				}
			} else {
				scanned.data[index].Reference(batch.data.data[column.storage_index]);
			}
		}
		scanned.SetChildCardinality(batch.data.size());
		idx_t remaining = scanned.size();
		SelectionVector selection;
		selection.Initialize(nullptr);
		for (auto &filter : state.filters) {
			if (remaining == 0) {
				break;
			}
			ColumnSegment::FilterSelection(selection, scanned.data[filter.first], *filter.second, scanned.size(),
			                               remaining);
		}
		if (remaining == 0) {
			continue;
		}
		if (remaining != scanned.size()) {
			scanned.Slice(selection, remaining);
		}
		for (idx_t column = 0; column < state.output_projection.size(); ++column) {
			output.data[column].Reference(scanned.data[state.output_projection[column]]);
		}
		output.SetChildCardinality(scanned.size());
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
	function.filter_prune = true;
	return function;
}

} // namespace rocks_storage
} // namespace duckdb
