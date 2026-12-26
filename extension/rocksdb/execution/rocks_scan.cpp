#include "duckdb/rocksdb/rocks_catalog.hpp"
#include "duckdb/rocksdb/row_target_codec.hpp"
#include "rocks_scan_work.hpp"
#include "rocks_lookup_batch.hpp"
#include "rocks_planning_facts.hpp"
#include "duckdb/logging/planning_callback_profiler.hpp"
#include "duckdb/optimizer/join_filter_pushdown_optimizer.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include <map>
#include <set>
#include "rocks_scan_predicate.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "../storage/storage_reservation.hpp"
#include "duckdb/function/table_function.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/common/windows.hpp"
#include "duckdb/common/error_data.hpp"
#include "duckdb/common/profiler.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/execution/physical_operator.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/common/vector.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/planner/table_filter_set.hpp"
#include "duckdb/planner/table_filter_state.hpp"
#include "duckdb/storage/table/column_segment.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_between_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <mutex>
#include <tuple>

namespace duckdb {
namespace rocks_storage {
namespace {
bool CaptureStorageFiltering() {
#ifdef DUCKDB_WINDOWS
	// Module-local CRT environments can be stale in loadable extensions.
	wchar_t value[2];
	const auto length = GetEnvironmentVariableW(L"YIHUDB_ROCKS_SQL_PRUNING", value, 2);
	return length != 1 || value[0] != L'0';
#else
	const auto pruning = std::getenv("YIHUDB_ROCKS_SQL_PRUNING");
	return !pruning || std::string_view(pruning) != "0";
#endif
}

struct CompiledStoragePredicates {
	explicit CompiledStoragePredicates(BufferManager &manager) : reservation(manager, sizeof(*this) + 256) {
	}
	void Append(uint32_t column, PredicateOperator operation, optional_ptr<const Value> value) {
		const auto limit = ReadRequestOptions().max_workspace_bytes;
		const auto text_bytes = value && value->type().id() == LogicalTypeId::VARCHAR
		                            ? StringValue::Get(*value).capacity() + 1 + sizeof(string) + 64
		                            : 0;
		const auto capacity =
		    values.size() == values.capacity() ? MaxValue<idx_t>(1, values.capacity() * 2) : values.capacity();
		if (capacity > limit / sizeof(ColumnPredicate) || text_bytes > limit - retained ||
		    capacity * sizeof(ColumnPredicate) > limit - retained - text_bytes) {
			throw InvalidInputException("Compiled storage predicates exceed binding workspace capacity");
		}
		const auto bytes = retained + text_bytes + capacity * sizeof(ColumnPredicate);
		// Growth retains the previous allocation until reserve succeeds.
		reservation.Resize(bytes + (capacity != values.capacity() ? values.capacity() * sizeof(ColumnPredicate) : 0));
		values.reserve(capacity);
		values.push_back({column, operation, value ? std::optional<Value>(*value) : std::nullopt});
		retained += text_bytes;
		reservation.Resize(bytes);
	}
	bool Equals(const CompiledStoragePredicates &other) const {
		if (pruning_only != other.pruning_only || values.size() != other.values.size()) {
			return false;
		}
		for (idx_t i = 0; i < values.size(); ++i) {
			const auto &left = values[i];
			const auto &right = other.values[i];
			if (left.column_id != right.column_id || left.operation != right.operation ||
			    left.value.has_value() != right.value.has_value() ||
			    (left.value && (!left.value->type().EqualsIncludingCollation(right.value->type()) ||
			                    !Value::NotDistinctFrom(*left.value, *right.value)))) {
				return false;
			}
		}
		return true;
	}
	StorageReservation reservation;
	idx_t retained = sizeof(*this) + 256;
	vector<ColumnPredicate> values;
	bool pruning_only = false;
};

struct BoundScanDependencies {
	BoundScanDependencies(BufferManager &manager, bool known, vector<uint32_t> columns)
	    : reservation(manager, sizeof(*this) + columns.capacity() * sizeof(uint32_t) + 128), known(known),
	      columns(std::move(columns)) {
	}
	StorageReservation reservation;
	bool known;
	vector<uint32_t> columns;
};

struct RocksScanBind;

struct BoundScanStatistics {
	explicit BoundScanStatistics(BufferManager &manager) : reservation(manager, sizeof(*this) + 128) {
	}
	StorageReservation reservation;
	std::mutex lock;
	// Complex filters and derived table filters can alternate between explicit absence and a compiled range.
	weak_ptr<RocksScanBind> nonempty_capture;
	weak_ptr<RocksScanBind> empty_capture;
	shared_ptr<PlanningFactsState> facts;
	std::optional<idx_t> facts_source;
	bool dependencies_prepared = false;
	shared_ptr<const BoundScanDependencies> dependencies;
	bool captured = false;
	std::optional<idx_t> visible_rows;
	bool columns_captured = false;
	std::optional<AnalyzedStatistics> columns;
	vector<uint32_t> column_ids;
};

struct FrozenPrimaryLookup {
	FrozenPrimaryLookup(ClientContext &context, vector<Value> values, idx_t bytes)
	    : reservation(BufferManager::GetBufferManager(*context.db), bytes), keys(std::move(values)) {
	}
	bool Equals(const FrozenPrimaryLookup &other) const {
		if (keys.size() != other.keys.size()) {
			return false;
		}
		for (idx_t i = 0; i < keys.size(); ++i) {
			if (!keys[i].type().EqualsIncludingCollation(other.keys[i].type()) ||
			    !Value::NotDistinctFrom(keys[i], other.keys[i])) {
				return false;
			}
		}
		return true;
	}
	StorageReservation reservation;
	vector<Value> keys;
};

struct RocksScanBind final : public FunctionData {
	RocksScanBind(shared_ptr<RocksTableEntry> entry, shared_ptr<StorageSnapshot> view, bool storage_filtering,
	              shared_ptr<BoundScanStatistics> statistics,
	              shared_ptr<const CompiledStoragePredicates> predicates = nullptr,
	              ScanReadMode read_mode = ScanReadMode::Full, idx_t planned_batch_rows = 0,
	              shared_ptr<const FrozenScanPredicate> native_predicate = nullptr,
	              shared_ptr<const FrozenScanFilters> native_filters = nullptr,
	              shared_ptr<const FrozenPrimaryLookup> lookup = nullptr)
	    : entry(std::move(entry)), view(std::move(view)), statistics(std::move(statistics)),
	      storage_filtering(storage_filtering), storage_predicates(std::move(predicates)), read_mode(read_mode),
	      planned_batch_rows(planned_batch_rows), native_predicate(std::move(native_predicate)),
	      native_filters(std::move(native_filters)), lookup(std::move(lookup)) {
	}
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<RocksScanBind>(entry, view, storage_filtering, statistics, storage_predicates, read_mode,
		                                planned_batch_rows, native_predicate, native_filters, lookup);
	}
	bool Equals(const FunctionData &other) const override {
		const auto &scan = other.Cast<RocksScanBind>();
		return entry->oid == scan.entry->oid && entry->Owner().GetOid() == scan.entry->Owner().GetOid() &&
		       view == scan.view && storage_filtering == scan.storage_filtering && read_mode == scan.read_mode &&
		       planned_batch_rows == scan.planned_batch_rows &&
		       ((!lookup && !scan.lookup) || (lookup && scan.lookup && lookup->Equals(*scan.lookup))) &&
		       ((!native_predicate && !scan.native_predicate) ||
		        (native_predicate && scan.native_predicate &&
		         native_predicate->columns == scan.native_predicate->columns &&
		         native_predicate->expression->Equals(*scan.native_predicate->expression))) &&
		       ((!native_filters && !scan.native_filters) ||
		        (native_filters && scan.native_filters &&
		         native_filters->filters->Equals(*scan.native_filters->filters))) &&
		       ((!storage_predicates && !scan.storage_predicates) ||
		        (storage_predicates && scan.storage_predicates &&
		         storage_predicates->Equals(*scan.storage_predicates)));
	}
	shared_ptr<RocksTableEntry> entry;
	const shared_ptr<StorageSnapshot> view;
	const shared_ptr<BoundScanStatistics> statistics;
	const bool storage_filtering;
	const shared_ptr<const CompiledStoragePredicates> storage_predicates;
	const ScanReadMode read_mode;
	const idx_t planned_batch_rows;
	const shared_ptr<const FrozenScanPredicate> native_predicate;
	const shared_ptr<const FrozenScanFilters> native_filters;
	const shared_ptr<const FrozenPrimaryLookup> lookup;
};

bool IsRocksPlanningSource(const LogicalGet &get) {
	if (!get.bind_data || !get.function.get_table_entry) {
		return false;
	}
	auto entry = get.function.get_table_entry(get.bind_data.get());
	return entry && entry->ParentCatalog().GetCatalogType() == "rocksdb";
}

void InvalidateRocksPlanningDependencies(LogicalOperator &root, idx_t depth = 0) {
	if (depth >= 1000) {
		throw OutOfMemoryException("Rocks dependency invalidation depth exceeded");
	}
	if (root.type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = root.Cast<LogicalGet>();
		if (IsRocksPlanningSource(get)) {
			auto &statistics = *get.bind_data->Cast<RocksScanBind>().statistics;
			statistics.dependencies_prepared = true;
			statistics.dependencies.reset();
		}
	}
	for (auto &child : root.children) {
		InvalidateRocksPlanningDependencies(*child, depth + 1);
	}
}

bool StagedSourceInputsValid(const LogicalGet &get, const RocksScanBind &binding) {
	if (!get.parameters.empty() || !get.named_parameters.empty()) {
		return false;
	}
	for (const auto &column : get.GetColumnIds()) {
		const auto id = column.GetPrimaryIndex();
		if (column.HasChildren() || id == COLUMN_IDENTIFIER_ROW_ID) {
			return false;
		}
		if (id == COLUMN_IDENTIFIER_EMPTY) {
			auto found = get.virtual_columns.find(id);
			if (found == get.virtual_columns.end() || found->second.type != LogicalType::BOOLEAN) {
				return false;
			}
		} else {
			const auto &columns = binding.entry->GetColumns();
			if (id >= get.returned_types.size() || id >= columns.PhysicalColumnCount() ||
			    !get.GetColumnType(column).EqualsIncludingCollation(columns.GetColumn(PhysicalIndex(id)).Type())) {
				return false;
			}
		}
	}
	return true;
}

struct FrozenSourcePlan final : public TableScanPlan {
	FrozenSourcePlan(ClientContext &context, const LogicalGet &get, idx_t bytes, idx_t batch_rows,
	                 shared_ptr<const FrozenScanPredicate> predicate = nullptr,
	                 shared_ptr<const CompiledStoragePredicates> derived = nullptr,
	                 shared_ptr<const FrozenPrimaryLookup> lookup = nullptr)
	    : reservation(BufferManager::GetBufferManager(*context.db),
	                  sizeof(*this) + 1024 + (get.GetColumnIds().size() + get.returned_types.size()) * 1024),
	      function(get.function), original(get.bind_data->Copy()), columns(get.GetColumnIds()),
	      projection(get.projection_ids), types(get.returned_types), batch_rows(batch_rows),
	      dependencies_prepared(get.bind_data->Cast<RocksScanBind>().statistics->dependencies_prepared),
	      dependencies(get.bind_data->Cast<RocksScanBind>().statistics->dependencies), predicate(std::move(predicate)),
	      filters(make_shared_ptr<FrozenScanFilters>(context, get, bytes)), derived(std::move(derived)),
	      lookup(std::move(lookup)) {
	}

