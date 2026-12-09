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
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"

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
	unique_ptr<ColumnScanCursor> cursor;
	vector<uint32_t> columns;
	vector<ProjectionColumn> projection;
	vector<ColumnPredicate> predicates;
	vector<idx_t> output_projection;
	vector<LogicalType> scan_types;
	vector<bool> initialize_columns;
	vector<pair<idx_t, unique_ptr<TableFilterState>>> filters;
	bool include_targets = false;
	idx_t tablet = 0;
	idx_t batch_rows = 0;
};

bool AppendStoragePredicates(const Expression &expression, const RocksScanState &scan,
                             vector<ColumnPredicate> &predicates) {
	const auto kind = expression.GetExpressionType();
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
	    kind == ExpressionType::CONJUNCTION_AND) {
		const auto &children = expression.Cast<BoundConjunctionExpression>().GetChildren();
		if (children.empty()) {
			return false;
		}
		for (const auto &child : children) {
			if (!AppendStoragePredicates(*child, scan, predicates)) {
				return false;
			}
		}
		return true;
	}
	optional_ptr<const Expression> subject;
	optional_ptr<const Value> constant;
	PredicateOperator operation;
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_OPERATOR &&
	    (kind == ExpressionType::OPERATOR_IS_NULL || kind == ExpressionType::OPERATOR_IS_NOT_NULL)) {
		const auto &children = expression.Cast<BoundOperatorExpression>().GetChildren();
		if (children.size() != 1) {
			return false;
		}
		subject = children[0].get();
		operation =
		    kind == ExpressionType::OPERATOR_IS_NULL ? PredicateOperator::IS_NULL : PredicateOperator::IS_NOT_NULL;
	} else if (BoundComparisonExpression::IsComparison(expression)) {
		const auto &comparison = expression.Cast<BoundFunctionExpression>();
		auto comparison_kind = kind;
		auto value = ExpressionFilter::TryGetColumnConstantComparison(comparison, comparison_kind);
		if (!value || value->GetValue().IsNull()) {
			return false;
		}
		const auto &left = BoundComparisonExpression::Left(comparison);
		subject = left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT
		              ? &BoundComparisonExpression::Right(comparison)
		              : &left;
		constant = &value->GetValue();
		switch (comparison_kind) {
		case ExpressionType::COMPARE_EQUAL:
			operation = PredicateOperator::EQUAL;
			break;
		case ExpressionType::COMPARE_LESSTHAN:
			operation = PredicateOperator::LESS;
			break;
		case ExpressionType::COMPARE_LESSTHANOREQUALTO:
			operation = PredicateOperator::LESS_OR_EQUAL;
			break;
		case ExpressionType::COMPARE_GREATERTHAN:
			operation = PredicateOperator::GREATER;
			break;
		case ExpressionType::COMPARE_GREATERTHANOREQUALTO:
			operation = PredicateOperator::GREATER_OR_EQUAL;
			break;
		default:
			return false;
		}
	} else {
		return false;
	}
	if (subject->GetExpressionClass() != ExpressionClass::BOUND_REF) {
		return false;
	}
	const auto index = subject->Cast<BoundReferenceExpression>().Index();
	if (index >= scan.scan_types.size() || !subject->GetReturnType().EqualsIncludingCollation(scan.scan_types[index]) ||
	    scan.projection[index].storage_index == DConstants::INVALID_INDEX) {
		return false;
	}
	const auto &type = scan.scan_types[index];
	if (type != LogicalType::BIGINT && type != LogicalType::DOUBLE && type != LogicalType::BOOLEAN &&
	    type.id() != LogicalTypeId::VARCHAR) {
		return false;
	}
	if (constant && type.id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(type).empty()) {
		return false;
	}
	ColumnPredicate predicate {scan.columns[scan.projection[index].storage_index], operation, std::nullopt};
	if (constant) {
		if (!constant->type().EqualsIncludingCollation(type)) {
			return false;
		}
		predicate.value = *constant;
	}
	predicates.push_back(std::move(predicate));
	return true;
}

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
		vector<ColumnPredicate> predicates;
		bool complete = true;
		for (const auto &filter : input.filters->ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			if (index >= state->projection.size()) {
				throw InternalException("Rocks scan filter column is out of range");
			}
			state->filters.emplace_back(index, TableFilterState::Initialize(context, filter.Filter()));
			BoundReferenceExpression column(state->scan_types[index], index);
			auto expression = filter.Filter().ToExpression(column);
			if (!AppendStoragePredicates(*expression, *state, predicates)) {
				complete = false;
			}
		}
		if (complete) {
			state->predicates = std::move(predicates);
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
		if (!state.cursor) {
			ScanReadPlan plan;
			plan.project_all_when_empty = false;
			plan.output_columns = state.columns;
			plan.predicates = state.predicates;
			plan.allow_pruning = !plan.predicates.empty();
			plan.batch_rows = uint32_t(MinValue(state.batch_rows, output.GetCapacity()));
			state.cursor = state.storage->OpenColumnScan(bind.entry->oid, tablet, plan, {}, state.include_targets);
		}
		auto next = state.cursor->Next();
		if (!next) {
			++state.tablet;
			state.cursor.reset();
			continue;
		}
		auto batch = std::move(*next);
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
			batch.Pin(scanned.data[index]);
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