	void Bind(ClientContext &context, LogicalOperator &op) const override {
		if (op.type != LogicalOperatorType::LOGICAL_GET) {
			throw InvalidInputException("Frozen source requires its captured scan");
		}
		auto &get = op.Cast<LogicalGet>();
		context.InterruptCheck();
		if (!get.bind_data || !(function == get.function)) {
			throw InvalidInputException("Frozen Rocks source differs from its frozen plan");
		}
		const auto &binding = get.bind_data->Cast<RocksScanBind>();
		const auto &current_dependencies = binding.statistics->dependencies;
		if (dependencies_prepared != binding.statistics->dependencies_prepared ||
		    bool(dependencies) != bool(current_dependencies) ||
		    (dependencies && (dependencies->known != current_dependencies->known ||
		                      dependencies->columns != current_dependencies->columns))) {
			throw InvalidInputException("Frozen Rocks source dependency proof differs from its frozen plan");
		}
		auto active_facts = PlanningFactsState::Current(context);
		if (active_facts && binding.statistics->facts != active_facts) {
			throw InvalidInputException("Frozen source binding bypassed its active planning facts scope");
		}

		if (!(function == get.function) || !get.bind_data || !original->Equals(*get.bind_data) ||
		    columns != get.GetColumnIds() || projection != get.projection_ids || types != get.returned_types ||
		    !StagedSourceInputsValid(get, binding) || (!lookup && get.dynamic_filters) ||
		    filters->filters->ColumnFilterCount() != get.table_filters.ColumnFilterCount() ||
		    filters->filters->GetMultiColumnFilters().size() != get.table_filters.GetMultiColumnFilters().size()) {
			throw InvalidInputException("Frozen Rocks source differs from its frozen plan");
		}
		idx_t current_bytes = 0;
		bool bounded = true;
		get.table_filters.VisitFilters([&](const TableFilter &filter, array_ptr<const ProjectionIndex>) {
			bounded = bounded && filter.filter_type == TableFilterType::EXPRESSION_FILTER &&
			          MeasureScanExpression(*filter.Cast<ExpressionFilter>().expr, current_bytes);
		});
		if (!bounded || current_bytes > filters->reservation.bytes) {
			throw InvalidInputException("Frozen Rocks filter exceeds its captured metadata bound");
		}
		StorageReservation scratch(BufferManager::GetBufferManager(*context.db), filters->reservation.bytes);
		auto current = make_shared_ptr<FrozenScanFilters>(context, get, filters->reservation.bytes);
		if (!filters->filters->Equals(*current->filters)) {
			throw InvalidInputException("Frozen Rocks filter differs from its frozen plan");
		}

		get.bind_data = make_uniq<RocksScanBind>(binding.entry, binding.view, binding.storage_filtering,
		                                         binding.statistics, derived ? derived : binding.storage_predicates,
		                                         lookup ? ScanReadMode::Full : ScanReadMode::EarlySelectionLate,
		                                         batch_rows, predicate, filters, lookup);
	}
	StorageReservation reservation;
	BoundTableFunction function;
	unique_ptr<FunctionData> original;
	vector<ColumnIndex> columns;
	vector<ProjectionIndex> projection;
	vector<LogicalType> types;
	idx_t batch_rows;
	bool dependencies_prepared;
	shared_ptr<const BoundScanDependencies> dependencies;
	shared_ptr<const FrozenScanPredicate> predicate;
	shared_ptr<const FrozenScanFilters> filters;
	shared_ptr<const CompiledStoragePredicates> derived;
	shared_ptr<const FrozenPrimaryLookup> lookup;
};

shared_ptr<const CompiledStoragePredicates>
CompileResidualStoragePredicates(ClientContext &context, const LogicalGet &get, const Expression &predicate);

shared_ptr<const TableScanPlan> PlanStagedSource(ClientContext &context, const LogicalGet &get,
                                                 shared_ptr<TableFunctionInfo> &state,
                                                 shared_ptr<const FrozenScanPredicate> residual = nullptr,
                                                 optional_ptr<const vector<idx_t>> final_output = nullptr) {
	try {
		context.InterruptCheck();
		const auto &binding = get.bind_data->Cast<RocksScanBind>();
		if (binding.read_mode != ScanReadMode::Full || binding.lookup || get.dynamic_filters ||
		    (get.table_filters.HasMultiColumnFilters() && !residual) ||
		    (!get.table_filters.ColumnFilterCount() && !residual) ||
		    (binding.storage_filtering && !binding.storage_predicates && !residual)) {
			return nullptr;
		}
		const auto limit = ReadRequestOptions().max_workspace_bytes;
		idx_t bytes = sizeof(FrozenSourcePlan) + 1024;
		if (get.GetColumnIds().size() > limit / 1024 || get.returned_types.size() > limit / 1024) {
			return nullptr;
		}
		if (!StagedSourceInputsValid(get, binding)) {
			return nullptr;
		}
		bytes += (get.GetColumnIds().size() + get.returned_types.size()) * 1024;
		StorageReservation preparation(BufferManager::GetBufferManager(*context.db),
		                               (get.GetColumnIds().size() + get.returned_types.size()) * sizeof(uint32_t) * 4 +
		                                   1024);
		if (binding.statistics->facts_source && !binding.statistics->dependencies_prepared) {
			if (binding.statistics->facts->Mode() == PlanningFactsMode::Archive) {
				throw InvalidInputException("Missing archived scan dependency preparation");
			}
			binding.statistics->facts->MarkIncomplete();
			return nullptr;
		}
		if (binding.statistics->dependencies_prepared &&
		    (!binding.statistics->dependencies || !binding.statistics->dependencies->known)) {
			return nullptr;
		}
		StagedScanWork request;
		vector<uint32_t> all;
		for (const auto &column : get.GetColumnIds()) {
			if (column.GetPrimaryIndex() != COLUMN_IDENTIFIER_EMPTY) {
				all.push_back(uint32_t(column.GetPrimaryIndex() + 1));
			}
		}

		for (const auto &filter : get.table_filters.ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			if (index >= get.GetColumnIds().size() ||
			    filter.Filter().filter_type != TableFilterType::EXPRESSION_FILTER) {
				return nullptr;
			}
			const auto &original = *filter.Filter().Cast<ExpressionFilter>().expr;
			if (!MeasureScanExpression(original, bytes)) {
				return nullptr;
			}
			auto captured = CopyFrozenScanExpression(original);
			const auto &expression = *captured;
			if (expression.IsVolatile() || expression.CanThrow() || !expression.IsConsistent() ||
			    ExpressionFilter::ContainsInternalTableFilterFunction(expression)) {
				return nullptr;
			}
			const auto id = get.GetColumnIds()[index].GetPrimaryIndex();
			if (id == COLUMN_IDENTIFIER_EMPTY) {
				return nullptr;
			}
			request.early_columns.push_back(uint32_t(id + 1));
		}
		for (const auto &filter : get.table_filters.GetMultiColumnFilters()) {
			if (filter->filter_type != TableFilterType::EXPRESSION_FILTER ||
			    !MeasureScanExpression(*filter->Cast<ExpressionFilter>().expr, bytes)) {
				return nullptr;
			}
		}
		if (residual) {
			std::function<void(const Expression &)> collect = [&](const Expression &node) {
				if (node.GetExpressionClass() == ExpressionClass::BOUND_REF) {
					const auto index = node.Cast<BoundReferenceExpression>().Index();
					request.early_columns.push_back(uint32_t(get.GetColumnIds()[index].GetPrimaryIndex() + 1));
				}
				ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) { collect(child); });
			};
			collect(*residual->expression);
		}
		if (final_output) {
			for (auto index : *final_output) {
				if (index >= get.GetColumnIds().size()) {
					return nullptr;
				}
				const auto id = get.GetColumnIds()[index].GetPrimaryIndex();
				if (id != COLUMN_IDENTIFIER_EMPTY) {
					request.final_columns.push_back(uint32_t(id + 1));
				}
			}
		} else if (!get.types.empty()) {
			if (get.projection_ids.empty()) {
				request.final_columns = all;
			} else {
				for (auto index : get.projection_ids) {
					if (index.GetIndex() >= get.GetColumnIds().size()) {
						return nullptr;
					}
					const auto id = get.GetColumnIds()[index.GetIndex()].GetPrimaryIndex();
					if (id != COLUMN_IDENTIFIER_EMPTY) {
						request.final_columns.push_back(uint32_t(id + 1));
					}
				}
			}
		}
		if (binding.statistics->dependencies) {
			for (auto id : binding.statistics->dependencies->columns) {
				if (std::find(all.begin(), all.end(), id) == all.end()) {
					return nullptr;
				}
				request.early_columns.push_back(id);
			}
		}
		std::sort(all.begin(), all.end());
		all.erase(std::unique(all.begin(), all.end()), all.end());
		request.batch_rows =
		    MinValue<idx_t>(STANDARD_VECTOR_SIZE,
		                    StorageReadRowCapacity(binding.entry->Owner().Domain()->Options(),
		                                           binding.view->Table(binding.entry->oid).definition, all, false));
		if (binding.statistics->facts_source) {
			const auto captured = binding.statistics->facts->BatchRows(*binding.statistics->facts_source, all.size());
			if (captured != request.batch_rows) {
				throw InvalidInputException("Staged source batch capacity differs from archived proof");
			}
			request.batch_rows = captured;
		}
		if (!request.batch_rows) {
			return nullptr;
		}
		shared_ptr<const CompiledStoragePredicates> derived;
		if (residual && binding.storage_filtering && !binding.storage_predicates) {
			derived = CompileResidualStoragePredicates(context, get, *residual->expression);
		}
		optional_ptr<const vector<ColumnPredicate>> predicates;
		if (derived) {
			predicates = &derived->values;
		} else if (binding.storage_predicates) {
			predicates = &binding.storage_predicates->values;
		}

		if (binding.statistics->dependencies && !binding.statistics->dependencies->columns.empty() &&
		    binding.storage_filtering && predicates && !predicates->empty()) {
			return nullptr;
		}

		auto work = EstimateRocksScanWork(context, get, state, binding.entry, binding.view, binding.storage_filtering,
		                                  predicates, &request, binding.statistics->facts,
		                                  binding.statistics->facts_source, std::nullopt, 1,
		                                  binding.storage_predicates && binding.storage_predicates->pruning_only);
		if (!work) {
			return nullptr;
		}
		auto plan = make_shared_ptr<FrozenSourcePlan>(context, get, bytes, request.batch_rows, residual, derived);
		if (residual) {
			work->native_filter_rows += work->selection_rows * double(residual->nodes + 1);
		}
		plan->work = *work;
		return plan;
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	return nullptr;
}

shared_ptr<const TableScanPlan> GetStagedScan(ClientContext &context, const LogicalGet &get,
                                              shared_ptr<TableFunctionInfo> &state) {
	return PlanStagedSource(context, get, state);
}

std::optional<vector<Value>> PrimaryEqualities(const Expression &expression, const LogicalType &type) {
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
		const bool disjunction = expression.GetExpressionType() == ExpressionType::CONJUNCTION_OR;
		vector<Value> values;
		for (const auto &child : expression.Cast<BoundConjunctionExpression>().GetChildren()) {
			auto part = PrimaryEqualities(*child, type);
			if (!part) {
				if (disjunction) {
					return std::nullopt;
				}
				continue;
			}
			if (!disjunction) {
				return part;
			}
			for (auto &value : *part) {
				values.push_back(std::move(value));
			}
		}
		return values.empty() ? std::nullopt : std::optional<vector<Value>>(std::move(values));
	}
	if (ExpressionFilter::IsNativeInFilter(expression)) {
		const auto &children = expression.Cast<BoundOperatorExpression>().GetChildren();
		if (!children[0]->GetReturnType().EqualsIncludingCollation(type)) {
			return std::nullopt;
		}
		vector<Value> values;
		for (idx_t i = 1; i < children.size(); ++i) {
			const auto &value = children[i]->Cast<BoundConstantExpression>().GetValue();
			if (!value.type().EqualsIncludingCollation(type)) {
				return std::nullopt;
			}
			if (!value.IsNull()) {
				values.push_back(value);
			}
		}
		return values.empty() ? std::nullopt : std::optional<vector<Value>>(std::move(values));
	}
	if (!BoundComparisonExpression::IsComparison(expression)) {
		return std::nullopt;
	}
	auto kind = expression.GetExpressionType();
	const auto &comparison = expression.Cast<BoundFunctionExpression>();
	auto constant = ExpressionFilter::TryGetColumnConstantComparison(comparison, kind);
	if (!constant || kind != ExpressionType::COMPARE_EQUAL || constant->GetValue().IsNull() ||
	    !constant->GetValue().type().EqualsIncludingCollation(type)) {
		return std::nullopt;
	}
	const auto &left = BoundComparisonExpression::Left(comparison);
	const auto &subject = left.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT
	                          ? BoundComparisonExpression::Right(comparison)
	                          : left;
	if (subject.GetExpressionClass() != ExpressionClass::BOUND_REF ||
	    subject.Cast<BoundReferenceExpression>().Index() != 0 ||
	    !subject.GetReturnType().EqualsIncludingCollation(type)) {
		return std::nullopt;
	}
	return vector<Value> {constant->GetValue()};
}

shared_ptr<const TableScanPlan> GetLookupScan(ClientContext &context, const LogicalGet &get,
                                              shared_ptr<TableFunctionInfo> &state) {
	PlanningCallbackProfiler<> profile(context, "lookup", "Rocks planning");
	try {
		context.InterruptCheck();
		const auto &binding = get.bind_data->Cast<RocksScanBind>();
		if (binding.read_mode != ScanReadMode::Full || binding.lookup || binding.native_predicate ||
		    get.table_filters.HasMultiColumnFilters() ||
		    !StagedSourceInputsValid(get, binding)) {
			return nullptr;
		}
		const auto &definition = binding.view->Table(binding.entry->oid).definition;
		if (!definition.primary_key_column || definition.columns.empty() ||
		    definition.columns.front().column_id != definition.primary_key_column) {
			return nullptr;
		}
		bool primary_filter = false;
		for (const auto &filter : get.table_filters.ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			primary_filter |= index < get.GetColumnIds().size() &&
			                  get.GetColumnIds()[index].GetPrimaryIndex() + 1 == definition.primary_key_column;
		}
		if (!primary_filter) {
			return nullptr;
		}
		const auto &type = definition.columns.front().type;
		if ((type != LogicalType::BIGINT && type.id() != LogicalTypeId::VARCHAR) ||
		    (type.id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(type).empty())) {
			return nullptr;
		}
		const auto limit = ReadRequestOptions().max_workspace_bytes;
		if (get.GetColumnIds().size() > limit / 1024 || get.returned_types.size() > limit / 1024) {
			return nullptr;
		}
		if (binding.statistics->facts_source && !binding.statistics->dependencies_prepared) {
			if (binding.statistics->facts->Mode() == PlanningFactsMode::Archive) {
				throw InvalidInputException("Missing archived scan dependency preparation");
			}
			binding.statistics->facts->MarkIncomplete();
			return nullptr;
		}
		if (binding.statistics->dependencies_prepared &&
		    (!binding.statistics->dependencies || !binding.statistics->dependencies->known)) {
			return nullptr;
		}
		idx_t bytes = sizeof(FrozenSourcePlan) + 1024;
		StorageReservation preparation(BufferManager::GetBufferManager(*context.db), 1024);
		std::optional<vector<Value>> keys;
		for (const auto &filter : get.table_filters.ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			if (index >= get.GetColumnIds().size() ||
			    filter.Filter().filter_type != TableFilterType::EXPRESSION_FILTER) {
				return nullptr;
			}
			const auto &expression = *filter.Filter().Cast<ExpressionFilter>().expr;
			if (!MeasureScanExpression(expression, bytes)) {
				return nullptr;
			}
			if (bytes > limit / 3) {
				return nullptr;
			}
			optional_ptr<const Expression> probe_expression = &expression;
			const bool primary = get.GetColumnIds()[index].GetPrimaryIndex() + 1 == definition.primary_key_column;
			if (primary && ExpressionFilter::IsRootOptionalExpression(expression)) {
				const auto &arguments = expression.Cast<BoundFunctionExpression>().GetChildren();
				if (arguments.size() != 1 || arguments[0]->GetExpressionClass() != ExpressionClass::BOUND_REF ||
				    arguments[0]->Cast<BoundReferenceExpression>().Index() != 0 ||
				    !arguments[0]->GetReturnType().EqualsIncludingCollation(type)) {
					return nullptr;
				}
				auto child = ExpressionFilter::GetOptionalFilterChild(expression);
				if (!child || !ExpressionFilter::IsNativeInFilter(*child) || bytes > limit / 3) {
					return nullptr;
				}
				// Static IN supplies probe keys only; the original optional hint and residual remain frozen.
				probe_expression = child;
			}
			preparation.Resize(bytes * 3);
			auto frozen = CopyFrozenScanExpression(*probe_expression);
			if (frozen->IsVolatile() || frozen->CanThrow() || !frozen->IsConsistent() ||
			    ExpressionFilter::ContainsInternalTableFilterFunction(*frozen)) {
				return nullptr;
			}
			if (get.GetColumnIds()[index].GetPrimaryIndex() + 1 == definition.primary_key_column) {
				if (auto values = PrimaryEqualities(*frozen, type)) {
					keys = std::move(values);
				}
			}
		}
		if (!keys || keys->empty()) {
			return nullptr;
		}
		std::sort(keys->begin(), keys->end());
		keys->erase(std::unique(keys->begin(), keys->end(),
		                        [](const Value &a, const Value &b) { return Value::NotDistinctFrom(a, b); }),
		            keys->end());
		idx_t key_bytes = sizeof(FrozenPrimaryLookup) + 128;
		const auto spare = keys->capacity() - keys->size();
		if (spare > limit / sizeof(Value) || !AddScanCaptureBytes(key_bytes, spare * sizeof(Value))) {
			return nullptr;
		}
		idx_t encoded_bytes = 0;
		for (const auto &key : *keys) {
			if (!MeasureScanValue(key, key_bytes, 0)) {
				return nullptr;
			}
			try {
				const auto size = type.id() == LogicalTypeId::VARCHAR
				                      ? EncodedPrimaryKeySize(std::string_view(StringValue::Get(key)))
				                      : EncodedPrimaryKeySize(key.GetValue<int64_t>());
				if (!AddScanCaptureBytes(encoded_bytes, size)) {
					return nullptr;
				}
			} catch (const std::invalid_argument &) {
				// SQL constants can lie outside the original index-key contract.
				return nullptr;
			}
		}
		profile.Mark(0);
		auto work = EstimateRocksScanWork(context, get, state, binding.entry, binding.view, binding.storage_filtering,
		                                  nullptr, nullptr, binding.statistics->facts, binding.statistics->facts_source,
		                                  encoded_bytes, keys->size());
		profile.Mark(1);
		if (!work) {
			return nullptr;
		}
		auto lookup = make_shared_ptr<FrozenPrimaryLookup>(context, std::move(*keys), key_bytes);
		auto plan = make_shared_ptr<FrozenSourcePlan>(context, get, bytes, 0, nullptr, nullptr, std::move(lookup));
		plan->work = *work;
		return plan;
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	return nullptr;
}

struct StagedFilterPlan final : public TableScanPlan {
	StagedFilterPlan(shared_ptr<const TableScanPlan> source, shared_ptr<const FrozenScanPredicate> predicate,
	                 const vector<idx_t> &final_output)
	    : source(std::move(source)), predicate(std::move(predicate)) {
		work = this->source->work;
		compact_output = true;
		final_columns = final_output;
	}
	void Bind(ClientContext &context, LogicalOperator &op) const override {
		if (op.type != LogicalOperatorType::LOGICAL_FILTER) {
			throw InvalidInputException("Staged Filter requires its captured operator");
		}
		auto &filter = op.Cast<LogicalFilter>();
		if (filter.children.size() != 1 || filter.expressions.empty()) {
			throw InvalidInputException("Staged Filter differs from its captured input");
		}
		optional_ptr<LogicalOperator> input = filter.children[0].get();
		while (input->type == LogicalOperatorType::LOGICAL_PROJECTION && input->children.size() == 1) {
			input = input->children[0].get();
		}
		if (input->type != LogicalOperatorType::LOGICAL_GET) {
			throw InvalidInputException("Staged Filter lost its direct source lineage");
		}
		auto &get = input->Cast<LogicalGet>();
		idx_t current_bytes = 0;
		for (const auto &expression : filter.expressions) {
			if (!MeasureScanExpression(*expression, current_bytes) || current_bytes > predicate->bytes) {
				throw InvalidInputException("Staged Filter exceeds its captured predicate bound");
			}
		}
		StorageReservation scratch(BufferManager::GetBufferManager(*context.db), predicate->bytes * 2 + 1024);
		vector<unique_ptr<Expression>> normalized;
		for (const auto &expression : filter.expressions) {
			auto copy = NormalizeScanFilter(*expression, *filter.children[0], get);
			if (!copy) {
				throw InvalidInputException("Staged Filter changed its source dependencies");
			}
			normalized.push_back(std::move(copy));
		}
		auto complete = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(normalized));
		if (!predicate->expression->Equals(*complete)) {
			throw InvalidInputException("Staged Filter changed its complete captured predicate");
		}
		auto outputs = filter.GetColumnBindings();
		if (outputs.size() != final_columns.size() || filter.types.size() != outputs.size()) {
			throw InvalidInputException("Staged Filter changed its final output layout");
		}
		for (idx_t i = 0; i < outputs.size(); ++i) {
			BoundColumnRefExpression reference(filter.types[i], outputs[i]);
			auto index = ScanReferenceIndex(reference, *filter.children[0], get);
			if (!index.IsValid() || index.GetIndex() != final_columns[i]) {
				throw InvalidInputException("Staged Filter changed its final column dependencies");
			}
			if (index.GetIndex() >= get.GetColumnIds().size() ||
			    !filter.types[i].EqualsIncludingCollation(get.GetColumnType(get.GetColumnIds()[index.GetIndex()])) ||
			    (get.GetColumnIds()[index.GetIndex()].GetPrimaryIndex() == COLUMN_IDENTIFIER_EMPTY &&
			     filter.types[i] != LogicalType::BOOLEAN)) {
				throw InvalidInputException("Staged Filter changed its final output type");
			}
		}
		source->Bind(context, get);
		filter.expressions.clear();
	}
	shared_ptr<const TableScanPlan> source;
	shared_ptr<const FrozenScanPredicate> predicate;
};

bool ExactResidualConjunction(const Expression &expression, const LogicalGet &get) {
	if (expression.GetExpressionType() == ExpressionType::CONJUNCTION_AND) {
		const auto &children = expression.Cast<BoundConjunctionExpression>().GetChildren();
		if (children.empty()) {
			return false;
		}
		for (const auto &child : children) {
			if (!ExactResidualConjunction(*child, get)) {
				return false;
			}
		}
		return true;
	}
	if (expression.GetReturnType() != LogicalType::BOOLEAN || expression.IsVolatile() || expression.CanThrow() ||
	    !expression.IsConsistent() || ExpressionFilter::ContainsInternalTableFilterFunction(expression)) {
		return false;
	}
	vector<idx_t> used;
	bool valid = true;
	std::function<void(const Expression &)> inspect = [&](const Expression &node) {
		if (node.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF ||
		    node.GetExpressionClass() == ExpressionClass::BOUND_PARAMETER) {
			valid = false;
		}
		if (node.GetExpressionClass() == ExpressionClass::BOUND_REF) {
			const auto &reference = node.Cast<BoundReferenceExpression>();
			const auto index = reference.Index();
			if (index >= get.GetColumnIds().size()) {
				valid = false;
				return;
			}
			const auto &column = get.GetColumnIds()[index];
			const auto id = column.GetPrimaryIndex();
			if (column.HasChildren() || id >= get.returned_types.size() ||
			    !get.returned_types[id].EqualsIncludingCollation(reference.GetReturnType())) {
				valid = false;
				return;
			}
			if (std::find(used.begin(), used.end(), index) == used.end()) {
				used.push_back(index);
			}
		}
		ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) { inspect(child); });
	};
	inspect(expression);
	return valid && used.size() == 1;
}

shared_ptr<const TableScanPlan> GetStagedFilter(ClientContext &context, const LogicalGet &get,
                                                const vector<unique_ptr<Expression>> &predicates,
                                                const vector<idx_t> &final_columns,
                                                shared_ptr<TableFunctionInfo> &state) {
	try {
		context.InterruptCheck();
		if (predicates.empty() || final_columns.size() > ReadRequestOptions().max_workspace_bytes / sizeof(idx_t) / 2 ||
		    !get.function.projection_pushdown ||
		    (!get.function.filter_pushdown && get.table_filters.ColumnFilterCount())) {
			return nullptr;
		}
		idx_t bytes = sizeof(FrozenScanPredicate) + get.GetColumnIds().size() * sizeof(ColumnIndex) * 2 +
		              final_columns.size() * sizeof(idx_t) * 2 + 2048;
		for (const auto &predicate : predicates) {
			if (!MeasureScanExpression(*predicate, bytes)) {
				return nullptr;
			}
		}
		StorageReservation preparation(BufferManager::GetBufferManager(*context.db), bytes);
		vector<unique_ptr<Expression>> copied;
		for (const auto &predicate : predicates) {
			copied.push_back(CopyFrozenScanExpression(*predicate));
		}
		auto complete = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(copied));
		if (!ExactResidualConjunction(*complete, get)) {
			return nullptr;
		}
		auto frozen = make_shared_ptr<FrozenScanPredicate>(context, get.GetColumnIds(), *complete, bytes);
		auto source = PlanStagedSource(context, get, state, frozen, &final_columns);
		return source ? make_shared_ptr<StagedFilterPlan>(std::move(source), std::move(frozen), final_columns)
		              : nullptr;
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	return nullptr;
}

void CaptureColumnStatistics(ClientContext &context, const RocksScanBind &binding) {
	auto &captured = *binding.statistics;
	if (!captured.columns_captured) {
		const auto table = binding.view->Table(binding.entry->oid);
		if (table.definition.tablets.size() == 1) {
			const auto count = table.definition.columns.size();
			if (count > ReadRequestOptions().max_workspace_bytes / sizeof(uint32_t)) {
				throw OutOfMemoryException("Analyzed column mapping exceeds binding capacity");
			}
			captured.reservation.Resize(sizeof(captured) + 128 + count * sizeof(uint32_t));
			captured.column_ids.resize(count);
			for (idx_t i = 0; i < count; ++i) {
				captured.column_ids[i] = table.definition.columns[i].column_id;
			}
		}
		auto observe = [&]() -> std::optional<AnalyzedStatistics> {
			if (table.definition.tablets.size() != 1) {
				return std::nullopt;
			}
			return binding.view->GetColumnStatistics(binding.entry->oid, table.definition.tablets[0]);
		};
		captured.columns = captured.facts_source
		                       ? captured.facts->Columns(*captured.facts_source, observe, captured.facts)
		                       : observe();
		context.InterruptCheck();
		captured.columns_captured = true;
	}
}

unique_ptr<NodeStatistics> GetCardinality(ClientContext &context, const FunctionData *data) {
	if (!data) {
		return nullptr;
	}
	context.InterruptCheck();
	const auto &binding = data->Cast<RocksScanBind>();
	auto &captured = *binding.statistics;
	std::lock_guard<std::mutex> guard(captured.lock);
	context.InterruptCheck();
	if (!captured.captured) {
		auto observe = [&]() -> std::optional<idx_t> {
			std::optional<idx_t> rows;
			try {
				StatsOptions limits;
				limits.collect_visible_rows = true;
				limits.max_input_bytes = 16ULL << 20;
				auto remaining_tablets = limits.max_groups;
				idx_t total = 0;
				bool complete = true;
				const auto table = binding.view->Table(binding.entry->oid);
				for (auto tablet : table.definition.tablets) {
					context.InterruptCheck();
					if (!remaining_tablets || !limits.max_groups || !limits.max_input_bytes) {
						complete = false;
						break;
					}
					--remaining_tablets;
					const auto stats = binding.view->GetStats(binding.entry->oid, tablet, limits);
					context.InterruptCheck();
					if (stats.has_more || !stats.visible_row_count ||
					    *stats.visible_row_count > std::numeric_limits<idx_t>::max() - total) {
						complete = false;
						break;
					}
					total += *stats.visible_row_count;
					limits.max_groups -= uint32_t(stats.group_count);
					limits.max_input_bytes -= stats.input_bytes;
				}
				if (complete) {
					rows = total;
				}
			} catch (const std::bad_alloc &) {
				context.InterruptCheck();
			} catch (const std::exception &error) {
				context.InterruptCheck();
				if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
					throw;
				}
			}
			return rows;
		};
		captured.visible_rows =
		    captured.facts_source ? captured.facts->Rows(*captured.facts_source, observe) : observe();
		captured.captured = true;
	}
	if (!captured.visible_rows) {
		return nullptr;
	}
	auto result = make_uniq<NodeStatistics>(*captured.visible_rows);
	try {
		CaptureColumnStatistics(context, binding);
	} catch (const std::bad_alloc &) {
		context.InterruptCheck();
	} catch (const std::exception &error) {
		context.InterruptCheck();
		if (ErrorData(error).Type() != ExceptionType::OUT_OF_MEMORY) {
			throw;
		}
	}
	if (captured.columns) {
		// A complete analysis is bound to this source snapshot, unlike a cardinality estimate.
		if (captured.columns->row_count != *captured.visible_rows) {
			throw InvalidInputException("Analyzed row count differs from the frozen source cardinality");
		}
		result->has_max_cardinality = true;
		result->max_cardinality = captured.columns->row_count;
	}
	return result;
}

unique_ptr<BaseStatistics> GetColumnStatistics(ClientContext &context, const FunctionData *data, column_t column) {
	if (!data || column >= COLUMN_IDENTIFIER_ROW_ID) {
		return nullptr;
	}
	context.InterruptCheck();
	const auto &binding = data->Cast<RocksScanBind>();
	auto &captured = *binding.statistics;
	std::lock_guard<std::mutex> guard(captured.lock);
	CaptureColumnStatistics(context, binding);
	if (!captured.columns) {
		return nullptr;
	}
	const auto &analyzed = *captured.columns;
	for (idx_t i = 0; i < captured.column_ids.size(); ++i) {
		if (captured.column_ids[i] != column + 1) {
			continue;
		}
		const auto &source = analyzed.columns[i];
		auto result =
		    BaseStatistics::CreateUnknown(binding.entry->GetColumns().GetColumn(PhysicalIndex(column)).Type());
		result.Set(source.null_count ? StatsInfo::CAN_HAVE_NULL_VALUES : StatsInfo::CANNOT_HAVE_NULL_VALUES);
		result.Set(source.null_count < analyzed.row_count ? StatsInfo::CAN_HAVE_VALID_VALUES
		                                                  : StatsInfo::CANNOT_HAVE_VALID_VALUES);
		if (source.distinct_count) {
			result.SetDistinctCount(*source.distinct_count);
		}
		if (result.GetType().id() == LogicalTypeId::VARCHAR) {
			// Each string is bounded by the complete column byte total and string_t's length representation.
			StringStats::SetMaxStringLength(result, NumericCast<uint32_t>(MinValue<uint64_t>(
			                                            source.value_bytes, NumericLimits<uint32_t>::Maximum())));
		}
		if (source.bounds_complete && source.minimum && source.maximum) {
			if (result.GetType().id() == LogicalTypeId::VARCHAR) {
				StringStats::SetMin(result, string_t(StringValue::Get(*source.minimum)), StringStatsType::EXACT_STATS);
				StringStats::SetMax(result, string_t(StringValue::Get(*source.maximum)), StringStatsType::EXACT_STATS);
			} else {
				NumericStats::SetMin(result, *source.minimum);
				NumericStats::SetMax(result, *source.maximum);
			}
		}
		return result.ToUnique();
	}
	return nullptr;
}

void AccumulateMetrics(ScanReadMetrics &target, const ScanReadMetrics &source) noexcept {
	target.groups_considered += source.groups_considered;
	target.cursor_open_ns += source.cursor_open_ns;
	target.pages_considered += source.pages_considered;
	target.candidate_rows += source.candidate_rows;
	target.visible_rows += source.visible_rows;
	target.predicate_rows += source.predicate_rows;
	target.filter_project_ns += source.filter_project_ns;
	target.predicate_utf8_ns += source.predicate_utf8_ns;
	target.predicate_evaluations += source.predicate_evaluations;
	target.predicate_null_checks += source.predicate_null_checks;
	target.predicate_source_utf8_checks += source.predicate_source_utf8_checks;
	target.predicate_source_null_checks += source.predicate_source_null_checks;
	target.matched_rows += source.matched_rows;
	target.returned_rows += source.returned_rows;
	target.output_batches += source.output_batches;
	target.base_gets += source.base_gets;
	target.base_bytes += source.base_bytes;
	target.delta_gets += source.delta_gets;
	target.delta_bytes += source.delta_bytes;
	target.base_pages_decoded += source.base_pages_decoded;
	target.base_rows_decoded += source.base_rows_decoded;
	target.base_directory_validations += source.base_directory_validations;
	target.base_directory_entries_examined += source.base_directory_entries_examined;
	target.base_directory_validation_ns += source.base_directory_validation_ns;
	target.base_directory_proof_checks += source.base_directory_proof_checks;
	target.base_directory_proof_entries_compared += source.base_directory_proof_entries_compared;
	target.base_directory_proof_ns += source.base_directory_proof_ns;
	target.read_data_ns += source.read_data_ns;
	target.read_prepare_ns += source.read_prepare_ns;
	target.read_base_ns += source.read_base_ns;
	target.read_delta_ns += source.read_delta_ns;
	target.read_visibility_ns += source.read_visibility_ns;
	target.read_targets_ns += source.read_targets_ns;
	target.read_target_capacity_ns += source.read_target_capacity_ns;
	target.read_target_preflight_ns += source.read_target_preflight_ns;
	target.read_target_encode_build_ns += source.read_target_encode_build_ns;
	target.target_keys_encoded += source.target_keys_encoded;
	target.targets_constructed += source.targets_constructed;
	target.read_output_ns += source.read_output_ns;
	target.read_cleanup_ns += source.read_cleanup_ns;
	target.output_cells_copied += source.output_cells_copied;
	target.read_manifest_ns += source.read_manifest_ns;
	target.read_manifest_fetch_ns += source.read_manifest_fetch_ns;
	target.read_coverage_ns += source.read_coverage_ns;
	target.base_manifest_entries_copied += source.base_manifest_entries_copied;
	target.base_manifest_fetches += source.base_manifest_fetches;
	target.base_coverage_checks += source.base_coverage_checks;
	target.base_coverage_pages_examined += source.base_coverage_pages_examined;
	target.base_coverage_entries_examined += source.base_coverage_entries_examined;
	target.read_policy_ns += source.read_policy_ns;
	target.read_staging_init_ns += source.read_staging_init_ns;
	target.read_order_init_ns += source.read_order_init_ns;
	target.read_selection_order_ns += source.read_selection_order_ns;
	target.read_base_bind_ns += source.read_base_bind_ns;
	target.read_base_fetch_ns += source.read_base_fetch_ns;
	target.base_payload_read_ns += source.base_payload_read_ns;
	target.base_io_grant_ns += source.base_io_grant_ns;
	target.base_payload_file_read_ns += source.base_payload_file_read_ns;
	target.base_payload_auth_ns += source.base_payload_auth_ns;
	target.base_cached_pages += source.base_cached_pages;
	target.base_packed_hits += source.base_packed_hits;
	target.base_cached_bytes += source.base_cached_bytes;
	target.base_hashed_bytes += source.base_hashed_bytes;
	target.base_decode_ns += source.base_decode_ns;
	target.base_copy_ns += source.base_copy_ns;
	target.delta_get_ns += source.delta_get_ns;
	target.delta_record_decode_ns += source.delta_record_decode_ns;
	target.delta_index_build_ns += source.delta_index_build_ns;
	target.delta_positions_ns += source.delta_positions_ns;
	target.delta_value_decode_ns += source.delta_value_decode_ns;
	target.delta_scatter_ns += source.delta_scatter_ns;
	target.delta_position_ordinals_examined += source.delta_position_ordinals_examined;
	target.delta_position_selects += source.delta_position_selects;
	target.delta_selection_comparisons += source.delta_selection_comparisons;
	target.base_page_cells_copied += source.base_page_cells_copied;
	target.base_page_cells_reused += source.base_page_cells_reused;
	target.base_page_cells_decoded_direct += source.base_page_cells_decoded_direct;
	target.base_selection_page_probes += source.base_selection_page_probes;
	target.base_selection_plan_ns += source.base_selection_plan_ns;
	target.base_scatter_ns += source.base_scatter_ns;
	target.base_chunks_reused += source.base_chunks_reused;
	target.base_cells_reused += source.base_cells_reused;
	target.base_cells_scattered += source.base_cells_scattered;
	target.delta_pages_decoded += source.delta_pages_decoded;
	target.delta_rows_decoded += source.delta_rows_decoded;
	target.group_synopsis_checks += source.group_synopsis_checks;
	target.page_synopsis_checks += source.page_synopsis_checks;
	target.synopsis_gets += source.synopsis_gets;
	target.synopsis_bytes += source.synopsis_bytes;
	target.synopsis_decodes += source.synopsis_decodes;
	target.synopsis_pinned_gets += source.synopsis_pinned_gets;
	target.synopsis_iterator_attempts += source.synopsis_iterator_attempts;
	target.synopsis_private_hits += source.synopsis_private_hits;
	target.synopsis_fetch_ns += source.synopsis_fetch_ns;
	target.synopsis_decode_ns += source.synopsis_decode_ns;
	target.groups_skipped += source.groups_skipped;
	target.pages_skipped += source.pages_skipped;
	target.rows_pruned += source.rows_pruned;
	target.candidate_rows_after_pruning += source.candidate_rows_after_pruning;
	if (source.stages) {
		if (!target.stages) {
			target.stages.emplace();
		}
		target.stages->early.base_gets += source.stages->early.base_gets;
		target.stages->early.base_bytes += source.stages->early.base_bytes;
		target.stages->early.delta_gets += source.stages->early.delta_gets;
		target.stages->early.delta_bytes += source.stages->early.delta_bytes;
		target.stages->early.base_pages_decoded += source.stages->early.base_pages_decoded;
		target.stages->early.base_rows_decoded += source.stages->early.base_rows_decoded;
		target.stages->early.delta_pages_decoded += source.stages->early.delta_pages_decoded;
		target.stages->early.delta_rows_decoded += source.stages->early.delta_rows_decoded;
		target.stages->late.base_gets += source.stages->late.base_gets;
		target.stages->late.base_bytes += source.stages->late.base_bytes;
		target.stages->late.delta_gets += source.stages->late.delta_gets;
		target.stages->late.delta_bytes += source.stages->late.delta_bytes;
		target.stages->late.base_pages_decoded += source.stages->late.base_pages_decoded;
		target.stages->late.base_rows_decoded += source.stages->late.base_rows_decoded;
		target.stages->late.delta_pages_decoded += source.stages->late.delta_pages_decoded;
		target.stages->late.delta_rows_decoded += source.stages->late.delta_rows_decoded;
		target.stages->candidate_batches += source.stages->candidate_batches;
		target.stages->candidate_rows += source.stages->candidate_rows;
		target.stages->selected_batches += source.stages->selected_batches;
		target.stages->empty_selections += source.stages->empty_selections;
	}
}

OperatorMetrics::CounterSnapshot CursorCounters(const ScanReadMetrics &metrics) {
	OperatorMetrics::CounterSnapshot counters;
	counters["rocks_scan.total.base_gets"] = metrics.base_gets;
	counters["rocks_scan.total.base_bytes"] = metrics.base_bytes;
	counters["rocks_scan.total.delta_gets"] = metrics.delta_gets;
	counters["rocks_scan.total.delta_bytes"] = metrics.delta_bytes;
	counters["rocks_scan.total.base_pages_decoded"] = metrics.base_pages_decoded;
	counters["rocks_scan.total.base_rows_decoded"] = metrics.base_rows_decoded;
	counters["rocks_scan.total.base_directory_validations"] = metrics.base_directory_validations;
	counters["rocks_scan.total.base_directory_entries_examined"] = metrics.base_directory_entries_examined;
	counters["rocks_scan.total.base_directory_validation_ns"] = metrics.base_directory_validation_ns;
	counters["rocks_scan.total.base_directory_proof_checks"] = metrics.base_directory_proof_checks;
	counters["rocks_scan.total.base_directory_proof_entries_compared"] = metrics.base_directory_proof_entries_compared;
	counters["rocks_scan.total.base_directory_proof_ns"] = metrics.base_directory_proof_ns;
	counters["rocks_scan.total.read_data_ns"] = metrics.read_data_ns;
	counters["rocks_scan.total.read_prepare_ns"] = metrics.read_prepare_ns;
	counters["rocks_scan.total.read_base_ns"] = metrics.read_base_ns;
	counters["rocks_scan.total.read_delta_ns"] = metrics.read_delta_ns;
	counters["rocks_scan.total.read_visibility_ns"] = metrics.read_visibility_ns;
	counters["rocks_scan.total.read_targets_ns"] = metrics.read_targets_ns;
	counters["rocks_scan.total.read_target_capacity_ns"] = metrics.read_target_capacity_ns;
	counters["rocks_scan.total.read_target_preflight_ns"] = metrics.read_target_preflight_ns;
	counters["rocks_scan.total.read_target_encode_build_ns"] = metrics.read_target_encode_build_ns;
	counters["rocks_scan.total.target_keys_encoded"] = metrics.target_keys_encoded;
	counters["rocks_scan.total.targets_constructed"] = metrics.targets_constructed;
	counters["rocks_scan.total.read_output_ns"] = metrics.read_output_ns;
	counters["rocks_scan.total.read_cleanup_ns"] = metrics.read_cleanup_ns;
	counters["rocks_scan.total.output_cells_copied"] = metrics.output_cells_copied;
	counters["rocks_scan.total.read_manifest_ns"] = metrics.read_manifest_ns;
	counters["rocks_scan.total.read_manifest_fetch_ns"] = metrics.read_manifest_fetch_ns;
	counters["rocks_scan.total.read_coverage_ns"] = metrics.read_coverage_ns;
	counters["rocks_scan.total.base_manifest_entries_copied"] = metrics.base_manifest_entries_copied;
	counters["rocks_scan.total.base_manifest_fetches"] = metrics.base_manifest_fetches;
	counters["rocks_scan.total.base_coverage_checks"] = metrics.base_coverage_checks;
	counters["rocks_scan.total.base_coverage_pages_examined"] = metrics.base_coverage_pages_examined;
	counters["rocks_scan.total.base_coverage_entries_examined"] = metrics.base_coverage_entries_examined;
	counters["rocks_scan.total.read_policy_ns"] = metrics.read_policy_ns;
	counters["rocks_scan.total.read_staging_init_ns"] = metrics.read_staging_init_ns;
	counters["rocks_scan.total.read_order_init_ns"] = metrics.read_order_init_ns;
	counters["rocks_scan.total.read_selection_order_ns"] = metrics.read_selection_order_ns;
	counters["rocks_scan.total.read_base_bind_ns"] = metrics.read_base_bind_ns;
	counters["rocks_scan.total.read_base_fetch_ns"] = metrics.read_base_fetch_ns;
	counters["rocks_scan.total.base_payload_read_ns"] = metrics.base_payload_read_ns;
	counters["rocks_scan.total.base_io_grant_ns"] = metrics.base_io_grant_ns;
	counters["rocks_scan.total.base_payload_file_read_ns"] = metrics.base_payload_file_read_ns;
	counters["rocks_scan.total.base_payload_auth_ns"] = metrics.base_payload_auth_ns;
	counters["rocks_scan.total.base_cached_pages"] = metrics.base_cached_pages;
	counters["rocks_scan.total.base_packed_hits"] = metrics.base_packed_hits;
	counters["rocks_scan.total.base_cached_bytes"] = metrics.base_cached_bytes;
	counters["rocks_scan.total.base_hashed_bytes"] = metrics.base_hashed_bytes;
	counters["rocks_scan.total.base_decode_ns"] = metrics.base_decode_ns;
	counters["rocks_scan.total.base_copy_ns"] = metrics.base_copy_ns;
	counters["rocks_scan.total.delta_get_ns"] = metrics.delta_get_ns;
	counters["rocks_scan.total.delta_record_decode_ns"] = metrics.delta_record_decode_ns;
	counters["rocks_scan.total.delta_index_build_ns"] = metrics.delta_index_build_ns;
	counters["rocks_scan.total.delta_positions_ns"] = metrics.delta_positions_ns;
	counters["rocks_scan.total.delta_value_decode_ns"] = metrics.delta_value_decode_ns;
	counters["rocks_scan.total.delta_scatter_ns"] = metrics.delta_scatter_ns;
	counters["rocks_scan.total.delta_position_ordinals_examined"] = metrics.delta_position_ordinals_examined;
	counters["rocks_scan.total.delta_position_selects"] = metrics.delta_position_selects;
	counters["rocks_scan.total.delta_selection_comparisons"] = metrics.delta_selection_comparisons;
	counters["rocks_scan.total.base_page_cells_copied"] = metrics.base_page_cells_copied;
	counters["rocks_scan.total.base_page_cells_reused"] = metrics.base_page_cells_reused;
	counters["rocks_scan.total.base_page_cells_decoded_direct"] = metrics.base_page_cells_decoded_direct;
	counters["rocks_scan.total.base_selection_page_probes"] = metrics.base_selection_page_probes;
	counters["rocks_scan.total.base_selection_plan_ns"] = metrics.base_selection_plan_ns;
	counters["rocks_scan.total.base_scatter_ns"] = metrics.base_scatter_ns;
	counters["rocks_scan.total.base_chunks_reused"] = metrics.base_chunks_reused;
	counters["rocks_scan.total.base_cells_reused"] = metrics.base_cells_reused;
	counters["rocks_scan.total.base_cells_scattered"] = metrics.base_cells_scattered;
	counters["rocks_scan.total.delta_pages_decoded"] = metrics.delta_pages_decoded;
	counters["rocks_scan.total.delta_rows_decoded"] = metrics.delta_rows_decoded;
	counters["rocks_scan.total.groups_considered"] = metrics.groups_considered;
	counters["rocks_scan.total.cursor_open_ns"] = metrics.cursor_open_ns;
	counters["rocks_scan.total.pages_considered"] = metrics.pages_considered;
	counters["rocks_scan.total.candidate_rows"] = metrics.candidate_rows;
	counters["rocks_scan.total.visible_rows"] = metrics.visible_rows;
	counters["rocks_scan.total.predicate_rows"] = metrics.predicate_rows;
	counters["rocks_scan.total.filter_project_ns"] = metrics.filter_project_ns;
	counters["rocks_scan.total.predicate_utf8_ns"] = metrics.predicate_utf8_ns;
	counters["rocks_scan.total.predicate_evaluations"] = metrics.predicate_evaluations;
	counters["rocks_scan.total.predicate_null_checks"] = metrics.predicate_null_checks;
	counters["rocks_scan.total.predicate_source_utf8_checks"] = metrics.predicate_source_utf8_checks;
	counters["rocks_scan.total.predicate_source_null_checks"] = metrics.predicate_source_null_checks;
	counters["rocks_scan.total.matched_rows"] = metrics.matched_rows;
	counters["rocks_scan.total.returned_rows"] = metrics.returned_rows;
	counters["rocks_scan.total.output_batches"] = metrics.output_batches;
	counters["rocks_scan.total.group_synopsis_checks"] = metrics.group_synopsis_checks;
	counters["rocks_scan.total.page_synopsis_checks"] = metrics.page_synopsis_checks;
	counters["rocks_scan.total.synopsis_gets"] = metrics.synopsis_gets;
	counters["rocks_scan.total.synopsis_bytes"] = metrics.synopsis_bytes;
	counters["rocks_scan.total.synopsis_decodes"] = metrics.synopsis_decodes;
	counters["rocks_scan.total.synopsis_pinned_gets"] = metrics.synopsis_pinned_gets;
	counters["rocks_scan.total.synopsis_iterator_attempts"] = metrics.synopsis_iterator_attempts;
	counters["rocks_scan.total.synopsis_private_hits"] = metrics.synopsis_private_hits;
	counters["rocks_scan.total.synopsis_fetch_ns"] = metrics.synopsis_fetch_ns;
	counters["rocks_scan.total.synopsis_decode_ns"] = metrics.synopsis_decode_ns;
	counters["rocks_scan.total.groups_skipped"] = metrics.groups_skipped;
	counters["rocks_scan.total.pages_skipped"] = metrics.pages_skipped;
	counters["rocks_scan.total.rows_pruned"] = metrics.rows_pruned;
	counters["rocks_scan.total.candidate_rows_after_pruning"] = metrics.candidate_rows_after_pruning;
	if (metrics.stages) {
		counters["rocks_scan.early.base_gets"] = metrics.stages->early.base_gets;
		counters["rocks_scan.early.base_bytes"] = metrics.stages->early.base_bytes;
		counters["rocks_scan.early.delta_gets"] = metrics.stages->early.delta_gets;
		counters["rocks_scan.early.delta_bytes"] = metrics.stages->early.delta_bytes;
		counters["rocks_scan.early.base_pages_decoded"] = metrics.stages->early.base_pages_decoded;
		counters["rocks_scan.early.base_rows_decoded"] = metrics.stages->early.base_rows_decoded;
		counters["rocks_scan.early.delta_pages_decoded"] = metrics.stages->early.delta_pages_decoded;
		counters["rocks_scan.early.delta_rows_decoded"] = metrics.stages->early.delta_rows_decoded;
		counters["rocks_scan.late.base_gets"] = metrics.stages->late.base_gets;
		counters["rocks_scan.late.base_bytes"] = metrics.stages->late.base_bytes;
		counters["rocks_scan.late.delta_gets"] = metrics.stages->late.delta_gets;
		counters["rocks_scan.late.delta_bytes"] = metrics.stages->late.delta_bytes;
		counters["rocks_scan.late.base_pages_decoded"] = metrics.stages->late.base_pages_decoded;
		counters["rocks_scan.late.base_rows_decoded"] = metrics.stages->late.base_rows_decoded;
		counters["rocks_scan.late.delta_pages_decoded"] = metrics.stages->late.delta_pages_decoded;
		counters["rocks_scan.late.delta_rows_decoded"] = metrics.stages->late.delta_rows_decoded;
		counters["rocks_scan.stage.candidate_batches"] = metrics.stages->candidate_batches;
		counters["rocks_scan.stage.candidate_rows"] = metrics.stages->candidate_rows;
		counters["rocks_scan.stage.selected_batches"] = metrics.stages->selected_batches;
		counters["rocks_scan.stage.empty_selections"] = metrics.stages->empty_selections;
	}
	return counters;
}

struct RocksScanState final : public LocalTableFunctionState {
	struct ProjectionColumn {
		column_t column_id;
		idx_t storage_index;
	};
	explicit RocksScanState(shared_ptr<StorageSnapshot> storage) : storage(std::move(storage)) {
	}
	optional_ptr<const GlobalTableFunctionState> owner;
	optional_ptr<TableFilterSet> pending_filters;
	shared_ptr<StorageSnapshot> storage;
	vector<TabletId> tablets;
	unique_ptr<ColumnScanCursor> cursor;
	vector<uint32_t> columns;
	vector<ProjectionColumn> projection;
	vector<ColumnPredicate> predicates;
	vector<idx_t> output_projection;
	vector<LogicalType> scan_types;
	vector<bool> initialize_columns;
	unique_ptr<StorageReservation> lookup_filter_metadata;
	unique_ptr<TableFilterSet> lookup_runtime_filters;
	vector<pair<idx_t, unique_ptr<TableFilterState>>> filters;
	unique_ptr<StorageReservation> staged_metadata;
	unique_ptr<Expression> native_predicate;
	unique_ptr<ExpressionExecutor> evaluator;
	vector<uint32_t> early_columns, final_columns;
	vector<idx_t> final_projection;
	ScanReadMode read_mode = ScanReadMode::Full;
	optional_ptr<const FunctionData> binding_identity;
	bool include_targets = false, defer_target_encoding = false;
	idx_t tablet = 0, lookup_key = 0;
	idx_t batch_index = 0;
	idx_t batch_rows = 0;
	bool profiled = false, failed = false;
	bool parallel = false;
	std::optional<ScanReadMetrics> completed_metrics;
	idx_t metrics_source = 0;
	uint64_t native_filter_input_rows = 0, native_selected_rows = 0, native_output_rows = 0;
	uint64_t native_filter_ns = 0, full_prepare_ns = 0, full_publish_ns = 0;
	uint64_t native_scan_rows_copied = 0, native_compact_output_reserved_bytes = 0;
	uint64_t row_targets_encoded = 0;
	uint64_t row_target_encode_ns = 0;
	uint64_t primary_lookup_requests = 0, primary_lookup_batches = 0, primary_lookup_capacity_splits = 0;
	StorageReadMetrics lookup_metrics;
	vector<uint32_t> lookup_projection;
	void CloseCursor() noexcept {
		if (cursor && cursor->metrics()) {
			if (!completed_metrics) {
				completed_metrics.emplace();
			}
			AccumulateMetrics(*completed_metrics, *cursor->metrics());
		}
		cursor.reset();
	}
};

struct RocksScanGlobalState final : public GlobalTableFunctionState {
	explicit RocksScanGlobalState(unique_ptr<RocksScanState> pending)
	    : binding_identity(pending->binding_identity), pending(std::move(pending)) {
	}
	std::mutex gate;
	optional_ptr<const FunctionData> binding_identity;
	unique_ptr<RocksScanState> pending;
	struct Task {
		TabletId tablet;
		uint32_t group;
		uint32_t first_page = 0;
		uint32_t past_last_page = UINT32_MAX;
	};
	unique_ptr<StorageReservation> task_memory;
	vector<Task> tasks;
	std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> workspace;
	std::atomic<idx_t> next {0};
	std::atomic<bool> cancelled {false};
	std::exception_ptr failure;
	idx_t workers = 1;
	idx_t claimed = 0;
	bool parallel = false;
	idx_t MaxThreads() const override {
		return workers;
	}
};

RocksScanState &ScanLocal(optional_ptr<LocalTableFunctionState> local, optional_ptr<GlobalTableFunctionState> global) {
	if (!local || !global) {
		throw InvalidInputException("Rocks scan requires its initialized local and global states");
	}
	auto &state = local->Cast<RocksScanState>();
	if (state.owner.get() != global.get()) {
		throw InvalidInputException("Rocks scan local belongs to another global execution");
	}
	return state;
}

template <class RESOLVE, class APPEND>
bool AppendStoragePredicates(const Expression &expression, const RESOLVE &resolve, const APPEND &append,
                             optional_ptr<bool> pruning_only = nullptr) {
	const auto kind = expression.GetExpressionType();
	if (pruning_only && expression.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION &&
	    kind == ExpressionType::COMPARE_BETWEEN) {
		const auto &between = expression.Cast<BoundFunctionExpression>();
		if (!BoundBetweenExpression::HasValidBindData(between)) {
			return false;
		}
		const auto &input = BoundBetweenExpression::Input(between);
		const auto &lower = BoundBetweenExpression::LowerBound(between);
		const auto &upper = BoundBetweenExpression::UpperBound(between);
		if (!resolve(input) || lower.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    upper.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
		    !input.GetReturnType().EqualsIncludingCollation(lower.GetReturnType()) ||
		    !input.GetReturnType().EqualsIncludingCollation(upper.GetReturnType())) {
			return false;
		}
		*pruning_only = true;
		auto lo = BoundComparisonExpression::Create(BoundBetweenExpression::LowerComparisonType(between), input.Copy(),
		                                            lower.Copy());
		auto hi = BoundComparisonExpression::Create(BoundBetweenExpression::UpperComparisonType(between), input.Copy(),
		                                            upper.Copy());
		return AppendStoragePredicates(*lo, resolve, append) && AppendStoragePredicates(*hi, resolve, append);
	}
	if (expression.GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION &&
	    kind == ExpressionType::CONJUNCTION_AND) {
		const auto &children = expression.Cast<BoundConjunctionExpression>().GetChildren();
		if (children.empty()) {
			return false;
		}
		for (const auto &child : children) {
			if (!AppendStoragePredicates(*child, resolve, append, pruning_only)) {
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
	const auto column = resolve(*subject);
	if (!column) {
		return false;
	}
	const auto &type = subject->GetReturnType();
	if (type != LogicalType::BIGINT && type != LogicalType::DOUBLE && type != LogicalType::BOOLEAN &&
	    type.id() != LogicalTypeId::VARCHAR) {
		return false;
	}
	if (constant && (type.id() == LogicalTypeId::VARCHAR && !StringType::GetCollation(type).empty())) {
		return false;
	}
	if (constant && !constant->type().EqualsIncludingCollation(type)) {
		return false;
	}
	append(column, operation, constant);
	return true;
}

shared_ptr<const CompiledStoragePredicates>
CompileResidualStoragePredicates(ClientContext &context, const LogicalGet &get, const Expression &predicate) {
	auto captured = make_shared_ptr<CompiledStoragePredicates>(BufferManager::GetBufferManager(*context.db));
	auto resolve = [&](const Expression &subject) -> uint32_t {
		if (subject.GetExpressionClass() != ExpressionClass::BOUND_REF) {
			return 0;
		}
		const auto index = subject.Cast<BoundReferenceExpression>().Index();
		if (index >= get.GetColumnIds().size()) {
			return 0;
		}
		const auto id = get.GetColumnIds()[index].GetPrimaryIndex();
		if (id >= get.returned_types.size() ||
		    !subject.GetReturnType().EqualsIncludingCollation(get.returned_types[id])) {
			return 0;
		}
		return uint32_t(id + 1);
	};
	auto append = [&](uint32_t column, PredicateOperator operation, optional_ptr<const Value> value) {
		captured->Append(column, operation, value);
	};
	bool complete = AppendStoragePredicates(predicate, resolve, append);
	for (const auto &filter : get.table_filters.ColumnFilters()) {
		const auto index = filter.GetIndex().GetIndex();
		BoundReferenceExpression column(get.GetColumnType(get.GetColumnIds()[index]), index);
		auto expression = filter.Filter().ToExpression(column);
		complete = AppendStoragePredicates(*expression, resolve, append) && complete;
	}
	return complete ? captured
	                : make_shared_ptr<CompiledStoragePredicates>(BufferManager::GetBufferManager(*context.db));
}

void CaptureStoragePredicates(ClientContext &context, LogicalGet &get, optional_ptr<const FunctionData> data,
                              vector<unique_ptr<Expression>> &filters) {
	const auto &binding = data->Cast<RocksScanBind>();
	if (!binding.storage_filtering || (filters.empty() && !get.table_filters.HasFilters())) {
		return;
	}
	auto captured = make_shared_ptr<CompiledStoragePredicates>(BufferManager::GetBufferManager(*context.db));
	auto resolve_index = [&](idx_t index, const LogicalType &type) -> uint32_t {
		if (index >= get.GetColumnIds().size()) {
			return 0;
		}
		const auto &column = get.GetColumnIds()[index];
		const auto id = column.GetPrimaryIndex();
		if (column.HasChildren() || id >= get.returned_types.size() ||
		    !type.EqualsIncludingCollation(get.returned_types[id])) {
			return 0;
		}
		return uint32_t(id + 1);
	};
	auto append = [&](uint32_t column, PredicateOperator operation, optional_ptr<const Value> value) {
		ValidateColumnPredicate({column, get.returned_types[column - 1], true},
		                        {column, operation, value ? std::optional<Value>(*value) : std::nullopt});
		captured->Append(column, operation, value);
	};
	bool complete = !get.table_filters.HasMultiColumnFilters();
	for (const auto &filter : get.table_filters.ColumnFilters()) {
		if (!complete) {
			break;
		}
		const auto index = filter.GetIndex().GetIndex();
		if (index >= get.GetColumnIds().size()) {
			throw InternalException("Compiled Rocks filter column is out of range");
		}
		const auto &type = get.GetColumnType(get.GetColumnIds()[index]);
		BoundReferenceExpression reference(type, index);
		auto expression = filter.Filter().ToExpression(reference);
		complete =
		    AppendStoragePredicates(
		        *expression,
		        [&](const Expression &subject) -> uint32_t {
			        if (subject.GetExpressionClass() != ExpressionClass::BOUND_REF) {
				        return 0;
			        }
			        return resolve_index(subject.Cast<BoundReferenceExpression>().Index(), subject.GetReturnType());
		        },
		        append, &captured->pruning_only) &&
		    complete;
	}
	for (const auto &expression : filters) {
		if (!complete) {
			break;
		}
		context.InterruptCheck();
		complete = AppendStoragePredicates(
		               *expression,
		               [&](const Expression &subject) -> uint32_t {
			               if (subject.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				               return 0;
			               }
			               const auto &column = subject.Cast<BoundColumnRefExpression>();
			               if (column.Depth() != 0 || column.Binding().table_index != get.table_index) {
				               return 0;
			               }
			               return resolve_index(column.Binding().column_index.GetIndex(), subject.GetReturnType());
		               },
		               append, &captured->pruning_only) &&
		           complete;
	}
	if (!complete) {
		captured = make_shared_ptr<CompiledStoragePredicates>(BufferManager::GetBufferManager(*context.db));
	}
	if (binding.storage_predicates && binding.storage_predicates->Equals(*captured)) {
		return;
	}
	// Rewrites of the same scan can independently capture the same predicates. Memo compares COW identities.
	auto statistics = binding.statistics;
	shared_ptr<RocksScanBind> result;
	{
		std::lock_guard<std::mutex> guard(statistics->lock);
		auto &slot = captured->values.empty() ? statistics->empty_capture : statistics->nonempty_capture;
		result = slot.lock();
		if (!result || result->entry != binding.entry || result->view != binding.view ||
		    result->storage_filtering != binding.storage_filtering || result->read_mode != binding.read_mode ||
		    result->planned_batch_rows != binding.planned_batch_rows ||
		    result->native_predicate != binding.native_predicate || result->native_filters != binding.native_filters ||
		    result->lookup != binding.lookup || !result->storage_predicates->Equals(*captured)) {
			result = make_shared_ptr<RocksScanBind>(binding.entry, binding.view, binding.storage_filtering, statistics,
			                                        std::move(captured), binding.read_mode, binding.planned_batch_rows,
			                                        binding.native_predicate, binding.native_filters, binding.lookup);
			slot = result;
		}
	}
	get.bind_data = cow_ptr<FunctionData>::from_shared(std::move(result));
}

unique_ptr<RocksScanState> PrepareScan(ClientContext &context, TableFunctionInitInput &input) {
	const auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto &catalog = bind.entry->Owner();
	auto storage = bind.view;
	auto state = make_uniq<RocksScanState>(storage);
	state->read_mode = bind.read_mode;
	state->binding_identity = input.bind_data;
	state->profiled = QueryProfiler::Get(context).IsEnabled();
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
	auto native_filters = bind.native_filters ? bind.native_filters->filters.get() : input.filters.get();
	if (bind.lookup && bind.native_filters && input.op) {
		const auto &scan = input.op->Cast<PhysicalTableScan>();
		if (scan.dynamic_filters && scan.dynamic_filters->HasFilters()) {
			idx_t bytes = bind.native_filters->reservation.bytes;
			bool bounded = true;
			if (input.filters) {
				input.filters->VisitFilters([&](const TableFilter &filter, array_ptr<const ProjectionIndex>) {
					bounded = bounded && filter.filter_type == TableFilterType::EXPRESSION_FILTER &&
					          MeasureScanExpression(*filter.Cast<ExpressionFilter>().expr, bytes);
				});
			}
			RequireStorageCapacity(bounded && bytes <= ReadRequestOptions().max_workspace_bytes / 3,
			                       "Lookup runtime filter metadata exceeds workspace");
			state->lookup_filter_metadata =
			    make_uniq<StorageReservation>(BufferManager::GetBufferManager(*context.db), bytes * 3);
			// Preserve captured static values while the native producer supplies this execution's optional filters.
			state->lookup_runtime_filters =
			    scan.dynamic_filters->GetFinalTableFilters(scan, bind.native_filters->filters.get());
			if (state->lookup_runtime_filters) {
				native_filters = state->lookup_runtime_filters.get();
			}
		}
	}
	state->pending_filters = native_filters;
	if (native_filters) {
		vector<ColumnPredicate> predicates;
		bool complete =
		    bind.storage_filtering && (!bind.storage_predicates || !bind.storage_predicates->values.empty());
		for (const auto &filter : native_filters->ColumnFilters()) {
			const auto index = filter.GetIndex().GetIndex();
			if (index >= state->projection.size()) {
				throw InternalException("Rocks scan filter column is out of range");
			}
			state->filters.emplace_back(index, nullptr);
			if (!complete) {
				continue;
			}
			BoundReferenceExpression column(state->scan_types[index], index);
			auto expression = filter.Filter().ToExpression(column);
			if (!AppendStoragePredicates(
			        *expression,
			        [&](const Expression &subject) -> uint32_t {
				        if (subject.GetExpressionClass() != ExpressionClass::BOUND_REF) {
					        return 0;
				        }
				        const auto index = subject.Cast<BoundReferenceExpression>().Index();
				        if (index >= state->scan_types.size() ||
				            !subject.GetReturnType().EqualsIncludingCollation(state->scan_types[index]) ||
				            state->projection[index].storage_index == DConstants::INVALID_INDEX) {
					        return 0;
				        }
				        return state->columns[state->projection[index].storage_index];
			        },
			        [&](uint32_t column, PredicateOperator operation, optional_ptr<const Value> value) {
				        predicates.push_back({column, operation, value ? std::optional<Value>(*value) : std::nullopt});
			        })) {
				complete = false;
			}
		}
		if (complete) {
			state->predicates = std::move(predicates);
		} else if (bind.storage_predicates) {
			state->predicates = bind.storage_predicates->values;
		}
		// Multi-column filters are optional pruning hints; their residual expression remains in the plan.
	}
	if (bind.native_predicate) {
		state->predicates = bind.storage_filtering && bind.storage_predicates ? bind.storage_predicates->values
		                                                                      : vector<ColumnPredicate> {};
	}
	if (bind.storage_predicates && !bind.storage_predicates->values.empty() && state->filters.empty() &&
	    !bind.native_predicate) {
		// Statistics propagation can remove every table filter after storage predicate capture.
		// Only an ordinary physical scan with the same binding can establish that the filters are gone.
		bool unfiltered = false;
		if (bind.read_mode == ScanReadMode::Full && !bind.lookup && !bind.native_filters && !native_filters &&
		    input.op && input.op->type == PhysicalOperatorType::TABLE_SCAN) {
			const auto &scan = input.op->Cast<PhysicalTableScan>();
			unfiltered = scan.bind_data.get() == input.bind_data.get() && !scan.table_filters;
		}
		if (!unfiltered) {
			throw InvalidInputException("Compiled storage predicates require their complete native evaluator");
		}
	}
	if (bind.read_mode == ScanReadMode::EarlySelectionLate) {
		if (state->filters.empty() && !bind.native_predicate) {
			throw InvalidInputException("Staged Rocks scan requires a complete native predicate");
		}
		if (state->include_targets) {
			throw NotImplementedException("Staged Rocks scan requires original physical columns");
		}
		const auto slots = state->projection.size() + state->output_projection.size();
		if (slots > ReadRequestOptions().max_workspace_bytes / 32) {
			throw OutOfMemoryException("Staged Rocks scan projection exceeds binding workspace capacity");
		}
		state->staged_metadata = make_uniq<StorageReservation>(
		    BufferManager::GetBufferManager(*context.db),
		    slots * 32 + 256 + (bind.native_predicate ? bind.native_predicate->bytes : 0));
		state->early_columns.reserve(state->projection.size());
		state->final_columns.reserve(state->output_projection.size());
		state->final_projection.reserve(state->output_projection.size());
		for (auto &filter : state->filters) {
			const auto &column = state->projection[filter.first];
			if (column.storage_index == DConstants::INVALID_INDEX) {
				throw InvalidInputException("Staged Rocks predicate requires a physical column");
			}
			const auto id = state->columns[column.storage_index];
			const auto found = std::find(state->early_columns.begin(), state->early_columns.end(), id);
			filter.first = idx_t(found - state->early_columns.begin());
			if (found == state->early_columns.end()) {
				state->early_columns.push_back(id);
			}
		}
		if (bind.native_predicate) {
			if (bind.native_predicate->columns != input.column_indexes) {
				throw InvalidInputException("Staged Rocks predicate input differs from its captured columns");
			}
			state->native_predicate = bind.native_predicate->expression->Copy();
			ExpressionIterator::VisitExpressionClassMutable(
			    state->native_predicate, ExpressionClass::BOUND_REF, [&](unique_ptr<Expression> &node) {
				    const auto &reference = node->Cast<BoundReferenceExpression>();
				    const auto input_index = reference.Index();
				    if (input_index >= state->projection.size() ||
				        state->projection[input_index].storage_index == DConstants::INVALID_INDEX) {
					    throw InvalidInputException("Staged Rocks predicate requires a captured physical input");
				    }
				    const auto id = state->columns[state->projection[input_index].storage_index];
				    auto found = std::find(state->early_columns.begin(), state->early_columns.end(), id);
				    const auto index = idx_t(found - state->early_columns.begin());
				    if (found == state->early_columns.end()) {
					    state->early_columns.push_back(id);
				    }
				    node = make_uniq<BoundReferenceExpression>(reference.GetReturnType(), index);
			    });
		}
		for (auto index : state->output_projection) {
			const auto &column = state->projection[index];
			if (column.column_id == COLUMN_IDENTIFIER_EMPTY) {
				state->final_projection.push_back(DConstants::INVALID_INDEX);
				continue;
			}
			const auto id = state->columns[column.storage_index];
			const auto found = std::find(state->final_columns.begin(), state->final_columns.end(), id);
			state->final_projection.push_back(idx_t(found - state->final_columns.begin()));
			if (found == state->final_columns.end()) {
				state->final_columns.push_back(id);
			}
		}
	}
	if (bind.lookup) {
		if (state->include_targets) {
			throw InvalidInputException("PK source requires physical columns");
		}
		state->staged_metadata = make_uniq<StorageReservation>(BufferManager::GetBufferManager(*context.db),
		                                                       1024 + state->columns.size() * 32);
		const auto primary = storage->Table(bind.entry->oid).definition.primary_key_column;
		for (auto id : state->columns) {
			if (id != primary) {
				state->lookup_projection.push_back(id);
			}
		}
		if (state->profiled) {
			state->completed_metrics.emplace();
		}
	}
	state->defer_target_encoding = state->include_targets && !state->filters.empty() && !state->native_predicate;
	for (const auto &filter : state->filters) {
		if (state->projection[filter.first].column_id == COLUMN_IDENTIFIER_ROW_ID) {
			state->defer_target_encoding = false;
		}
	}
	const auto &options = catalog.Domain()->Options();
	state->batch_rows = MinValue<idx_t>(STANDARD_VECTOR_SIZE,
	                                    StorageReadRowCapacity(options, storage->Table(bind.entry->oid).definition,
	                                                           state->columns, state->include_targets));
	if (bind.planned_batch_rows && bind.planned_batch_rows != state->batch_rows) {
		throw InvalidInputException("Staged Rocks batch capacity differs from its frozen plan");
	}
	if (!state->batch_rows) {
		throw OutOfMemoryException("Rocks scan has no row capacity");
	}
	return state;
}

static constexpr idx_t MIN_SPLIT_ROWS = 65536;

static void SplitDominantGroup(ClientContext &context, RocksScanGlobalState &global, TableId table) {
	if (global.tasks.empty() || global.tasks.size() > 2) {
		return;
	}
	idx_t largest = 0, total = 0, pages = 0, index = 0;
	for (idx_t i = 0; i < global.tasks.size(); ++i) {
		context.InterruptCheck();
		const auto &task = global.tasks[i];
		StatsOptions limits;
		limits.after_group_id = task.group - 1;
		limits.through_group_id = task.group;
		limits.max_groups = 1;
		const auto stats = global.pending->storage->GetStats(table, task.tablet, limits);
		if (stats.has_more || stats.group_count != 1) {
			return;
		}
		total += stats.row_count;
		if (stats.row_count > largest) {
			index = i;
			largest = stats.row_count;
			pages = stats.page_count;
		}
	}
	if (pages < 2 || largest < MIN_SPLIT_ROWS || largest < 2 * (total - largest)) {
		return;
	}
	// Let idle workers claim another range when pruning leaves uneven amounts of work.
	idx_t parts = 2;
	const auto &predicates = global.pending->predicates;
	if (largest >= 4 * MIN_SPLIT_ROWS && pages >= 4 && !predicates.empty()) {
		const auto primary = global.pending->storage->Table(table).definition.primary_key_column;
		const bool range_filter = std::any_of(predicates.begin(), predicates.end(), [&](const ColumnPredicate &p) {
			return p.column_id != primary &&
			       (p.operation == PredicateOperator::GREATER || p.operation == PredicateOperator::GREATER_OR_EQUAL ||
			        p.operation == PredicateOperator::LESS || p.operation == PredicateOperator::LESS_OR_EQUAL);
		});
		const auto capacity = global.tasks.size() + 3;
		if (range_filter &&
		    (capacity <= global.tasks.capacity() ||
		     global.task_memory->TryGrow((global.tasks.capacity() + capacity) * sizeof(RocksScanGlobalState::Task)))) {
			global.tasks.reserve(capacity);
			parts = 4;
		}
	}
	std::swap(global.tasks.front(), global.tasks[index]);
	auto task = global.tasks.front();
	for (idx_t i = 1; i < parts; ++i) {
		task.first_page = global.tasks[i - 1].past_last_page = uint32_t(pages * i / parts);
		global.tasks.insert(global.tasks.begin() + i, task);
	}
}

unique_ptr<GlobalTableFunctionState> InitializeScan(ClientContext &context, TableFunctionInitInput &input) {
	auto global = make_uniq<RocksScanGlobalState>(PrepareScan(context, input));
	auto &state = *global->pending;
	auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto threads = TaskScheduler::GetScheduler(context).NumberOfThreads();
	if (threads < 2 || bind.lookup || state.include_targets || !state.storage->GetSourceIdentity()) {
		return std::move(global);
	}
	const auto &options = bind.entry->Owner().Domain()->Options();
	const auto table = bind.entry->oid;
	idx_t upper = 0;
	idx_t page_bytes = 0;
	idx_t group_rows = 0;
	bool try_split = false;
	for (auto tablet : state.tablets) {
		auto head = state.storage->TabletHead(table, tablet);
		// Multiple tablets already provide independent work without extra directory reads.
		try_split = state.tablets.size() == 1 && head.next_row_id >= MIN_SPLIT_ROWS;
		upper += head.next_group_id - 1;
		page_bytes = MaxValue<idx_t>(page_bytes, head.page_max_bytes);
		group_rows = MaxValue<idx_t>(group_rows, head.group_max_rows);
		if (upper > options.max_metadata_bytes / 128) {
			return std::move(global);
		}
	}
	// Limit concurrent decode buffers and metadata. All cursors charge the same request workspace.
	const auto budget = ReadRequestOptions().max_workspace_bytes;
	const auto per_worker = group_rows * 64 + options.max_metadata_bytes + page_bytes * (state.columns.size() + 2);
	threads = MinValue<idx_t>(threads, budget / MaxValue<idx_t>(per_worker, 1));
	if (!upper || (upper < 2 && !try_split) || threads < 2) {
		return std::move(global);
	}
	const auto capacity = upper + idx_t(try_split);
	global->task_memory = make_uniq<StorageReservation>(BufferManager::GetBufferManager(*context.db),
	                                                    capacity * sizeof(RocksScanGlobalState::Task));
	global->tasks.reserve(capacity);
	for (auto tablet : state.tablets) {
		context.InterruptCheck();
		for (auto group : state.storage->RowGroups(table, tablet)) {
			if (!group || group >= UINT32_MAX || global->tasks.size() >= upper) {
				throw InvalidInputException("Invalid Rocks scan rowgroup directory");
			}
			global->tasks.push_back({tablet, uint32_t(group)});
		}
	}
	if (try_split) {
		try {
			threads = MinValue<idx_t>(threads, global->tasks.size() + 1);
			SplitDominantGroup(context, *global, table);
		} catch (const std::bad_alloc &) {
			context.InterruptCheck();
		} catch (const OutOfMemoryException &) {
			context.InterruptCheck();
		}
	}
	if (global->tasks.size() > 1) {
		global->workspace = state.storage->CreateReadWorkspace();
		global->workers = MinValue<idx_t>(threads, global->tasks.size());
	}
	return std::move(global);
}

unique_ptr<LocalTableFunctionState> InitializeScanLocal(ExecutionContext &context, TableFunctionInitInput &input,
                                                        GlobalTableFunctionState *global_state) {
	if (!global_state) {
		throw InvalidInputException("Rocks scan local requires its global execution");
	}
	auto &global = global_state->Cast<RocksScanGlobalState>();
	std::lock_guard<std::mutex> guard(global.gate);
	if (input.bind_data.get() != global.binding_identity.get()) {
		throw InvalidInputException("Rocks scan binding differs from its initialization lease");
	}
	if (global.claimed >= global.workers) {
		throw InvalidInputException("Rocks scan execution has already been claimed by a local");
	}
	auto state = global.pending ? std::move(global.pending) : PrepareScan(context.client, input);
	const bool indexed = input.execution_order == PipelineExecutionOrder::PARTITIONED && state->tablets.size() == 1;
	state->parallel = global.workers > 1 && input.max_threads > 1 &&
	                  (input.execution_order == PipelineExecutionOrder::UNORDERED || indexed);
	if (indexed && state->parallel && !global.claimed) {
		// Splitting a dominant group can move it ahead of earlier groups.
		std::sort(global.tasks.begin(), global.tasks.end(), [](const auto &a, const auto &b) {
			return std::tie(a.group, a.first_page) < std::tie(b.group, b.first_page);
		});
	}
	if (global.claimed && global.parallel != state->parallel) {
		throw InvalidInputException("Rocks scan execution order changed between workers");
	}
	global.parallel = state->parallel;
	if (!state->parallel && global.claimed) {
		state->tablets.clear();
	}
	global.claimed++;
	state->owner = global_state;
	idx_t index = 0;
	if (state->pending_filters) {
		for (const auto &filter : state->pending_filters->ColumnFilters()) {
			state->filters[index++].second = TableFilterState::Initialize(context.client, filter.Filter());
		}
	}
	state->pending_filters = nullptr;
	if (state->native_predicate) {
		state->evaluator = make_uniq<ExpressionExecutor>(context.client, *state->native_predicate);
	}
	return std::move(state);
}

idx_t SelectNativeRows(RocksScanState &state, DataChunk &scanned, SelectionVector &selection) {
	Profiler timer;
	const bool measure = state.profiled && (!state.filters.empty() || state.evaluator);
	if (measure) {
		state.native_filter_input_rows += scanned.size();
		timer.Start();
	}
	idx_t remaining = scanned.size();
	selection.Initialize(nullptr);
	for (auto &filter : state.filters) {
		if (!remaining) {
			break;
		}
		ColumnSegment::FilterSelection(selection, scanned.data[filter.first], *filter.second, scanned.size(),
		                               remaining);
	}
	if (remaining && state.evaluator) {
		// SelectExpression returns positions in the original chunk when given the current selection.
		SelectionVector refined(remaining);
		remaining =
		    state.evaluator->SelectExpression(scanned, refined, selection.IsSet() ? &selection : nullptr, remaining);
		selection = std::move(refined);
	}
	if (measure) {
		state.native_filter_ns += timer.ElapsedNanos();
	}
	if (state.profiled) {
		state.native_selected_rows += remaining;
	}
	return remaining;
}

void EncodeTargets(ClientContext &context, RocksScanState &state, const StorageReadBatch &batch, Vector &column,
                   idx_t count, optional_ptr<const SelectionVector> selection = nullptr) {
	if (batch.TargetCount() != batch.data.size()) {
		throw InvalidInputException("Rocks row targets differ from their captured batch");
	}
	Profiler timer;
	if (state.profiled) {
		timer.Start();
	}
	batch.EncodeTargetsInto(BufferManager::GetBufferManager(*context.db), column, count, selection);
	if (state.profiled) {
		state.row_targets_encoded += count;
		state.row_target_encode_ns += timer.ElapsedNanos();
	}
}

bool LookupPrimaryMatches(const Vector &primary, const vector<Value> &expected, idx_t first, idx_t probes,
                          const vector<idx_t> &positions) {
	if (!primary.GetType().EqualsIncludingCollation(expected[first].type())) {
		return false;
	}
	for (idx_t row = 0; row < positions.size(); ++row) {
		if (positions[row] >= probes || (row && positions[row] <= positions[row - 1])) {
			return false;
		}
	}
	if (primary.GetType().id() == LogicalTypeId::BIGINT) {
		auto values = primary.Values<int64_t>();
		for (idx_t row = 0; row < positions.size(); ++row) {
			if (!values[row].IsValid() ||
			    values[row].GetValue() != expected[first + positions[row]].GetValue<int64_t>()) {
				return false;
			}
		}
		return true;
	}
	auto values = primary.Values<string_t>();
	for (idx_t row = 0; row < positions.size(); ++row) {
		if (!values[row].IsValid()) {
			return false;
		}
		const auto value = values[row].GetValue();
		if (std::string_view(value.GetData(), value.GetSize()) !=
		    std::string_view(StringValue::Get(expected[first + positions[row]]))) {
			return false;
		}
	}
	return true;
}

// Retained results must own the source buffers independently of the caller's reusable vector cache.
void PublishScanOutput(RocksScanState &state, const DataChunk &scanned, DataChunk &output) {
	for (idx_t column = 0; column < state.output_projection.size(); ++column) {
		output.data[column].Reference(scanned.data[state.output_projection[column]]);
	}
	output.SetChildCardinality(scanned.size());
	if (state.profiled) {
		state.native_output_rows += output.size();
	}
}

void ScanLookup(ClientContext &context, const RocksScanBind &bind, RocksScanState &state, DataChunk &output) {
	while (state.tablet < state.tablets.size()) {
		ReadRequestOptions options;
		options.lookup_all_values_when_projection_empty = false;
		auto fetched = ReadPrimaryLookupBatch(*state.storage, BufferManager::GetBufferManager(*context.db),
		                                      bind.entry->oid, state.tablets[state.tablet], bind.lookup->keys,
		                                      state.lookup_key, MinValue<idx_t>(state.batch_rows, output.GetCapacity()),
		                                      state.lookup_projection, options, [&]() { context.InterruptCheck(); });
		auto &result = fetched.result;
		if (state.profiled) {
			state.primary_lookup_requests += fetched.probes;
			++state.primary_lookup_batches;
			state.primary_lookup_capacity_splits += fetched.capacity_splits;
			state.lookup_metrics.base_ranges += result.metrics.base_ranges;
			state.lookup_metrics.base_decoded_pages += result.metrics.base_decoded_pages;
			state.lookup_metrics.base_payload_bytes += result.metrics.base_payload_bytes;
			state.lookup_metrics.delta_ranges += result.metrics.delta_ranges;
			state.lookup_metrics.delta_records += result.metrics.delta_records;
			state.lookup_metrics.delta_decoded_pages += result.metrics.delta_decoded_pages;
			state.lookup_metrics.delta_decoded_bytes += result.metrics.delta_decoded_bytes;
			state.lookup_metrics.delta_scattered_values += result.metrics.delta_scattered_values;
			state.lookup_metrics.lookup_values_copied += result.metrics.lookup_values_copied;
		}
		if (result.batch.size() != result.positions.size() || result.positions.size() > fetched.probes ||
		    result.batch.ColumnCount() != result.projection.size() + 1 ||
		    !LookupPrimaryMatches(result.batch.data[0], bind.lookup->keys, state.lookup_key, fetched.probes,
		                          result.positions)) {
			throw InvalidInputException("PK equality result differs from its captured probe");
		}
		state.lookup_key += fetched.probes;
		if (state.lookup_key == bind.lookup->keys.size()) {
			state.lookup_key = 0;
			++state.tablet;
		}
		if (!result.batch.size()) {
			continue;
		}
		DataChunk scanned;
		scanned.InitializeEmpty(state.scan_types);
		const auto primary = state.storage->Table(bind.entry->oid).definition.primary_key_column;
		for (idx_t index = 0; index < state.projection.size(); ++index) {
			const auto &column = state.projection[index];
			if (column.column_id == COLUMN_IDENTIFIER_EMPTY) {
				scanned.data[index].Reference(Value::BOOLEAN(true), count_t(result.batch.size()));
				continue;
			}
			const auto id = state.columns[column.storage_index];
			idx_t source = 0;
			if (id != primary) {
				const auto found = std::find(result.projection.begin(), result.projection.end(), id);
				if (found == result.projection.end()) {
					throw InvalidInputException("PK result lost its captured projection");
				}
				source = 1 + idx_t(found - result.projection.begin());
			}
			scanned.data[index].Reference(result.batch.data[source]);
		}
		scanned.SetChildCardinality(result.batch.size());
		SelectionVector selection;
		const auto remaining = SelectNativeRows(state, scanned, selection);
		if (!remaining) {
			continue;
		}
		if (remaining != scanned.size()) {
			scanned.Slice(selection, remaining);
			DataChunk compact;
			compact.Initialize(BufferManager::GetBufferManager(*context.db).GetBufferAllocator(), state.scan_types,
			                   remaining);
			for (idx_t column = 0; column < scanned.ColumnCount(); ++column) {
				VectorOperations::Copy(scanned.data[column], compact.data[column], remaining, 0, 0);
			}
			compact.SetChildCardinality(remaining);
			scanned.Move(compact);
		}
		PublishScanOutput(state, scanned, output);
		return;
	}
	output.Reset();
	output.SetChildCardinality(0);
}

void ScanInternal(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	const auto &bind = input.bind_data->Cast<RocksScanBind>();
	auto &state = ScanLocal(input.local_state, input.global_state);
	if (input.bind_data.get() != state.binding_identity.get()) {
		throw InvalidInputException("Rocks scan binding differs from its initialization lease");
	}
	if (bind.planned_batch_rows && output.GetCapacity() < bind.planned_batch_rows) {
		throw InvalidInputException("Staged Rocks output capacity is smaller than its frozen batch");
	}
	if (output.ColumnCount() != state.output_projection.size()) {
		throw InternalException("Rocks output schema differs from its requested projection");
	}
	if (bind.lookup) {
		ScanLookup(context, bind, state, output);
		return;
	}
	auto &global = input.global_state->Cast<RocksScanGlobalState>();
	while (state.parallel || state.tablet < state.tablets.size()) {
		context.InterruptCheck();
		if (global.cancelled) {
			std::rethrow_exception(global.failure);
		}
		if (!state.cursor) {
			ColumnScanRange range;
			TabletId tablet;
			if (state.parallel) {
				const auto index = global.next.fetch_add(1);
				if (index >= global.tasks.size()) {
					break;
				}
				const auto &task = global.tasks[index];
				state.batch_index = index;
				tablet = task.tablet;
				range.after_group_id = task.group - 1;
				range.through_group_id = task.group;
				range.first_page_ordinal = task.first_page;
				range.past_last_page_ordinal = task.past_last_page;
			} else {
				tablet = state.tablets[state.tablet];
			}
			ScanReadPlan plan;
			plan.collect_metrics = state.profiled;
			// Ordinary SQL scans can encode rowids directly from validated keys even when filters need them eagerly.
			plan.defer_row_targets = state.include_targets && state.read_mode == ScanReadMode::Full;
			plan.project_all_when_empty = false;
			plan.output_columns = state.read_mode == ScanReadMode::Full ? state.columns : state.final_columns;
			plan.early_columns = state.early_columns;
			plan.predicates = state.predicates;
			plan.allow_pruning = !plan.predicates.empty();
			plan.pruning_only = bind.storage_predicates && bind.storage_predicates->pruning_only;
			plan.batch_rows = uint32_t(MinValue(state.batch_rows, output.GetCapacity()));
			state.cursor = state.storage->OpenColumnScan(bind.entry->oid, tablet, plan, {}, range,
			                                             state.include_targets, global.workspace);
		}
		std::optional<StorageReadBatch> next;
		if (state.read_mode == ScanReadMode::EarlySelectionLate) {
			auto candidate = state.cursor->NextCandidates();
			if (candidate) {
				if (candidate->early.data.ColumnCount() != state.early_columns.size() ||
				    candidate->early.data.size() != candidate->row_ordinals.size()) {
					throw InvalidInputException("Rocks early batch differs from its captured columns or ordinals");
				}
				StorageReservation scratch(BufferManager::GetBufferManager(*context.db),
				                           candidate->row_ordinals.size() * (sizeof(sel_t) * 3 + sizeof(uint32_t)) +
				                               256);
				SelectionVector selected;
				const auto count = SelectNativeRows(state, candidate->early.data, selected);
				vector<uint32_t> ordinals;
				ordinals.reserve(count);
				for (idx_t i = 0; i < count; ++i) {
					ordinals.push_back(candidate->row_ordinals[selected.get_index(i)]);
				}
				context.InterruptCheck();
				next = state.cursor->ReadSelected(candidate->token, ordinals);
			}
		} else {
			next = state.cursor->Next();
		}
		if (!next) {
			++state.tablet;
			state.CloseCursor();
			continue;
		}
		auto batch = std::move(*next);
		if (!batch.data.size()) {
			continue;
		}
		if (state.read_mode == ScanReadMode::EarlySelectionLate) {
			context.InterruptCheck();
			for (idx_t column = 0; column < state.final_projection.size(); ++column) {
				const auto index = state.final_projection[column];
				if (index == DConstants::INVALID_INDEX) {
					output.data[column].Reference(Value::BOOLEAN(true), count_t(batch.data.size()));
				} else {
					output.data[column].Reference(batch.data.data[index]);
				}
				batch.Pin(output.data[column]);
			}
			output.SetChildCardinality(batch.data.size());
			if (state.profiled) {
				state.native_output_rows += output.size();
			}
			return;
		}
		Profiler timer;
		if (state.profiled) {
			timer.Start();
		}
		DataChunk scanned;
		scanned.Initialize(BufferManager::GetBufferManager(*context.db).GetBufferAllocator(), state.scan_types,
		                   state.initialize_columns, MaxValue<idx_t>(batch.data.size(), 1));
		for (idx_t index = 0; index < state.projection.size(); ++index) {
			const auto &column = state.projection[index];
			if (column.column_id == COLUMN_IDENTIFIER_EMPTY) {
				scanned.data[index].Reference(Value::BOOLEAN(true), count_t(batch.data.size()));
			} else if (column.column_id == COLUMN_IDENTIFIER_ROW_ID) {
				if (state.defer_target_encoding) {
					// No filter reads this column. Leave its lazy buffer untouched until a row survives.
					continue;
				}
				EncodeTargets(context, state, batch, scanned.data[index], batch.data.size());
			} else {
				scanned.data[index].Reference(batch.data.data[column.storage_index]);
			}
			batch.Pin(scanned.data[index]);
		}
		scanned.SetChildCardinality(batch.data.size());
		if (state.profiled) {
			state.full_prepare_ns += timer.ElapsedNanos();
		}
		SelectionVector selection;
		const auto remaining = SelectNativeRows(state, scanned, selection);
		if (remaining == 0) {
			continue;
		}
		if (state.defer_target_encoding) {
			for (idx_t index = 0; index < state.projection.size(); ++index) {
				if (state.projection[index].column_id == COLUMN_IDENTIFIER_ROW_ID) {
					auto &targets = scanned.data[index];
					if (remaining == scanned.size()) {
						EncodeTargets(context, state, batch, targets, remaining);
					} else {
						FlatVector::ValidityMutable(targets).SetAllInvalid(scanned.size());
						EncodeTargets(context, state, batch, targets, remaining, &selection);
					}
					batch.Pin(targets);
				}
			}
		}
		if (state.profiled) {
			timer.Start();
		}
		if (remaining != scanned.size()) {
			scanned.Slice(selection, remaining);
		}
		if (!state.include_targets) {
			const auto compact = state.cursor->TryCompactOutput(scanned);
			if (state.profiled && compact) {
				state.native_scan_rows_copied += scanned.size();
				state.native_compact_output_reserved_bytes += compact;
			}
		}
		PublishScanOutput(state, scanned, output);
		if (state.profiled) {
			state.full_publish_ns += timer.ElapsedNanos();
		}
		return;
	}
	output.Reset();
	output.SetChildCardinality(0);
}
void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
	auto &state = ScanLocal(input.local_state, input.global_state);
	if (state.failed) {
		throw InvalidInputException("Rocks scan cannot resume after failure");
	}
	try {
		ScanInternal(context, input, output);
		if (!state.parallel && output.size()) {
			++state.batch_index;
		}
	} catch (...) {
		state.failed = true;
		auto &global = input.global_state->Cast<RocksScanGlobalState>();
		{
			std::lock_guard<std::mutex> guard(global.gate);
			if (!global.cancelled) {
				global.failure = std::current_exception();
				global.cancelled = true;
			}
		}
		state.CloseCursor();
		throw;
	}
}

void GetMetrics(TableFunctionGetMetricsInput &input) {
	if (!input.local_state) {
		return;
	}
	auto &state = ScanLocal(input.local_state, input.global_state);
	if (!state.completed_metrics && (!state.cursor || !state.cursor->metrics())) {
		return;
	}
	auto metrics = state.completed_metrics.value_or(ScanReadMetrics {});
	if (state.cursor && state.cursor->metrics()) {
		AccumulateMetrics(metrics, *state.cursor->metrics());
	}
	const bool lookup = bool(input.bind_data->Cast<RocksScanBind>().lookup);
	auto counters = lookup ? OperatorMetrics::CounterSnapshot {} : CursorCounters(metrics);
	if (!lookup && state.read_mode == ScanReadMode::Full) {
		counters["rocks_scan.native.scan_rows_copied"] = state.native_scan_rows_copied;
		counters["rocks_scan.native.compact_output_reserved_bytes"] = state.native_compact_output_reserved_bytes;
		counters["rocks_scan.native.full_prepare_ns"] = state.full_prepare_ns;
		counters["rocks_scan.native.full_publish_ns"] = state.full_publish_ns;
	}
	counters["rocks_scan.native.filter_ns"] = state.native_filter_ns;
	counters["rocks_scan.native.filter_input_rows"] = state.native_filter_input_rows;
	counters["rocks_scan.native.selected_rows"] = state.native_selected_rows;
	counters["rocks_scan.native.output_rows"] = state.native_output_rows;
	if (lookup) {
		counters["rocks_scan.lookup.runtime_filter_columns"] =
		    state.lookup_runtime_filters ? state.lookup_runtime_filters->ColumnFilterCount() : 0;
		counters["rocks_scan.lookup.runtime_filter_metadata_reserved_bytes"] =
		    state.lookup_filter_metadata ? state.lookup_filter_metadata->bytes : 0;
		counters["rocks_scan.native.primary_lookup_requests"] = state.primary_lookup_requests;
		counters["rocks_scan.native.primary_lookup_batches"] = state.primary_lookup_batches;
		counters["rocks_scan.native.primary_lookup_capacity_splits"] = state.primary_lookup_capacity_splits;
		counters["rocks_scan.lookup.base_ranges"] = state.lookup_metrics.base_ranges;
		counters["rocks_scan.lookup.base_decoded_pages"] = state.lookup_metrics.base_decoded_pages;
		counters["rocks_scan.lookup.base_payload_bytes"] = state.lookup_metrics.base_payload_bytes;
		counters["rocks_scan.lookup.delta_ranges"] = state.lookup_metrics.delta_ranges;
		counters["rocks_scan.lookup.delta_records"] = state.lookup_metrics.delta_records;
		counters["rocks_scan.lookup.delta_decoded_pages"] = state.lookup_metrics.delta_decoded_pages;
		counters["rocks_scan.lookup.delta_decoded_bytes"] = state.lookup_metrics.delta_decoded_bytes;
		counters["rocks_scan.lookup.delta_scattered_values"] = state.lookup_metrics.delta_scattered_values;
		counters["rocks_scan.lookup.values_copied"] = state.lookup_metrics.lookup_values_copied;
	}
	counters["rocks_scan.native.row_targets_encoded"] = state.row_targets_encoded;
	counters["rocks_scan.native.row_target_encode_ns"] = state.row_target_encode_ns;
	if (state.read_mode == ScanReadMode::EarlySelectionLate) {
		counters["rocks_scan.native.early_rows_copied"] = 0;
		counters["rocks_scan.native.late_rows_copied"] = 0;
	}
	auto info = input.operator_metrics.GetExtraInfo();
	info["rocks_scan.read_mode"] = input.bind_data->Cast<RocksScanBind>().lookup ? "pk_lookup"
	                               : state.read_mode == ScanReadMode::Full       ? "full"
	                                                                             : "early_selection_late";
	input.operator_metrics.SetExtraInfo(std::move(info));
	if (!state.metrics_source) {
		state.metrics_source = OperatorMetrics::CreateCounterSource();
	}
	input.operator_metrics.SetCounterSnapshot(state.metrics_source, counters);
}
} // namespace

void PrepareRocksPlanningDependencies(ClientContext &context, LogicalOperator &root) {
	auto facts = PlanningFactsState::Current(context);
	struct Source {
		LogicalGet *get;
		bool qualified = false, known = true;
		vector<uint32_t> columns;
	};
	vector<Source> sources;
	try {
		StorageReservation scratch(BufferManager::GetBufferManager(*context.db), 4096);
		idx_t units = 16;
		auto charge = [&](idx_t amount = 1) {
			if (amount > 65536 - units) {
				throw OutOfMemoryException("Rocks query dependency capacity exceeded");
			}
			units += amount;
			scratch.Resize(units * 256);
			context.InterruptCheck();
		};
		std::map<idx_t, LogicalOperator *> producers;
		std::set<idx_t> visited;
		vector<pair<LogicalOperator *, idx_t>> pending {{&root, 0}};
		vector<pair<LogicalOperator *, const Expression *>> orders;
		while (!pending.empty()) {
			auto item = pending.back();
			pending.pop_back();
			charge();
			if (item.second >= 1000) {
				throw OutOfMemoryException("Rocks query dependency depth exceeded");
			}
			auto &node = *item.first;
			if (node.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				auto &cte = node.Cast<LogicalMaterializedCTE>();
				producers.emplace(cte.table_index.index, cte.children[0].get());
				pending.emplace_back(cte.children[1].get(), item.second + 1);
				continue;
			}
			if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				const auto &ref = node.Cast<LogicalCTERef>();
				auto found = producers.find(ref.cte_index.index);
				if (found != producers.end() && visited.insert(ref.cte_index.index).second) {
					pending.emplace_back(found->second, item.second + 1);
				}
			}
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				if (IsRocksPlanningSource(get)) {
					if (facts && get.bind_data->Cast<RocksScanBind>().statistics->facts != facts) {
						throw InvalidInputException("Rocks source binding bypassed its active planning facts scope");
					}
					get.bind_data->Cast<RocksScanBind>().statistics->dependencies_prepared = true;
					sources.push_back({&get});
				}
			}
			if (node.type == LogicalOperatorType::LOGICAL_LIMIT &&
			    node.Cast<LogicalLimit>().limit_val.Type() != LimitNodeType::UNSET && node.children.size() == 1) {
				auto input = node.children[0].get();
				while (input->type == LogicalOperatorType::LOGICAL_PROJECTION && input->children.size() == 1) {
					input = input->children[0].get();
					charge();
				}
				if (input->type == LogicalOperatorType::LOGICAL_ORDER_BY && input->children.size() == 1) {
					for (const auto &order : input->Cast<LogicalOrder>().orders) {
						charge();
						orders.emplace_back(input->children[0].get(), order.expression.get());
					}
				}
			}
			if (node.type == LogicalOperatorType::LOGICAL_TOP_N && node.children.size() == 1) {
				for (const auto &order : node.Cast<LogicalTopN>().orders) {
					charge();
					orders.emplace_back(node.children[0].get(), order.expression.get());
				}
			}
			for (auto &child : node.children) {
				pending.emplace_back(child.get(), item.second + 1);
			}
		}
		if (sources.empty()) {
			return;
		}
		auto same_source = [&](LogicalGet &left, LogicalGet &right) {
			if (!IsRocksPlanningSource(right)) {
				return false;
			}
			const auto &a = left.bind_data->Cast<RocksScanBind>(), &b = right.bind_data->Cast<RocksScanBind>();
			return a.entry->oid == b.entry->oid && a.entry->Owner().GetOid() == b.entry->Owner().GetOid() &&
			       a.view == b.view;
		};
		if (!orders.empty()) {
			for (auto &source : sources) {
				vector<JoinFilterPushdownColumn> probes;
				for (auto binding : source.get->GetColumnBindings()) {
					charge();
					JoinFilterPushdownColumn column;
					column.probe_column_index = binding;
					probes.push_back(std::move(column));
				}
				vector<PushdownFilterTarget> targets;
				JoinFilterPushdownOptimizer::GetPushdownFilterTargets(*source.get, probes, targets);
				source.qualified = !targets.empty();
			}
		}
		for (const auto &order : orders) {
			vector<pair<LogicalGet *, uint32_t>> resolved;
			bool known = order.second->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF;
			if (known) {
				vector<JoinFilterPushdownColumn> columns;
				JoinFilterPushdownColumn column;
				column.probe_column_index = order.second->Cast<BoundColumnRefExpression>().Binding();
				columns.push_back(std::move(column));
				std::function<bool(LogicalOperator &, const vector<JoinFilterPushdownColumn> &, idx_t)> resolve;
				resolve = [&](LogicalOperator &input, const vector<JoinFilterPushdownColumn> &refs, idx_t depth) {
					charge(refs.size() + 1);
					if (depth >= 1000) {
						return false;
					}
					bool complete = true;
					vector<PushdownFilterTarget> targets;
					JoinFilterPushdownOptimizer::GetPushdownFilterTargets(input, refs, targets);
					for (auto &target : targets) {
						for (const auto &value : target.columns) {
							if (value.mode != JoinFilterPushdownMode::RECONSTRUCT_EXPRESSION ||
							    (value.input_expression &&
							     value.input_expression->GetExpressionClass() != ExpressionClass::BOUND_REF)) {
								complete = false;
								continue;
							}
							const auto &id = target.get.GetColumnIndex(value.probe_column_index);
							if (id.HasChildren() || id.GetPrimaryIndex() >= COLUMN_IDENTIFIER_ROW_ID) {
								complete = false;
								continue;
							}
							resolved.emplace_back(&target.get, uint32_t(id.GetPrimaryIndex() + 1));
						}
					}
					reference_map_t<LogicalCTERef, vector<JoinFilterPushdownColumn>> ctes;
					JoinFilterPushdownOptimizer::GetCTEFilterTargets(input, refs, ctes);
					for (auto &entry : ctes) {
						auto &ref = entry.first.get();
						auto producer = producers.find(ref.cte_index.index);
						if (ref.is_recurring || producer == producers.end()) {
							complete = false;
							continue;
						}
						auto bindings = producer->second->GetColumnBindings();
						for (auto &value : entry.second) {
							const auto slot = value.probe_column_index.column_index.GetIndex();
							if (slot >= bindings.size() ||
							    (value.input_expression &&
							     value.input_expression->GetExpressionClass() != ExpressionClass::BOUND_REF)) {
								complete = false;
								continue;
							}
							vector<JoinFilterPushdownColumn> mapped;
							auto copy = value.Copy();
							copy.probe_column_index = bindings[slot];
							mapped.push_back(std::move(copy));
							complete = resolve(*producer->second, mapped, depth + 1) && complete;
						}
					}
					return complete;
				};
				known = resolve(*order.first, columns, 0) && !resolved.empty();
			}
			for (auto &source : sources) {
				if (!source.qualified) {
					continue;
				}
				bool matched = false;
				for (const auto &target : resolved) {
					if (same_source(*source.get, *target.first)) {
						source.columns.push_back(target.second);
						matched = true;
						charge();
					}
				}
				source.known = source.known && known && matched;
			}
		}
		for (auto &source : sources) {
			auto &binding = source.get->bind_data->Cast<RocksScanBind>();
			if (!source.known) {
				source.columns.clear();
			}
			std::sort(source.columns.begin(), source.columns.end());
			source.columns.erase(std::unique(source.columns.begin(), source.columns.end()), source.columns.end());
			if (binding.statistics->facts_source) {
				auto retained = binding.statistics->facts->Dependencies(*binding.statistics->facts_source, source.known,
				                                                        source.columns);
				source.known = retained.has_value();
				source.columns = retained ? std::move(*retained) : vector<uint32_t>();
			}
			binding.statistics->dependencies = make_shared_ptr<BoundScanDependencies>(
			    BufferManager::GetBufferManager(*context.db), source.known, std::move(source.columns));
		}
	} catch (const std::bad_alloc &) {
		if (facts && facts->Mode() == PlanningFactsMode::Archive) {
			throw;
		}
		if (facts) {
			facts->MarkIncomplete();
		}
		InvalidateRocksPlanningDependencies(root);
	} catch (const OutOfMemoryException &) {
		if (facts && facts->Mode() == PlanningFactsMode::Archive) {
			throw;
		}
		if (facts) {
			facts->MarkIncomplete();
		}
		InvalidateRocksPlanningDependencies(root);
	}
}

TableFunction RocksTableEntry::GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data) {
	return GetScanFunction(context, bind_data, ScanReadMode::Full);
}

TableFunction RocksTableEntry::GetScanFunction(ClientContext &context, unique_ptr<FunctionData> &bind_data,
                                               ScanReadMode mode) {
	if (mode != ScanReadMode::Full && mode != ScanReadMode::EarlySelectionLate) {
		throw InvalidInputException("Invalid Rocks scan read mode");
	}
	auto storage_filtering = CaptureStorageFiltering();
	auto view = Owner().TransactionFor(context).ReadView(context);
	auto statistics = make_shared_ptr<BoundScanStatistics>(BufferManager::GetBufferManager(*context.db));
	statistics->facts = PlanningFactsState::Current(context);
	if (statistics->facts) {
		auto identity = view->GetSourceIdentity();
		if (identity) {
			statistics->facts_source = statistics->facts->BindSource(*identity, ParentSchema().oid, view->Table(oid),
			                                                         storage_filtering, Owner().Domain()->Options());
			if (statistics->facts_source) {
				storage_filtering = statistics->facts->Filtering(*statistics->facts_source);
			}
		} else {
			statistics->facts->MissingPrivateSource();
		}
	}
	bind_data = make_uniq<RocksScanBind>(shared_from_this(), std::move(view), storage_filtering, std::move(statistics),
	                                     nullptr, mode);
	TableFunction function("rocks_scan", {}, Scan, nullptr, InitializeScan, InitializeScanLocal);
	function.get_partition_data = [](ClientContext &, TableFunctionGetPartitionInput &input) {
		if (input.partition_info.RequiresPartitionColumns()) {
			throw InternalException("Rocks scan does not provide partition columns");
		}
		return OperatorPartitionData(ScanLocal(input.local_state, input.global_state).batch_index);
	};
	function.projection_pushdown = true;
	function.supports_bind_data_copy = true;
	function.get_table_entry = [](optional_ptr<const FunctionData> data) -> optional_ptr<TableCatalogEntry> {
		return data->Cast<RocksScanBind>().entry.get();
	};
	function.get_metrics = GetMetrics;
	function.cardinality = GetCardinality;
	function.statistics = GetColumnStatistics;
	function.get_staged_scan = GetStagedScan;
	function.get_lookup_scan = GetLookupScan;
	function.get_staged_filter = GetStagedFilter;
	function.get_scan_work = [](ClientContext &context, const LogicalGet &get, shared_ptr<TableFunctionInfo> &state) {
		const auto &binding = get.bind_data->Cast<RocksScanBind>();
		if (binding.read_mode != ScanReadMode::Full) {
			return unique_ptr<TableScanWork>();
		}
		if (binding.storage_filtering && !binding.storage_predicates && get.table_filters.ColumnFilterCount()) {
			return unique_ptr<TableScanWork>();
		}
		optional_ptr<const vector<ColumnPredicate>> predicates;
		if (binding.storage_predicates && get.table_filters.ColumnFilterCount()) {
			predicates = &binding.storage_predicates->values;
		}
		return EstimateRocksScanWork(context, get, state, binding.entry, binding.view, binding.storage_filtering,
		                             predicates, nullptr, binding.statistics->facts, binding.statistics->facts_source,
		                             std::nullopt, 1,
		                             binding.storage_predicates && binding.storage_predicates->pruning_only);
	};
	function.pushdown_complex_filter = CaptureStoragePredicates;
	function.pushdown_expression = [](ClientContext &, const LogicalGet &, Expression &) {
		return true;
	};
	function.filter_pushdown = true;
	function.filter_prune = true;
	return function;
}

} // namespace rocks_storage
} // namespace duckdb
