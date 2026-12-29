#include "duckdb/optimizer/common_subplan_optimizer.hpp"

#include "duckdb/main/client_context.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cte_inlining.hpp"
#include "duckdb/optimizer/column_binding_replacer.hpp"
#include "duckdb/planner/operator/list.hpp"
#include "duckdb/common/serializer/memory_stream.hpp"
#include "duckdb/common/serializer/binary_serializer.hpp"
#include "duckdb/common/arena_containers/arena_unordered_map.hpp"
#include "duckdb/common/arena_containers/arena_vector.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/common/limits.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/expression_barrier.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/planner/logical_operator_repeatability.hpp"

#include <algorithm>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Subplan Signature/Info
//===--------------------------------------------------------------------===//
static vector<ColumnBinding>
GetExpandedColumnBindings(LogicalOperator &op, optional_ptr<vector<reference<LogicalGet>>> scans = nullptr,
                          optional_ptr<vector<reference<LogicalOperator>>> expression_sources = nullptr) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_FILTER:
	case LogicalOperatorType::LOGICAL_ORDER_BY:
	case LogicalOperatorType::LOGICAL_LIMIT:
	case LogicalOperatorType::LOGICAL_TOP_N:
		return GetExpandedColumnBindings(*op.children[0], scans, expression_sources);
	case LogicalOperatorType::LOGICAL_WINDOW:
	case LogicalOperatorType::LOGICAL_UNNEST: {
		auto bindings = GetExpandedColumnBindings(*op.children[0], scans, expression_sources);
		const auto table_index = op.GetTableIndex()[0];
		for (auto col_idx : ProjectionIndex::GetIndexes(op.expressions.size())) {
			bindings.emplace_back(table_index, col_idx);
		}
		return bindings;
	}
	case LogicalOperatorType::LOGICAL_ANY_JOIN:
	case LogicalOperatorType::LOGICAL_ASOF_JOIN:
	case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
		auto &join = op.Cast<LogicalJoin>();
		if (join.join_type == JoinType::RIGHT_SEMI || join.join_type == JoinType::RIGHT_ANTI) {
			return GetExpandedColumnBindings(*op.children[1], scans, expression_sources);
		}
		auto left_bindings = GetExpandedColumnBindings(*op.children[0], scans, expression_sources);
		if (join.join_type == JoinType::SEMI || join.join_type == JoinType::ANTI) {
			return left_bindings;
		}
		if (join.join_type == JoinType::MARK) {
			left_bindings.emplace_back(join.mark_index, ProjectionIndex(0));
			return left_bindings;
		}
		auto right_bindings = GetExpandedColumnBindings(*op.children[1], scans, expression_sources);
		left_bindings.insert(left_bindings.end(), right_bindings.begin(), right_bindings.end());
		return left_bindings;
	}
	case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
	case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN: {
		auto left_bindings = GetExpandedColumnBindings(*op.children[0], scans, expression_sources);
		auto right_bindings = GetExpandedColumnBindings(*op.children[1], scans, expression_sources);
		left_bindings.insert(left_bindings.end(), right_bindings.begin(), right_bindings.end());
		return left_bindings;
	}
	case LogicalOperatorType::LOGICAL_GET:
		if (scans) {
			scans->emplace_back(op.Cast<LogicalGet>());
		}
		return op.GetColumnBindings();
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
	case LogicalOperatorType::LOGICAL_PROJECTION:
		if (expression_sources) {
			expression_sources->emplace_back(op);
		}
		return op.GetColumnBindings();
	default:
		return op.GetColumnBindings();
	}
}

static TableIndex GetExpressionOutputTableIndex(const LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		return op.Cast<LogicalAggregate>().aggregate_index;
	case LogicalOperatorType::LOGICAL_PROJECTION:
		return op.Cast<LogicalProjection>().table_index;
	default:
		throw InternalException("Operator has no expandable expression outputs");
	}
}

static bool CanShareSubplanExpression(const Expression &expr) {
	if (expr.IsVolatile() || expr.CanThrow() || ExpressionBarrier::Contains(expr)) {
		return false;
	}
	bool unsafe = false;
	ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
	    expr, [&](const BoundColumnRefExpression &ref) { unsafe |= ref.Depth() != 0; });
	ExpressionIterator::VisitExpression<BoundFunctionExpression>(expr, [&](const BoundFunctionExpression &function) {
		unsafe |= ExpressionFilter::IsOptionalExpression(function);
	});
	return !unsafe;
}

static bool CanCombineAggregateState(const BoundAggregateExpression &aggregate) {
	const auto &function = aggregate.Function();
	if (aggregate.IsDistinct() || aggregate.GetOrderBys() ||
	    aggregate.StateExportMode() != AggregateStateExportMode::NONE || !function.HasGetStateTypeCallback() ||
	    function.HasExportAggregateStateCallback() || function.HasImportAggregateStateCallback()) {
		return false;
	}
	// Combining growing states can use more memory than evaluating the original aggregates separately.
	const auto layout = function.GetStateType(aggregate.BindInfo().get());
	return layout.field.IsFixedSize(layout.type);
}

enum class ConversionType {
	TO_CANONICAL,
	RESTORE_ORIGINAL,
};

class PlanSignatureColumnIndexMap {
public:
	explicit PlanSignatureColumnIndexMap(ArenaAllocator &allocator)
	    : to_canonical(allocator), restore_original(allocator) {
	}

public:
	template <ConversionType TYPE>
	bool Empty() const {
		return GetMap<TYPE>().empty();
	}

	void Insert(const ProjectionIndex original, const ProjectionIndex canonical) {
		D_ASSERT(to_canonical.find(original) == to_canonical.end());
		D_ASSERT(restore_original.find(canonical) == restore_original.end());
		to_canonical.emplace(make_pair(original, canonical));
		restore_original.emplace(make_pair(canonical, original));
	}

	template <ConversionType TYPE>
	ProjectionIndex Get(const ProjectionIndex index) const {
		D_ASSERT(!Empty<TYPE>());
		return GetMap<TYPE>().at(index);
	}

private:
	template <ConversionType TYPE>
	const arena_unordered_map<ProjectionIndex, ProjectionIndex> &GetMap() const {
		return TYPE == ConversionType::TO_CANONICAL ? to_canonical : restore_original;
	}

private:
	//! Map from original column index to canonical column index (and reverse)
	arena_unordered_map<ProjectionIndex, ProjectionIndex> to_canonical;
	arena_unordered_map<ProjectionIndex, ProjectionIndex> restore_original;
};

class PlanSignatureTableIndexMap {
public:
	explicit PlanSignatureTableIndexMap(ArenaAllocator &allocator_p)
	    : allocator(allocator_p), table_index_map(allocator), to_canonical_table_index(allocator),
	      restore_original_table_index(allocator), restore_original_table_filter_index(allocator) {
	}

public:
	const arena_unordered_map<TableIndex, PlanSignatureColumnIndexMap> &GetMap() const {
		return table_index_map;
	}

	void AddColumnMapping(TableIndex table_index, ProjectionIndex original, ProjectionIndex canonical) {
		table_index_map.at(table_index).Insert(original, canonical);
	}

	template <ConversionType TYPE>
	bool Convert(LogicalOperator &op) {
		Initialize<TYPE>(op);
		ConvertTableIndices<TYPE>(op);
		ConvertProjectionMaps<TYPE>(op);
		auto can_materialize = ConvertColumnIndices<TYPE>(op);
		ConvertChildren<TYPE>(op);
		return ConvertExpressions<TYPE>(op) && can_materialize;
	}

private:
	template <ConversionType TYPE>
	void Initialize(LogicalOperator &op) {
		if (TYPE == ConversionType::TO_CANONICAL) {
			// Clear temporary data structures
			to_canonical_table_index.clear();
			restore_original_table_index.clear();
			restore_original_table_filter_index.clear();
			column_ids.clear();
			chunk_column_ids.clear();
			projection_ids.clear();
			table_indices.clear();
			projection_maps.clear();
			expression_info.clear();

			// Store temporary mapping
			for (const auto &child_op : op.children) {
				for (const auto &child_cb : GetExpandedColumnBindings(*child_op)) {
					const auto &original = child_cb.table_index;
					auto it = to_canonical_table_index.find(original);
					if (it != to_canonical_table_index.end()) {
						continue; // We've seen this table index before
					}
					TableIndex canonical(CANONICAL_TABLE_INDEX_OFFSET + to_canonical_table_index.size());
					D_ASSERT(to_canonical_table_index.find(original) == to_canonical_table_index.end());
					D_ASSERT(restore_original_table_index.find(canonical) == restore_original_table_index.end());
					to_canonical_table_index.emplace(make_pair(original, canonical));
					restore_original_table_index.emplace(make_pair(canonical, original));
				}
			}
		}
	}

	template <ConversionType TYPE>
	void ConvertTableIndices(LogicalOperator &op) {
#ifdef D_ASSERT_IS_ENABLED
		const auto table_indices_verification = op.GetTableIndex();
#endif
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_GET:
			ConvertTableIndex<TYPE>(op.Cast<LogicalGet>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_CHUNK_GET:
			ConvertTableIndex<TYPE>(op.Cast<LogicalColumnDataGet>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
			ConvertTableIndex<TYPE>(op.Cast<LogicalExpressionGet>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
			ConvertTableIndex<TYPE>(op.Cast<LogicalDummyScan>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_CTE_REF:
			ConvertTableIndex<TYPE>(op.Cast<LogicalCTERef>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_PROJECTION:
			ConvertTableIndex<TYPE>(op.Cast<LogicalProjection>().table_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_PIVOT:
			ConvertTableIndex<TYPE>(op.Cast<LogicalPivot>().pivot_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_UNNEST:
			ConvertTableIndex<TYPE>(op.Cast<LogicalUnnest>().unnest_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_WINDOW:
			ConvertTableIndex<TYPE>(op.Cast<LogicalWindow>().window_index, 0);
			break;
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggr = op.Cast<LogicalAggregate>();
			ConvertTableIndex<TYPE>(aggr.group_index, 0);
			ConvertTableIndex<TYPE>(aggr.aggregate_index, 1);
			if (aggr.groupings_index.IsValid()) {
				ConvertTableIndex<TYPE>(aggr.groupings_index, 2);
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto &join = op.Cast<LogicalJoin>();
			if (join.join_type == JoinType::MARK) {
				ConvertTableIndex<TYPE>(join.mark_index, 0);
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			ConvertTableIndex<TYPE>(op.Cast<LogicalSetOperation>().table_index, 0);
			break;
		default:
			break;
		}
#ifdef D_ASSERT_IS_ENABLED
		if (TYPE == ConversionType::TO_CANONICAL) {
			D_ASSERT(table_indices == table_indices_verification);
		}
#endif
	}

	template <ConversionType TYPE>
	void ConvertProjectionMaps(LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto &join = op.Cast<LogicalJoin>();
			if (TYPE == ConversionType::TO_CANONICAL) {
				D_ASSERT(projection_maps.empty());
				projection_maps.push_back(std::move(join.left_projection_map));
				projection_maps.push_back(std::move(join.right_projection_map));
			} else {
				D_ASSERT(TYPE == ConversionType::RESTORE_ORIGINAL);
				D_ASSERT(!projection_maps.empty());
				join.left_projection_map = std::move(projection_maps[0]);
				join.right_projection_map = std::move(projection_maps[1]);
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_FILTER: {
			auto &filter = op.Cast<LogicalFilter>();
			if (TYPE == ConversionType::TO_CANONICAL) {
				D_ASSERT(projection_maps.empty());
				projection_maps.push_back(std::move(filter.projection_map));
			} else {
				D_ASSERT(TYPE == ConversionType::RESTORE_ORIGINAL);
				D_ASSERT(!projection_maps.empty());
				filter.projection_map = std::move(projection_maps[0]);
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_ORDER_BY: {
			auto &order = op.Cast<LogicalOrder>();
			if (TYPE == ConversionType::TO_CANONICAL) {
				D_ASSERT(projection_maps.empty());
				projection_maps.push_back(std::move(order.projection_map));
			} else {
				D_ASSERT(TYPE == ConversionType::RESTORE_ORIGINAL);
				D_ASSERT(!projection_maps.empty());
				order.projection_map = std::move(projection_maps[0]);
			}
			break;
		}
		default:
			break;
		}
	}

	template <ConversionType TYPE>
	void ConvertTableIndex(TableIndex &table_index, const idx_t i) {
		switch (TYPE) {
		case ConversionType::TO_CANONICAL:
			D_ASSERT(table_indices.size() == i);
			D_ASSERT(table_index_map.find(table_index) == table_index_map.end());
			table_index_map.emplace(table_index, PlanSignatureColumnIndexMap(allocator));
			table_indices.emplace_back(table_index);
			table_index = TableIndex(CANONICAL_TABLE_INDEX_OFFSET + to_canonical_table_index.size() + i);
			break;
		case ConversionType::RESTORE_ORIGINAL:
			table_index = table_indices[i];
			break;
		}
	}

	template <ConversionType TYPE>
	bool ConvertColumnIndices(LogicalOperator &op) {
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			switch (TYPE) {
			case ConversionType::TO_CANONICAL: {
				// Source ordinality is represented by the bound operators.
				source_ordinality = get.source_ordinality;
				get.source_ordinality = OrdinalityType::WITHOUT_ORDINALITY;
				D_ASSERT(column_ids.empty());
				// Grab selected GET columns and populate with all possible columns
				column_ids = std::move(get.GetMutableColumnIds());
				for (idx_t col_idx = 0; col_idx < get.names.size(); col_idx++) {
					get.GetMutableColumnIds().push_back(ColumnIndex(col_idx));
				}
				for (const auto &vc : get.virtual_columns) {
					get.GetMutableColumnIds().push_back(ColumnIndex(vc.first));
				}

				// Also temporarily don't project any columns out
				projection_ids = std::move(get.projection_ids);

				// FIXME: can probably work for nested columns in the future
				for (const auto &col_id : column_ids) {
					if (col_id.IsVirtualColumn() || col_id.HasChildren()) {
						return false;
					}
				}

				auto register_filter_index = [&](ProjectionIndex filter_index) {
					D_ASSERT(filter_index.GetIndex() < column_ids.size());
					const auto canonical_index = ProjectionIndex(column_ids[filter_index.GetIndex()].GetPrimaryIndex());
					auto entry = restore_original_table_filter_index.emplace(canonical_index, filter_index);
					return entry.second || entry.first->second == filter_index;
				};
				bool valid_filter_indexes = true;
				get.table_filters.VisitColumns([&](ProjectionIndex column) {
					valid_filter_indexes = valid_filter_indexes && register_filter_index(column);
				});
				if (!valid_filter_indexes) {
					restore_original_table_filter_index.clear();
					return false;
				}
				if (!restore_original_table_filter_index.empty()) {
					get.table_filters.RemapColumns([&](ProjectionIndex column) {
						return ProjectionIndex(column_ids[column.GetIndex()].GetPrimaryIndex());
					});
				}

				// Store mapping for base tables
				auto &column_index_map = table_index_map.at(table_indices[0]);
				if (projection_ids.empty()) {
					for (idx_t col_idx = 0; col_idx < column_ids.size(); col_idx++) {
						ProjectionIndex primary_index(column_ids[col_idx].GetPrimaryIndex());
						column_index_map.Insert(ProjectionIndex(col_idx), primary_index);
					}
				} else {
					for (const auto &proj_id : projection_ids) {
						ProjectionIndex primary_index(column_ids[proj_id].GetPrimaryIndex());
						column_index_map.Insert(proj_id, primary_index);
					}
				}
				break;
			}
			case ConversionType::RESTORE_ORIGINAL:
				get.source_ordinality = source_ordinality;
				D_ASSERT(!column_ids.empty());
				get.GetMutableColumnIds() = std::move(column_ids);
				D_ASSERT(get.projection_ids.empty());
				get.projection_ids = std::move(projection_ids);
				if (!restore_original_table_filter_index.empty()) {
					get.table_filters.RemapColumns(
					    [&](ProjectionIndex column) { return restore_original_table_filter_index.at(column); });
				}
				break;
			}
		}
		if (op.type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			auto &get = op.Cast<LogicalColumnDataGet>();
			switch (TYPE) {
			case ConversionType::TO_CANONICAL: {
				D_ASSERT(chunk_column_ids.empty());
				chunk_column_ids = get.GetColumnIds();

				unordered_set<column_t> selected_columns;
				for (auto column_id : chunk_column_ids) {
					if (!selected_columns.insert(column_id).second) {
						return false;
					}
				}

				// Expose all collection columns so pruning does not change the scan signature.
				vector<column_t> all_column_ids;
				all_column_ids.reserve(get.chunk_types.size());
				for (idx_t column_id = 0; column_id < get.chunk_types.size(); column_id++) {
					all_column_ids.push_back(column_id);
				}
				get.SetColumnIds(std::move(all_column_ids));

				auto &column_index_map = table_index_map.at(table_indices[0]);
				for (idx_t column_idx = 0; column_idx < chunk_column_ids.size(); column_idx++) {
					column_index_map.Insert(ProjectionIndex(column_idx), ProjectionIndex(chunk_column_ids[column_idx]));
				}
				break;
			}
			case ConversionType::RESTORE_ORIGINAL:
				get.SetColumnIds(std::move(chunk_column_ids));
				break;
			}
		}
		return true;
	}

	template <ConversionType TYPE>
	void ConvertChildren(LogicalOperator &op) {
		switch (TYPE) {
		case ConversionType::TO_CANONICAL:
			D_ASSERT(children.empty());
			children = std::move(op.children);
			break;
		case ConversionType::RESTORE_ORIGINAL:
			D_ASSERT(op.children.empty());
			op.children = std::move(children);
			break;
		}
	}

	template <ConversionType TYPE>
	bool ConvertExpressions(LogicalOperator &op) {
		idx_t info_idx = 0;
		bool can_materialize = true;
		LogicalOperatorVisitor::EnumerateExpressions(op, [&](unique_ptr<Expression> *expr) {
			ExpressionIterator::EnumerateExpression(*expr, [&](unique_ptr<Expression> &child) {
				ConvertExpression<TYPE>(child, info_idx, can_materialize);
			});
		});
		if (op.type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = op.Cast<LogicalGet>();
			for (auto &entry : get.table_filters.ColumnFilters()) {
				auto &expression_filter =
				    ExpressionFilter::GetExpressionFilter(entry.Filter(), "CommonSubplanOptimizer::ConvertExpressions");
				ConvertExpression<TYPE>(expression_filter.expr, info_idx, can_materialize);
			}
		}
		return can_materialize;
	}

	template <ConversionType TYPE>
	void ConvertExpression(unique_ptr<Expression> &expr_p, idx_t &info_idx, bool &can_materialize) {
		const auto &table_index_mapping =
		    TYPE == ConversionType::TO_CANONICAL ? to_canonical_table_index : restore_original_table_index;

		// Determine the default fields: these are cleared when converting to canonical and restored afterwards
		Identifier alias;
		QueryLocation query_location;
		switch (TYPE) {
		case ConversionType::TO_CANONICAL:
			expression_info.emplace_back(expr_p->GetAlias(), expr_p->GetQueryLocation());
			break;
		case ConversionType::RESTORE_ORIGINAL: {
			auto &info = expression_info[info_idx++];
			alias = Identifier(std::move(info.first));
			query_location = info.second;
			break;
		}
		}

		if (expr_p->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
			// Replace column binding
			auto &col_ref = expr_p->Cast<BoundColumnRefExpression>();
			auto binding = col_ref.Binding();
			const auto lookup_idx = TYPE == ConversionType::TO_CANONICAL
			                            ? binding.table_index
			                            : restore_original_table_index.at(binding.table_index);
			auto &table_map = table_index_map.at(lookup_idx);
			if (!table_map.Empty<TYPE>()) {
				// Replace column index
				binding.column_index = table_map.Get<TYPE>(binding.column_index);
			}
			// Replace table index
			binding.table_index = table_index_mapping.at(binding.table_index);
			expr_p = make_uniq<BoundColumnRefExpression>(std::move(alias), col_ref.GetReturnType(), binding,
			                                             col_ref.Depth(), query_location);
		} else {
			expr_p->SetAlias(std::move(alias));
			expr_p->SetQueryLocation(query_location);
		}
		if (expr_p->IsVolatile()) {
			can_materialize = false;
		}
	}

private:
	//! Offset for table index conversion
	static constexpr idx_t CANONICAL_TABLE_INDEX_OFFSET = 10000000000000;

	//! For batching allocations
	ArenaAllocator &allocator;

	//! Map from original table index to column index map
	arena_unordered_map<TableIndex, PlanSignatureColumnIndexMap> table_index_map;

	//! Temporary map from original table index to canonical table index (and reverse)
	arena_unordered_map<TableIndex, TableIndex> to_canonical_table_index;
	arena_unordered_map<TableIndex, TableIndex> restore_original_table_index;
	//! Temporary map from canonical table filter index to original table filter index
	arena_unordered_map<ProjectionIndex, ProjectionIndex> restore_original_table_filter_index;
	//! Temporary vector to store table indices
	vector<TableIndex> table_indices;
	//! Temporary vector to store projection maps
	vector<vector<ProjectionIndex>> projection_maps;

	//! Utility to temporarily store column ids, projection_ids, table indices, expression info and children
	OrdinalityType source_ordinality = OrdinalityType::WITHOUT_ORDINALITY;
	vector<ColumnIndex> column_ids;
	vector<column_t> chunk_column_ids;
	vector<ProjectionIndex> projection_ids;
	vector<pair<string, optional_idx>> expression_info;
	vector<unique_ptr<LogicalOperator>> children;
};

class PlanSignatureCreateState;

class PlanSignature {
private:
	PlanSignature(const MemoryStream &stream_p, idx_t offset_p, idx_t length_p,
	              vector<reference<const PlanSignature>> &&child_signatures_p, idx_t operator_count_p)
	    : stream(stream_p), offset(offset_p), length(length_p),
	      signature_hash(ComputeHash(stream_p, offset_p, length_p, child_signatures_p)),
	      child_signatures(std::move(child_signatures_p)), operator_count(operator_count_p) {
	}

public:
	static optional_ptr<const PlanSignature> Create(PlanSignatureCreateState &state, LogicalOperator &op,
	                                                vector<reference<const PlanSignature>> &&child_signatures,
	                                                const vector<vector<ColumnBinding>> &positional_inputs = {});

	PlanSignature(PlanSignature &&) = default;
	PlanSignature(const PlanSignature &) = delete;

	idx_t OperatorCount() const {
		return operator_count;
	}

	hash_t HashSignature() const {
		return signature_hash;
	}

	bool Equals(const PlanSignature &other) const {
		D_ASSERT(RefersToSameObject(stream, other.stream));
		if (RefersToSameObject(*this, other)) {
			return true;
		}
		if (this->GetSignature() != other.GetSignature()) {
			return false;
		}
		if (this->child_signatures.size() != other.child_signatures.size()) {
			return false;
		}
		// Children are interned before their parents, so their identities prove exact subtree equality.
		for (idx_t child_idx = 0; child_idx < this->child_signatures.size(); ++child_idx) {
			if (!RefersToSameObject(this->child_signatures[child_idx].get(), other.child_signatures[child_idx].get())) {
				return false;
			}
		}
		return true;
	}

private:
	static hash_t ComputeHash(const MemoryStream &stream, idx_t offset, idx_t length,
	                          const vector<reference<const PlanSignature>> &children) {
		auto result = Hash(stream.GetData() + offset, length);
		for (auto &child : children) {
			result = Hash(CombineHash(result, child.get().HashSignature()));
		}
		return result;
	}

	String GetSignature() const {
		return String::Reference(char_ptr_cast(stream.GetData() + offset), NumericCast<uint32_t>(length));
	}

	static bool OperatorIsSupported(LogicalOperator &op) {
		if (!op.SupportSerialization()) {
			return false;
		}
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		case LogicalOperatorType::LOGICAL_WINDOW:
		case LogicalOperatorType::LOGICAL_UNNEST:
		case LogicalOperatorType::LOGICAL_LIMIT:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_TOP_N:
		case LogicalOperatorType::LOGICAL_PIVOT:
		case LogicalOperatorType::LOGICAL_EXPRESSION_GET:
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		case LogicalOperatorType::LOGICAL_POSITIONAL_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
			return true;
		case LogicalOperatorType::LOGICAL_GET: {
			auto &get = op.Cast<LogicalGet>();
			// A function's arguments do not describe hidden state or volatile work performed by its scan.
			// Only share scans that explicitly promise repeatable results, or scan an ordinary table.
			if (ClassifyLogicalOperatorRepeatability(get) != LogicalOperatorRepeatability::REPEATABLE) {
				return false;
			}
			if (get.bind_data && !get.bind_data->IsIdentifiedByCall() && !get.function.HasSerializationCallbacks() &&
			    get.parameters.empty()) {
				// Without serialization callbacks, the serialized form carries only the call parameters
				// (see LogicalGet::Serialize). A scan without positional parameters - e.g., one created through
				// an attached catalog - keeps its identity solely in the bind data, and its options do not
				// identify what it reads, so equal serialized bytes cannot prove that two scans read the same
				// table.
				return false;
			}
			return true;
		}
		case LogicalOperatorType::LOGICAL_CHUNK_GET:
			// Avoid serializing massive amounts of data (this is here because of the "Test TPCH arrow roundtrip" test)
			return op.Cast<LogicalColumnDataGet>().collection->Count() < 1000;
		default:
			// Unsupported:
			// - case LogicalOperatorType::LOGICAL_COPY_TO_FILE:
			// - case LogicalOperatorType::LOGICAL_SAMPLE:
			// - case LogicalOperatorType::LOGICAL_COPY_DATABASE:
			// - case LogicalOperatorType::LOGICAL_DELIM_GET:
			// - case LogicalOperatorType::LOGICAL_EMPTY_RESULT:
			// - case LogicalOperatorType::LOGICAL_CTE_REF:
			// - case LogicalOperatorType::LOGICAL_JOIN:
			// - case LogicalOperatorType::LOGICAL_DELIM_JOIN:
			// - case LogicalOperatorType::LOGICAL_DEPENDENT_JOIN:
			// - case LogicalOperatorType::LOGICAL_RECURSIVE_CTE:
			// - case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
			// - case LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR
			return false;
		}
	}

private:
	const MemoryStream &stream;
	const idx_t offset;
	const idx_t length;

	const hash_t signature_hash;

	vector<reference<const PlanSignature>> child_signatures;
	const idx_t operator_count;
};

struct PlanSignatureHash {
	std::size_t operator()(const PlanSignature &k) const {
		return k.HashSignature();
	}
};

struct PlanSignatureEquality {
	bool operator()(const PlanSignature &a, const PlanSignature &b) const {
		return a.Equals(b);
	}
};

class PlanSignatureCreateState {
public:
	explicit PlanSignatureCreateState(ClientContext &context)
	    : stream(DEFAULT_BLOCK_ALLOC_SIZE), serializer(stream), allocator(BufferAllocator::Get(context)),
	      table_index_map(allocator) {
	}

private:
	//! For serializing operators to a binary string
	MemoryStream stream;
	BinarySerializer serializer;

public:
	//! For batching allocations together
	ArenaAllocator allocator;

	//! Manages mappings
	PlanSignatureTableIndexMap table_index_map;

private:
	friend class PlanSignature;

	const PlanSignature &Intern(PlanSignature signature) {
		auto entry = signatures.find(signature);
		if (entry != signatures.end()) {
			return entry->first.get();
		}
		auto owned = allocator.MakePtr<PlanSignature>(std::move(signature));
		auto &result = *owned;
		signatures.emplace(result, std::move(owned));
		return result;
	}

private:
	//! Own canonical signatures for this discovery pass; parent signatures borrow their children.
	unordered_map<reference<const PlanSignature>, arena_ptr<PlanSignature>, PlanSignatureHash, PlanSignatureEquality>
	    signatures;
};

optional_ptr<const PlanSignature> PlanSignature::Create(PlanSignatureCreateState &state, LogicalOperator &op,
                                                        vector<reference<const PlanSignature>> &&child_signatures,
                                                        const vector<vector<ColumnBinding>> &positional_inputs) {
	if (!OperatorIsSupported(op)) {
		return nullptr;
	}

	auto can_materialize = state.table_index_map.Convert<ConversionType::TO_CANONICAL>(op);

	// Serialize canonical representation of operator
	const auto offset = state.stream.GetPosition();
	state.serializer.Begin();
	state.serializer.WriteProperty(100, "positional_inputs", positional_inputs);
	state.serializer.End();
	state.serializer.Begin();
	try { // Operators will throw if they cannot serialize, so we need to try/catch here
		op.Serialize(state.serializer);
	} catch (std::exception &) {
		can_materialize = false;
	}
	state.serializer.End();
	const auto length = state.stream.GetPosition() - offset;

	// Convert back from canonical
	state.table_index_map.Convert<ConversionType::RESTORE_ORIGINAL>(op);

	if (!can_materialize) {
		return nullptr; // Cannot materialize, no point in adding it
	}

	// Collect some statistics so we can select a good candidate later
	idx_t operator_count = 1;
	for (auto &child_signature : child_signatures) {
		D_ASSERT(RefersToSameObject(state.stream, child_signature.get().stream));
		operator_count += child_signature.get().OperatorCount();
	}
	return state.Intern(PlanSignature(state.stream, offset, length, std::move(child_signatures), operator_count));
}

struct Subplan {
	reference<unique_ptr<LogicalOperator>> op;
	arena_vector<ColumnBinding> canonical_bindings;
};

struct SubplanInfo {
	SubplanInfo(ArenaAllocator &allocator, unique_ptr<LogicalOperator> &op,
	            arena_vector<idx_t> &&canonical_table_indices_p)
	    : canonical_table_indices(std::move(canonical_table_indices_p)), subplans(allocator),
	      lowest_common_ancestor(op) {
	}
	arena_vector<idx_t> canonical_table_indices;
	arena_vector<Subplan> subplans;
	reference<unique_ptr<LogicalOperator>> lowest_common_ancestor;
};

using subplan_map_t =
    unordered_map<reference<const PlanSignature>, SubplanInfo, PlanSignatureHash, PlanSignatureEquality>;

//! Append generated CTEs in extraction order at each original lowest common ancestor.
class CommonSubplanCTEPlacement {
public:
	void Insert(unique_ptr<LogicalOperator> &ancestor, Identifier name, TableIndex index, idx_t column_count,
	            unique_ptr<LogicalOperator> producer) {
		auto entry = insertion_points.emplace(ancestor, ancestor).first;
		auto &consumer = entry->second.get();
		auto cte = make_uniq<LogicalMaterializedCTE>(std::move(name), index, column_count, std::move(producer),
		                                             std::move(consumer), CTEMaterialize::CTE_MATERIALIZE_DEFAULT);
		auto &result = *cte;
		consumer = std::move(cte);
		entry->second = result.children[1];
	}

private:
	//! Earlier CTEs must enclose later ones to preserve pipeline dependencies. The original ancestor slots
	//! identify insertion sites; their consumer tails move into the newly appended CTEs.
	//! Subplans are extracted smallest first, so a site's extractions finish before an enclosing subplan can remove it.
	reference_map_t<unique_ptr<LogicalOperator>, reference<unique_ptr<LogicalOperator>>> insertion_points;
};

//! Rewrite a consumer scope without revisiting the producers already finalized by this extraction.
class CommonSubplanBindingRewriter : public ColumnBindingReplacer {
public:
	CommonSubplanBindingRewriter(const BindingReplacementGraph &replacements, TableIndex first_cte_index_p)
	    : ColumnBindingReplacer(replacements), first_cte_index(first_cte_index_p) {
	}

	void VisitOperator(LogicalOperator &op) override {
		if (op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE &&
		    op.Cast<LogicalMaterializedCTE>().table_index >= first_cte_index) {
			VisitOperator(*op.children[1]);
			VisitOperatorBindings(op);
			return;
		}
		ColumnBindingReplacer::VisitOperator(op);
	}

private:
	TableIndex first_cte_index;
};

//===--------------------------------------------------------------------===//
// CommonSubplanFinder
//===--------------------------------------------------------------------===//
class CommonSubplanFinder {
public:
	explicit CommonSubplanFinder(ClientContext &context_p) : context(context_p), state(context_p) {
	}

private:
	struct OperatorInfo {
		OperatorInfo(unique_ptr<LogicalOperator> &parent_p, const idx_t &depth_p) : parent(parent_p), depth(depth_p) {
		}

		unique_ptr<LogicalOperator> &parent;
		const idx_t depth;
		optional_ptr<const PlanSignature> signature;
	};

	struct StackNode {
		explicit StackNode(unique_ptr<LogicalOperator> &op_p) : op(op_p), child_index(0) {
		}

		bool HasMoreChildren() const {
			return child_index < op->children.size();
		}

		unique_ptr<LogicalOperator> &GetNextChild() {
			D_ASSERT(child_index < op->children.size());
			return op->children[child_index++];
		};

		unique_ptr<LogicalOperator> &op;
		idx_t child_index;
	};

	struct SubplanStats {
		idx_t base_table_count = 0;
		idx_t max_base_table_cardinality = 0;
		bool ends_in_aggregate_or_distinct = false;
	};

	using subplan_stats_map_t = reference_map_t<const LogicalOperator, SubplanStats>;

	struct SubplanBindings {
		struct ExpressionSource {
			ExpressionSource(LogicalOperator &op, const vector<unique_ptr<Expression>> &expressions,
			                 SubplanBindings input)
			    : op(op), expressions(expressions), input(make_uniq<SubplanBindings>(std::move(input))) {
			}

			LogicalOperator &op;
			const vector<unique_ptr<Expression>> &expressions;
			unique_ptr<SubplanBindings> input;
		};

		column_binding_map_t<ColumnBinding> bindings;
		unordered_map<TableIndex, optional_ptr<LogicalGet>> scans;
		unordered_map<TableIndex, unique_ptr<ExpressionSource>> expression_sources;

		bool Contains(const ColumnBinding &binding) const {
			auto scan = scans.find(binding.table_index);
			if (bindings.find(binding) != bindings.end() || (scan != scans.end() && scan->second)) {
				return true;
			}
			auto expression_source = expression_sources.find(binding.table_index);
			if (expression_source == expression_sources.end() || !expression_source->second) {
				return false;
			}
			auto &source = *expression_source->second;
			bool available = true;
			ExpressionIterator::VisitExpression<BoundColumnRefExpression>(
			    *source.expressions[binding.column_index],
			    [&](const BoundColumnRefExpression &ref) { available &= source.input->Contains(ref.Binding()); });
			return available;
		}

		ColumnBinding Expose(const ColumnBinding &binding) {
			auto entry = bindings.find(binding);
			if (entry != bindings.end()) {
				return entry->second;
			}
			ColumnBinding result;
			auto scan_entry = scans.find(binding.table_index);
			if (scan_entry != scans.end() && scan_entry->second) {
				auto &scan = *scan_entry->second;
				// Appending columns preserves existing filter and expression bindings.
				auto column_index = scan.TryGetProjectionIndex(binding.column_index.GetIndex());
				if (!column_index.IsValid()) {
					column_index = scan.AddColumnId(binding.column_index.GetIndex());
				}
				// Scan projections prune columns; they cannot reorder a full-width scan.
				scan.projection_ids.clear();
				result = ColumnBinding(scan.table_index, column_index);
			} else {
				auto &source = *expression_sources.at(binding.table_index);
				auto expression = source.expressions[binding.column_index]->Copy();
				expression = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
				    std::move(expression), [&](const BoundColumnRefExpression &ref) {
					    return ref.WithBinding(source.input->Expose(ref.Binding()));
				    });
				result = ColumnBinding(GetExpressionOutputTableIndex(source.op),
				                       ProjectionIndex(source.op.expressions.size()));
				source.op.expressions.push_back(std::move(expression));
			}
			bindings.emplace(binding, result);
			return result;
		}
	};

public:
	struct SiblingProgress {
		SiblingProgress(ArenaAllocator &allocator, optional_ptr<const vector<ColumnBinding>> expected)
		    : stack(allocator), expected_producer(expected) {
		}
		arena_vector<StackNode> stack;
		optional_ptr<const vector<ColumnBinding>> expected_producer;
		idx_t checked = 0;
		idx_t normalized = 0;
		vector<vector<ColumnBinding>> layouts;
		idx_t primary = 0;
		bool first = true;
		bool collected = false;
		idx_t sibling = 1;
		bool reordered = false;
		vector<ColumnBinding> producer;
		vector<ColumnBinding> consumer;
		column_binding_map_t<idx_t> available;
		vector<idx_t> slots;
	};

	ArenaAllocator &GetAllocator() {
		return state.allocator;
	}

	struct SiblingSelection {
		using OutputKey = vector<pair<idx_t, idx_t>>;
		reference_map_t<const PlanSignature, map<OutputKey, idx_t>> classes;
		vector<vector<idx_t>> groups;
		struct Eligibility {
			idx_t first_input;
			bool spans_inputs;
			bool qualified;

			bool Eligible() const {
				return spans_inputs && qualified;
			}
		};
		vector<Eligibility> eligibility;
		idx_t position = 0;
		idx_t best = 0;
		idx_t savings = 0;
		idx_t repeated = 0;
		idx_t ranking = 0;
		idx_t ranked_best = 0;
		double saved_work = 0;
		OutputKey key;
	};

	bool SelectSiblings(unique_ptr<LogicalOperator> &root, SiblingProgress &progress, SiblingSelection &selection,
	                    SiblingOutputMatcher::Group &result, const std::function<bool()> &checkpoint,
	                    const SiblingOutputMatcher::EstimateWork &estimate,
	                    const SiblingOutputMatcher::DescribeMember &describe) {
		if (!progress.collected) {
			if (!CollectCommonSubplans(root, nullptr, progress.stack, checkpoint)) {
				return false;
			}
			progress.collected = true;
		}
		for (; selection.position < root->children.size(); selection.position++) {
			auto &child = root->children[selection.position];
			const auto signature = operator_infos.at(child).signature;
			if (selection.position == progress.layouts.size()) {
				if (!checkpoint()) {
					return false;
				}
				context.FastInterruptCheck();
				if (!signature || child->types.empty()) {
					progress.layouts.emplace_back();
					continue;
				}
				progress.layouts.push_back(child->GetColumnBindings());
				if (progress.layouts.back().size() != child->types.size()) {
					result.members.clear();
					return true;
				}
			}
			// Expandable projections can have the same row signature but different output multisets.
			auto &key = selection.key;
			const auto &bindings = progress.layouts.back();
			while (key.size() < bindings.size()) {
				if (!checkpoint()) {
					return false;
				}
				const auto binding = GetCanonicalBinding(bindings[key.size()]);
				key.emplace_back(binding.table_index.index, binding.column_index.GetIndex());
			}
			std::sort(key.begin(), key.end());
			auto &classes = selection.classes[*signature];
			const auto entry = classes.emplace(std::move(key), selection.groups.size());
			const auto member =
			    describe ? describe(selection.position) : SiblingOutputMatcher::Member {selection.position, true};
			if (entry.second) {
				selection.groups.emplace_back();
				selection.eligibility.push_back({member.input, false, false});
			}
			const auto index = entry.first->second;
			auto &group = selection.groups[index];
			auto &eligibility = selection.eligibility[index];
			const bool was_eligible = eligibility.Eligible();
			group.push_back(selection.position);
			key.clear();
			eligibility.spans_inputs |= member.input != eligibility.first_input;
			eligibility.qualified |= member.qualifies;
			if (!eligibility.Eligible()) {
				continue;
			}
			selection.repeated += !was_eligible;
			// Keep a structural fallback for groups without comparable estimates.
			const auto savings = (group.size() - 1) * signature->OperatorCount();
			if (savings > selection.savings || (savings == selection.savings && index < selection.best)) {
				selection.best = index;
				selection.savings = savings;
			}
		}
		if (estimate && selection.repeated > 1) {
			for (; selection.ranking < selection.groups.size(); selection.ranking++) {
				auto &group = selection.groups[selection.ranking];
				if (!selection.eligibility[selection.ranking].Eligible()) {
					if (!checkpoint()) {
						return false;
					}
					continue;
				}
				optional<double> work;
				if (!estimate(group.front(), work)) {
					return false;
				}
				if (!work) {
					break;
				}
				const auto saved = (group.size() - 1) * *work;
				if (saved > selection.saved_work) {
					selection.saved_work = saved;
					selection.ranked_best = selection.ranking;
				}
			}
			if (selection.ranking == selection.groups.size()) {
				selection.best = selection.ranked_best;
				result.saved_work = selection.saved_work;
			}
		}
		if (selection.savings) {
			result.members = std::move(selection.groups[selection.best]);
		}
		return true;
	}

	optional<vector<idx_t>> MatchSiblingOutputs(unique_ptr<LogicalOperator> &root, SiblingProgress &progress,
	                                            const std::function<bool()> &checkpoint) {
		if (progress.sibling >= root->children.size()) {
			return vector<idx_t>();
		}
		auto &left = root->children[progress.primary];
		auto &right = root->children[progress.sibling];
		const auto count = left->types.size();
		const auto expected = progress.expected_producer;
		if (!count || count != right->types.size() || (expected && expected->size() != count)) {
			return vector<idx_t>();
		}
		while (progress.checked < count) {
			if (!checkpoint()) {
				return nullopt;
			}
			context.FastInterruptCheck();
			const auto i = progress.checked++;
			if (!left->types[i].EqualsIncludingCollation(right->types[i])) {
				return vector<idx_t>();
			}
		}
		if (progress.consumer.empty()) {
			if (!progress.collected && !CollectCommonSubplans(root, nullptr, progress.stack, checkpoint)) {
				return nullopt;
			}
			progress.collected = true;
			auto lhs = operator_infos.at(left).signature;
			auto rhs = operator_infos.at(right).signature;
			if (!lhs || !rhs || !RefersToSameObject(*lhs, *rhs)) {
				return vector<idx_t>();
			}
			if (progress.first) {
				progress.producer = progress.layouts.empty() ? left->GetColumnBindings()
				                                             : std::move(progress.layouts[progress.primary]);
				context.InterruptCheck();
			}
			progress.consumer =
			    progress.layouts.empty() ? right->GetColumnBindings() : std::move(progress.layouts[progress.sibling]);
			context.InterruptCheck();
			if (progress.producer.size() != count || progress.consumer.size() != count) {
				return vector<idx_t>();
			}
			progress.slots.reserve(count);
		}
		auto &slots = progress.slots;
		// Same-order outputs need no reverse map, including repeated bindings.
		while (!progress.reordered && progress.normalized < count) {
			if (!checkpoint()) {
				return nullopt;
			}
			context.FastInterruptCheck();
			const auto i = progress.normalized++;
			auto &producer = progress.producer[i];
			auto &consumer = progress.consumer[i];
			if (progress.first && expected && producer != (*expected)[i]) {
				return vector<idx_t>();
			}
			if (progress.first) {
				producer = GetCanonicalBinding(producer);
			}
			consumer = GetCanonicalBinding(consumer);
			if (producer != consumer) {
				progress.reordered = true;
				slots.clear();
				break;
			}
			slots.push_back(i);
		}
		auto &available = progress.available;
		if (slots.empty()) {
			while (available.size() < count) {
				if (!checkpoint()) {
					return nullopt;
				}
				context.FastInterruptCheck();
				const auto i = available.size();
				auto &binding = progress.producer[i];
				if (progress.first && i >= progress.normalized) {
					if (expected && binding != (*expected)[i]) {
						return vector<idx_t>();
					}
					binding = GetCanonicalBinding(binding);
				}
				if (!available.emplace(binding, i).second) {
					return vector<idx_t>();
				}
			}
		}
		while (slots.size() < count) {
			if (!checkpoint()) {
				return nullopt;
			}
			context.FastInterruptCheck();
			const auto i = slots.size();
			auto binding = progress.consumer[i];
			if (i >= progress.normalized) {
				binding = GetCanonicalBinding(binding);
			}
			auto match = available.find(binding);
			if (match == available.end() || !right->types[i].EqualsIncludingCollation(left->types[match->second])) {
				return vector<idx_t>();
			}
			slots.push_back(match->second);
			available.erase(match);
		}
		return std::move(slots);
	}

	unordered_set<TableIndex> SharedAggregateBindings(unique_ptr<LogicalOperator> &root,
	                                                  const std::function<bool()> &checkpoint) {
		arena_vector<StackNode> stack(state.allocator);
		if (!CollectCommonSubplans(root, nullptr, stack, checkpoint, true)) {
			return {};
		}
		unordered_set<TableIndex> bindings;
		for (auto &entry : subplans) {
			auto &info = entry.second;
			if (info.subplans.size() < 2) {
				continue;
			}
			for (auto &member : info.subplans) {
				auto current = member.op;
				bindings.insert(current.get()->Cast<LogicalAggregate>().aggregate_index);
				while (!RefersToSameObject(current, info.lowest_common_ancestor)) {
					if (!checkpoint()) {
						return {};
					}
					if (current.get()->type == LogicalOperatorType::LOGICAL_PROJECTION) {
						bindings.insert(current.get()->Cast<LogicalProjection>().table_index);
					}
					current = operator_infos.at(current).parent;
				}
			}
		}
		return bindings;
	}

	void FindCommonSubplans(reference<unique_ptr<LogicalOperator>> root) {
		// Filtering does not change the tree. Discard its statistics before CTE extraction starts.
		subplan_stats_map_t subplan_stats;
		arena_vector<StackNode> stack(state.allocator);
		CollectCommonSubplans(root, &subplan_stats, stack, []() { return true; });
		FilterSubplans(subplan_stats);
	}

private:
	struct PendingSignature {
		PendingSignature(ArenaAllocator &allocator, const PlanSignature &signature_p)
		    : signature(signature_p), tables(allocator) {
		}
		const PlanSignature &signature;
		arena_vector<idx_t> tables;
		optional_ptr<SubplanInfo> existing;
		optional<TableIndex> output;
		idx_t original_count = 0;
		idx_t position = 0;
		hash_t hash = 0;
		unordered_map<hash_t, idx_t> first_unused;
		idx_t candidate = 0;
		unordered_set<idx_t> used;
		unique_ptr<Expression> expression;
	};

	void BeginSignature(unique_ptr<LogicalOperator> &op, const PlanSignature &signature, bool expandable) {
		pending.emplace(state.allocator, signature);
		auto &entry = *pending;
		auto tables = op->GetTableIndex();
		auto it = subplans.find(signature);
		if (it == subplans.end()) {
			for (auto &table : tables) {
				const auto index = to_canonical_table_index.size();
				entry.tables.push_back(index);
				D_ASSERT(to_canonical_table_index.find(table) == to_canonical_table_index.end());
				to_canonical_table_index.emplace(table, index);
			}
		} else {
			entry.existing = &it->second;
			D_ASSERT(tables.size() == entry.existing->canonical_table_indices.size());
			for (idx_t i = 0; i < tables.size(); i++) {
				to_canonical_table_index.emplace(tables[i], entry.existing->canonical_table_indices[i]);
			}
		}
		if (expandable) {
			entry.output = GetExpressionOutputTableIndex(*op);
			entry.original_count = canonical_expressions[to_canonical_table_index.at(*entry.output)].expressions.size();
		}
	}

	void FinishSignature(unique_ptr<LogicalOperator> &op, bool collect_occurrences, bool grouped_inputs) {
		auto &entry = *pending;
		auto info = entry.existing;
		if (!info) {
			auto inserted =
			    subplans.emplace(entry.signature, SubplanInfo(state.allocator, op, std::move(entry.tables)));
			info = &inserted.first->second;
		}
		// Ungrouped signatures can omit expandable aggregate outputs.
		if (collect_occurrences || (grouped_inputs && op->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY &&
		                            !op->Cast<LogicalAggregate>().groups.empty())) {
			info->subplans.push_back(
			    {op, collect_occurrences ? GetCanonicalBindings(*op) : arena_vector<ColumnBinding>(state.allocator)});
			if (entry.existing) {
				info->lowest_common_ancestor = LowestCommonAncestor(info->lowest_common_ancestor, op);
			}
		}
		pending.reset();
	}

	bool CollectCommonSubplans(reference<unique_ptr<LogicalOperator>> root,
	                           optional_ptr<subplan_stats_map_t> subplan_stats, arena_vector<StackNode> &stack,
	                           const std::function<bool()> &checkpoint, bool grouped_inputs = false) {
		// Find first operator with more than 1 child
		while (root.get()->children.size() == 1) {
			root = root.get()->children[0];
		}

		// Recurse through query plan using stack-based recursion
		if (stack.empty()) {
			stack.emplace_back(root);
			operator_infos.emplace(root, OperatorInfo(root, 0));
		}

		while (!stack.empty()) {
			if (pending) {
				auto &op = stack.back().op;
				if (pending->output && !RegisterExpressionBindings(op, checkpoint)) {
					return false;
				}
				FinishSignature(op, subplan_stats != nullptr, grouped_inputs);
				stack.pop_back();
				continue;
			}
			if (!checkpoint()) {
				return false;
			}
			context.InterruptCheck();
			auto &current = stack.back();

			// Depth-first
			if (current.HasMoreChildren()) {
				auto &child = current.GetNextChild();
				operator_infos.emplace(child, OperatorInfo(current.op, stack.size()));
				stack.emplace_back(child);
				continue;
			}

			if (subplan_stats) {
				subplan_stats->emplace(
				    *current.op,
				    GetSubplanStats(*current.op, [&](const LogicalOperator &child) -> const SubplanStats & {
					    return subplan_stats->at(child);
				    }));
			}

			if (!RefersToSameObject(current.op, root.get())) {
				auto &signature = operator_infos.at(current.op).signature;
				bool expandable = false;
				signature = CreatePlanSignature(current.op, expandable);
				if (signature) {
					BeginSignature(current.op, *signature, expandable);
					continue;
				}
			}

			// Done with current
			stack.pop_back();
		}
		return true;
	}

	void FilterSubplans(const subplan_stats_map_t &subplan_stats) {
		// Filter out redundant or ineligible subplans before returning
		vector<subplan_map_t::key_type> to_remove;
		for (auto &entry : subplans) {
			auto &signature = entry.first.get();
			auto &subplan_info = entry.second;
			if (signature.OperatorCount() == 1) {
				to_remove.push_back(signature); // Just one operator in this subplan
				continue;
			}

			if (subplan_info.subplans.size() == 1) {
				to_remove.push_back(signature); // No other identical subplan
				continue;
			}

			D_ASSERT(operator_infos.find(subplan_info.subplans[0].op) != operator_infos.end());
			auto &parent_op = operator_infos.find(subplan_info.subplans[0].op)->second.parent;
			D_ASSERT(operator_infos.find(parent_op) != operator_infos.end());
			auto &parent_signature = operator_infos.find(parent_op)->second.signature;
			if (parent_signature) {
				auto parent_it = subplans.find(*parent_signature);
				if (parent_it != subplans.end()) {
					const auto subplan_count = subplan_info.subplans.size() * signature.OperatorCount();
					const auto parent_subplan_count = parent_it->second.subplans.size();
					const auto parent_count = parent_subplan_count * parent_signature->OperatorCount();
					if (parent_subplan_count != 1 && parent_count >= subplan_count &&
					    ShouldMaterialize(parent_it->second, subplan_stats)) {
						to_remove.push_back(signature); // Parent is better, this one is redundant
						continue;
					}
				}
			}

			// We can bail on a subplan for various reasons (some of which could potentially be fixed)
			bool bail = false;

			for (auto &subplan : subplan_info.subplans) {
				column_binding_set_t subplan_bindings;
				for (auto &cb : subplan.canonical_bindings) {
					if (subplan_bindings.find(cb) != subplan_bindings.end()) {
						bail =
						    true; // Subplan contains duplicate column bindings, i.e., another nested duplicate subplan
						break;
					}
					subplan_bindings.insert(cb);
				}
				if (bail) {
					break;
				}
			}

			if (bail || !SelectPrimarySubplan(subplan_info)) {
				to_remove.push_back(signature);
				continue;
			}
		}

		// Only remove them all at the end so the logic above doesn't get affected
		for (auto &signature : to_remove) {
			subplans.erase(signature);
		}
	}

public:
	void ConvertSubplansToCTEs(Optimizer &optimizer, unique_ptr<LogicalOperator> &op) {
		const auto sorted_subplans = GetSortedSubplans();
		CommonSubplanCTEPlacement placement;
		BindingReplacementGraph pending_replacements;
		TableIndex first_cte_index;
		idx_t index = 1;
		for (auto &entry : sorted_subplans) {
			auto &subplan_info = entry.get().second;
			if (!ShouldMaterialize(subplan_info)) {
				continue; // No longer worth materializing due to other materializations
			}
			if (!SelectPrimarySubplan(subplan_info)) {
				continue; // Nested subplans were replaced by CTE refs that no longer expose the required bindings
			}

			const auto cte_index = optimizer.binder.GenerateTableIndex();
			const auto cte_name = StringUtil::Format("__common_subplan_%llu", index++);
			if (!first_cte_index.IsValid()) {
				first_cte_index = cte_index;
			}
			const auto &primary_subplan = subplan_info.subplans[0];

			vector<vector<ColumnBinding>> old_bindings(subplan_info.subplans.size());
			vector<vector<LogicalType>> old_types(subplan_info.subplans.size());
			arena_vector<ColumnBinding> required_canonical_bindings(state.allocator);
			column_binding_set_t required_canonical_binding_set;
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				auto &subplan = subplan_info.subplans[subplan_idx];
				// Earlier extractions can introduce new CTE readers within this subplan.
				subplan.op.get()->ResolveOperatorTypes();
				old_bindings[subplan_idx] = subplan.op.get()->GetColumnBindings();
				old_types[subplan_idx] = subplan.op.get()->types;
				for (auto &cb : subplan.canonical_bindings) {
					if (required_canonical_binding_set.find(cb) != required_canonical_binding_set.end()) {
						continue;
					}
					required_canonical_binding_set.insert(cb);
					required_canonical_bindings.push_back(cb);
				}
			}

			auto available_bindings = GetAvailableBindings(*primary_subplan.op.get());
			vector<ColumnBinding> materialized_output_bindings;
			materialized_output_bindings.reserve(required_canonical_bindings.size());
			column_binding_map_t<idx_t> cte_binding_index;
			for (idx_t i = 0; i < required_canonical_bindings.size(); i++) {
				auto &cb = required_canonical_bindings[i];
				cte_binding_index.emplace(cb, i);
				materialized_output_bindings.push_back(available_bindings.Expose(cb));
			}
			ClearProjectionMaps(*primary_subplan.op.get());
			primary_subplan.op.get()->ResolveOperatorTypes();

			const auto materialized_bindings = primary_subplan.op.get()->GetColumnBindings();
			column_binding_map_t<idx_t> materialized_binding_index;
			for (idx_t i = 0; i < materialized_bindings.size(); i++) {
				materialized_binding_index.emplace(materialized_bindings[i], i);
			}
			vector<LogicalType> types;
			for (auto &binding : materialized_output_bindings) {
				types.push_back(primary_subplan.op.get()->types[materialized_binding_index.at(binding)]);
			}

			// Get names
			vector<Identifier> col_names;
			for (idx_t i = 0; i < types.size(); i++) {
				col_names.emplace_back(StringUtil::Format("%s_col_%llu", cte_name, i + 1));
			}
			vector<vector<idx_t>> cte_column_indexes(subplan_info.subplans.size());
			vector<bool> needs_projection(subplan_info.subplans.size(), false);
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				const auto &subplan = subplan_info.subplans[subplan_idx];
				const auto &canonical_bindings = subplan.canonical_bindings;
				cte_column_indexes[subplan_idx].reserve(canonical_bindings.size());
				needs_projection[subplan_idx] = canonical_bindings.size() != types.size();
				for (idx_t i = 0; i < canonical_bindings.size(); i++) {
					const auto &cb = canonical_bindings[i];
					const auto entry = cte_binding_index.find(cb);
					D_ASSERT(entry != cte_binding_index.end()); // guaranteed by FilterSubplans
					const auto cte_col_idx = entry->second;
					// Types must match: same canonical binding = same base column = same type
					D_ASSERT(old_types[subplan_idx][i] == types[cte_col_idx]);
					cte_column_indexes[subplan_idx].push_back(cte_col_idx);
					needs_projection[subplan_idx] = needs_projection[subplan_idx] || cte_col_idx != i;
				}
			}

			// Create CTE refs and figure out column binding replacements
			vector<unique_ptr<LogicalOperator>> cte_refs;
			BindingReplacementGraph replacements;
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				const auto &subplan = subplan_info.subplans[subplan_idx];
				const auto cte_ref_index = optimizer.binder.GenerateTableIndex();
				cte_refs.emplace_back(make_uniq<LogicalCTERef>(cte_ref_index, cte_index, types, col_names));
				if (subplan.op.get()->has_estimated_cardinality) {
					cte_refs.back()->SetEstimatedCardinality(subplan.op.get()->estimated_cardinality);
				}
				auto new_bindings = cte_refs.back()->GetColumnBindings();
				if (needs_projection[subplan_idx]) {
					cte_refs.back() = CommonSubplanOptimizer::ProjectCTERef(
					    optimizer.binder, std::move(cte_refs.back()), cte_column_indexes[subplan_idx]);
					new_bindings = cte_refs.back()->GetColumnBindings();
				}
				D_ASSERT(old_bindings[subplan_idx].size() == new_bindings.size());
				D_ASSERT(subplan.canonical_bindings.size() == new_bindings.size());
				for (idx_t i = 0; i < old_bindings[subplan_idx].size(); i++) {
					replacements.Add(old_bindings[subplan_idx][i], new_bindings[i]);
#ifdef D_ASSERT_IS_ENABLED
					const auto inserted = generated_binding_map.emplace(new_bindings[i], subplan.canonical_bindings[i]);
					D_ASSERT(inserted.second);
#else
					generated_binding_map.emplace(new_bindings[i], subplan.canonical_bindings[i]);
#endif
				}
			}

			// Create the materialized CTE and replace the common subplans with references to it
			const auto materialized_column_count = types.size();
			auto materialized_subplan = std::move(primary_subplan.op.get());
			vector<unique_ptr<Expression>> materialized_select_list;
			for (idx_t i = 0; i < materialized_output_bindings.size(); i++) {
				materialized_select_list.emplace_back(
				    make_uniq<BoundColumnRefExpression>(types[i], materialized_output_bindings[i]));
			}
			auto materialized_projection = make_uniq<LogicalProjection>(optimizer.binder.GenerateTableIndex(),
			                                                            std::move(materialized_select_list));
			materialized_projection->children.emplace_back(std::move(materialized_subplan));
			// Finish this producer using only earlier extractions. Its own output replacements apply to
			// its readers, never to the retained definition. Later extractions cannot occur inside it.
			if (!pending_replacements.Empty()) {
				CommonSubplanBindingRewriter rewriter(pending_replacements, first_cte_index);
				rewriter.VisitOperator(*materialized_projection);
			}
			for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
				const auto &subplan = subplan_info.subplans[subplan_idx];
				subplan.op.get() = std::move(cte_refs[subplan_idx]);
			}
			placement.Insert(subplan_info.lowest_common_ancestor, Identifier(cte_name), cte_index,
			                 materialized_column_count, std::move(materialized_projection));
			pending_replacements.Merge(replacements);
		}
		// Selection reads output bindings and canonical expressions, which do not require rewriting
		// the remaining consumer expressions after every extraction.
		if (!pending_replacements.Empty()) {
			CommonSubplanBindingRewriter rewriter(pending_replacements, first_cte_index);
			rewriter.VisitOperator(*op);
		}
	}

private:
	bool CanExpandExpressionOutputs(const LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_PROJECTION:
			break;
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY: {
			auto &aggregate = op.Cast<LogicalAggregate>();
			if (!aggregate.groups.empty() || !aggregate.grouping_sets.empty() ||
			    !aggregate.grouping_functions.empty()) {
				return false;
			}
			for (const auto &expression : aggregate.expressions) {
				if (!CanCombineAggregateState(expression->Cast<BoundAggregateExpression>())) {
					return false;
				}
			}
			break;
		}
		default:
			return false;
		}
		for (const auto &expression : op.expressions) {
			if (!CanShareSubplanExpression(*expression)) {
				return false;
			}
		}
		unordered_map<TableIndex, TableIndex> input_tables;
		for (const auto &binding : GetExpandedColumnBindings(*op.children[0])) {
			const auto canonical_table_index = to_canonical_table_index.at(binding.table_index);
			auto entry = input_tables.emplace(canonical_table_index, binding.table_index);
			if (!entry.second && entry.first->second != binding.table_index) {
				// Expression matching must distinguish repeated occurrences of the same input.
				return false;
			}
		}
		return true;
	}

	bool RegisterExpressionBindings(unique_ptr<LogicalOperator> &op, const std::function<bool()> &checkpoint) {
		auto &entry = *pending;
		const auto output = *entry.output;
		auto &canonical = canonical_expressions.at(to_canonical_table_index.at(output));
		auto &expressions = canonical.expressions;
		while (entry.position < op->expressions.size()) {
			if (!entry.expression) {
				if (!checkpoint()) {
					return false;
				}
				context.FastInterruptCheck();
				entry.expression = ExpressionIterator::PreorderReplace<BoundColumnRefExpression>(
				    op->expressions[entry.position]->Copy(), [&](const BoundColumnRefExpression &ref) {
					    return ref.WithBinding(GetCanonicalBinding(ref.Binding()));
				    });
				entry.hash = entry.expression->Hash();
				entry.candidate = entry.first_unused[entry.hash];
			}
			// Hash only narrows the search. Keep canonical slot order for repeated expressions.
			auto &slots = canonical.slots[entry.hash];
			optional_idx matched;
			while (entry.candidate < slots.size() && slots[entry.candidate] < entry.original_count) {
				if (!checkpoint()) {
					return false;
				}
				context.FastInterruptCheck();
				const auto index = slots[entry.candidate];
				if (!entry.used.count(index) && SharedExpressionEquality {}(*entry.expression, *expressions[index])) {
					matched = index;
					break;
				}
				entry.candidate++;
			}
			const auto index = matched.IsValid() ? matched.GetIndex() : expressions.size();
			if (!matched.IsValid()) {
				slots.push_back(index);
				expressions.push_back(std::move(entry.expression));
			} else {
				entry.expression.reset();
				auto &first = entry.first_unused.at(entry.hash);
				if (entry.candidate == first) {
					first++;
				} else {
					entry.used.insert(index);
				}
			}
			state.table_index_map.AddColumnMapping(output, ProjectionIndex(entry.position), ProjectionIndex(index));
			entry.position++;
		}
		return true;
	}

	optional_ptr<const PlanSignature> CreatePlanSignature(unique_ptr<LogicalOperator> &op, bool &expandable) {
		vector<reference<const PlanSignature>> child_signatures;
		for (auto &child : op->children) {
			auto it = operator_infos.find(child);
			D_ASSERT(it != operator_infos.end());
			if (!it->second.signature) {
				return nullptr; // Failed to create signature from one of the children
			}
			child_signatures.emplace_back(*it->second.signature);
		}
		vector<vector<ColumnBinding>> positional_inputs;
		switch (op->type) {
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
		case LogicalOperatorType::LOGICAL_PIVOT:
		case LogicalOperatorType::LOGICAL_GET:
			// These operators consume child values by position rather than by bound expressions.
			for (auto &child : op->children) {
				auto bindings = child->GetColumnBindings();
				for (auto &binding : bindings) {
					context.FastInterruptCheck();
					binding = GetCanonicalBinding(binding);
				}
				positional_inputs.push_back(std::move(bindings));
			}
			break;
		default:
			break;
		}
		expandable = CanExpandExpressionOutputs(*op);
		if (expandable) {
			// Match the row domain separately from the expandable expression outputs.
			auto expressions = std::move(op->expressions);
			auto signature = PlanSignature::Create(state, *op, std::move(child_signatures), positional_inputs);
			op->expressions = std::move(expressions);
			return signature;
		}
		return PlanSignature::Create(state, *op, std::move(child_signatures), positional_inputs);
	}

	arena_vector<ColumnBinding> GetCanonicalBindings(LogicalOperator &op) {
		// Compute the canonical column bindings coming out of this operator for convenience later
		const auto original_bindings = op.GetColumnBindings();
		context.InterruptCheck();
		return GetCanonicalBindings(original_bindings);
	}

	unique_ptr<LogicalOperator> &LowestCommonAncestor(reference<unique_ptr<LogicalOperator>> a,
	                                                  reference<unique_ptr<LogicalOperator>> b) {
		auto a_it = operator_infos.find(a);
		auto b_it = operator_infos.find(b);
		D_ASSERT(a_it != operator_infos.end() && b_it != operator_infos.end());

		// Get parents of a and b until they're at the same depth
		while (a_it->second.depth > b_it->second.depth) {
			a = a_it->second.parent;
			a_it = operator_infos.find(a);
			D_ASSERT(a_it != operator_infos.end());
		}
		while (b_it->second.depth > a_it->second.depth) {
			b = b_it->second.parent;
			b_it = operator_infos.find(b);
			D_ASSERT(b_it != operator_infos.end());
		}

		// Move up one level at a time for both until ancestor is the same
		while (!RefersToSameObject(a, b)) {
			a_it = operator_infos.find(a);
			b_it = operator_infos.find(b);
			D_ASSERT(a_it != operator_infos.end() && b_it != operator_infos.end());
			a = a_it->second.parent;
			b = b_it->second.parent;
		}

		return a.get();
	}

	ColumnBinding GetCanonicalBinding(const ColumnBinding &binding) {
		auto generated_entry = generated_binding_map.find(binding);
		if (generated_entry != generated_binding_map.end()) {
			return generated_entry->second;
		}
		const auto &table_index_map = state.table_index_map.GetMap();
		const auto canonical_table_index = to_canonical_table_index.at(binding.table_index);
		auto &table_map = table_index_map.at(binding.table_index);
		auto column_index = table_map.Empty<ConversionType::TO_CANONICAL>()
		                        ? binding.column_index
		                        : table_map.Get<ConversionType::TO_CANONICAL>(binding.column_index);
		return ColumnBinding(canonical_table_index, column_index);
	}

	arena_vector<ColumnBinding> GetCanonicalBindings(const vector<ColumnBinding> &original_bindings) {
		arena_vector<ColumnBinding> canonical_bindings(state.allocator);
		for (auto &cb : original_bindings) {
			context.FastInterruptCheck();
			canonical_bindings.push_back(GetCanonicalBinding(cb));
		}
		return canonical_bindings;
	}

	SubplanBindings GetAvailableBindings(LogicalOperator &op) {
		vector<reference<LogicalGet>> scans;
		vector<reference<LogicalOperator>> expression_sources;
		const auto expanded_bindings = GetExpandedColumnBindings(op, scans, expression_sources);
		const auto canonical_bindings = GetCanonicalBindings(expanded_bindings);
		SubplanBindings result;
		for (idx_t i = 0; i < expanded_bindings.size(); i++) {
			result.bindings.emplace(canonical_bindings[i], expanded_bindings[i]);
		}
		for (auto &scan : scans) {
			if (!CanExpandScan(scan)) {
				continue;
			}
			const auto table_index = to_canonical_table_index.at(scan.get().table_index);
			auto entry = result.scans.emplace(table_index, scan.get());
			if (!entry.second) {
				// Multiple occurrences of the same scan do not identify an unambiguous column source.
				entry.first->second = nullptr;
			}
		}
		for (auto &op : expression_sources) {
			auto table_index = to_canonical_table_index.find(GetExpressionOutputTableIndex(op));
			if (table_index == to_canonical_table_index.end()) {
				continue; // Generated CTE reader projections expose only their existing bindings.
			}
			auto expressions = canonical_expressions.find(table_index->second);
			if (expressions == canonical_expressions.end()) {
				continue;
			}
			auto source = make_uniq<SubplanBindings::ExpressionSource>(op, expressions->second.expressions,
			                                                           GetAvailableBindings(*op.get().children[0]));
			auto entry = result.expression_sources.emplace(table_index->second, std::move(source));
			if (!entry.second) {
				entry.first->second.reset();
			}
		}
		return result;
	}

	//! Moves a subplan that can expose every binding required by the duplicate occurrences to the front
	bool SelectPrimarySubplan(SubplanInfo &subplan_info) {
		column_binding_set_t required_bindings;
		for (auto &subplan : subplan_info.subplans) {
			required_bindings.insert(subplan.canonical_bindings.begin(), subplan.canonical_bindings.end());
		}

		optional_idx primary_subplan_idx;
		idx_t primary_subplan_binding_count = 0;
		for (idx_t subplan_idx = 0; subplan_idx < subplan_info.subplans.size(); subplan_idx++) {
			auto &subplan = subplan_info.subplans[subplan_idx];
			const auto available_bindings = GetAvailableBindings(*subplan.op.get());
			bool contains_required_bindings = true;
			for (auto &cb : required_bindings) {
				if (!available_bindings.Contains(cb)) {
					contains_required_bindings = false;
					break;
				}
			}
			if (!contains_required_bindings) {
				continue;
			}
			if (!primary_subplan_idx.IsValid() || subplan.canonical_bindings.size() > primary_subplan_binding_count) {
				primary_subplan_idx = subplan_idx;
				primary_subplan_binding_count = subplan.canonical_bindings.size();
			}
		}
		if (!primary_subplan_idx.IsValid()) {
			return false;
		}
		std::swap(subplan_info.subplans[0], subplan_info.subplans[primary_subplan_idx.GetIndex()]);
		return true;
	}

	static void ClearProjectionMaps(LogicalOperator &op) {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_ANY_JOIN:
		case LogicalOperatorType::LOGICAL_ASOF_JOIN:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN: {
			auto &join = op.Cast<LogicalJoin>();
			join.left_projection_map.clear();
			join.right_projection_map.clear();
			break;
		}
		case LogicalOperatorType::LOGICAL_FILTER:
			op.Cast<LogicalFilter>().projection_map.clear();
			break;
		case LogicalOperatorType::LOGICAL_ORDER_BY:
			op.Cast<LogicalOrder>().projection_map.clear();
			break;
		default:
			break;
		}
		for (auto &child : op.children) {
			ClearProjectionMaps(*child);
		}
	}

	bool ShouldMaterialize(const SubplanInfo &subplan_info) const {
		auto &subplan = subplan_info.subplans[0].op.get();
		return CTEInlining::EndsInAggregateOrDistinct(*subplan) ||
		       (subplan->has_estimated_cardinality &&
		        IsSelectiveMultiTablePlan(*subplan, subplan->estimated_cardinality));
	}

	bool ShouldMaterialize(const SubplanInfo &subplan_info, const subplan_stats_map_t &subplan_stats) const {
		auto &subplan = *subplan_info.subplans[0].op.get();
		const auto &stats = subplan_stats.at(subplan);
		return stats.ends_in_aggregate_or_distinct ||
		       (subplan.has_estimated_cardinality && IsSelectiveMultiTablePlan(stats, subplan.estimated_cardinality));
	}

	static bool CanExpandScan(const LogicalGet &get) {
		return get.children.empty() && !get.has_pushed_projection && !get.extra_info.sample_options &&
		       !get.dynamic_filters;
	}

	template <class GET_CHILD_STATS>
	static SubplanStats GetSubplanStats(const LogicalOperator &op, GET_CHILD_STATS get_child_stats) {
		SubplanStats subplan_stats;
		subplan_stats.ends_in_aggregate_or_distinct = CTEInlining::IsAggregateOrWindow(op);
		if (op.children.empty()) {
			subplan_stats.base_table_count = 1;
			subplan_stats.max_base_table_cardinality = op.has_estimated_cardinality ? op.estimated_cardinality : 0;
		} else {
			for (auto &child : op.children) {
				const auto &child_stats = get_child_stats(*child);
				subplan_stats.base_table_count += child_stats.base_table_count;
				subplan_stats.max_base_table_cardinality =
				    MaxValue(subplan_stats.max_base_table_cardinality, child_stats.max_base_table_cardinality);
				if (op.children.size() == 1) {
					subplan_stats.ends_in_aggregate_or_distinct |= child_stats.ends_in_aggregate_or_distinct;
				}
			}
		}
		return subplan_stats;
	}

	static SubplanStats GetSubplanStats(const LogicalOperator &op) {
		return GetSubplanStats(op, [](const LogicalOperator &child) { return GetSubplanStats(child); });
	}

	static bool IsSelectiveMultiTablePlan(const SubplanStats &subplan_stats, idx_t cardinality) {
		static constexpr idx_t CARDINALITY_THRESHOLD = 2048;
		static constexpr idx_t CARDINALITY_RATIO = 2;

		// Must select more than 1 base table
		if (subplan_stats.base_table_count < 2) {
			return false;
		}

		// If it has this cardinality or less, just materialize
		if (cardinality <= CARDINALITY_THRESHOLD) {
			return true;
		}

		// Otherwise, materialize if it is selective enough
		return cardinality < subplan_stats.max_base_table_cardinality / CARDINALITY_RATIO;
	}

public:
	static bool IsSelectiveMultiTablePlan(const LogicalOperator &op, idx_t cardinality) {
		return IsSelectiveMultiTablePlan(GetSubplanStats(op), cardinality);
	}

private:
	vector<reference<subplan_map_t::value_type>> GetSortedSubplans() {
		// Grab entries from map, and sort by smallest plans first
		vector<reference<subplan_map_t::value_type>> subplan_infos;
		for (auto &entry : subplans) {
			subplan_infos.push_back(entry);
		}
		std::sort(subplan_infos.begin(), subplan_infos.end(),
		          [](reference<subplan_map_t::value_type> lhs, reference<subplan_map_t::value_type> rhs) {
			          return lhs.get().first.get().OperatorCount() < rhs.get().first.get().OperatorCount();
		          });
		return subplan_infos;
	}

private:
	ClientContext &context;
	//! State for creating PlanSignature with reusable data structures
	PlanSignatureCreateState state;
	//! Mapping from operator to info
	reference_map_t<unique_ptr<LogicalOperator>, OperatorInfo> operator_infos;
	//! Mapping from subplan signature to subplan information
	subplan_map_t subplans;
	optional<PendingSignature> pending;
	//! Mapping from original table index to canonical table index
	unordered_map<TableIndex, TableIndex> to_canonical_table_index;
	//! Mapping from generated CTE bindings to canonical bindings
	column_binding_map_t<ColumnBinding> generated_binding_map;
	//! Output expressions in canonical input bindings, indexed by canonical output column.
	struct CanonicalExpressions {
		vector<unique_ptr<Expression>> expressions;
		unordered_map<hash_t, vector<idx_t>> slots;
	};
	unordered_map<TableIndex, CanonicalExpressions> canonical_expressions;
};

//===--------------------------------------------------------------------===//
// Filtered join inputs
//===--------------------------------------------------------------------===//
class CommonJoinFilters {
	struct Candidate {
		explicit Candidate(unique_ptr<LogicalOperator> &op) : op(op) {
		}

		reference<unique_ptr<LogicalOperator>> op;
		vector<reference<unique_ptr<LogicalOperator>>> scans;
	};

	struct CandidateGroup {
		explicit CandidateGroup(Candidate &candidate) {
			candidates.emplace_back(candidate);
		}

		bool TryAdd(Candidate &candidate) {
			auto &primary = candidates[0].get();
			if (candidate.scans.size() != primary.scans.size()) {
				return false;
			}
			auto varying_scan = differing_scan;
			for (idx_t i = 0; i < primary.scans.size(); i++) {
				auto &left = primary.scans[i].get()->Cast<LogicalGet>();
				auto &right = candidate.scans[i].get()->Cast<LogicalGet>();
				if (left.GetColumnIds() != right.GetColumnIds()) {
					return false;
				}
				if (left.table_filters.Equals(right.table_filters)) {
					continue;
				}
				// One varying input avoids cross-combinations between independent filter disjunctions.
				if (varying_scan.IsValid() && varying_scan.GetIndex() != i) {
					return false;
				}
				varying_scan = i;
			}
			differing_scan = varying_scan;
			candidates.emplace_back(candidate);
			return true;
		}

		vector<reference<Candidate>> candidates;
		optional_idx differing_scan;
	};

public:
	explicit CommonJoinFilters(ClientContext &context) : state(context) {
	}

	void Normalize(unique_ptr<LogicalOperator> &op) {
		FindCandidates(op);
		for (auto &entry : candidates) {
			vector<CandidateGroup> groups;
			for (auto &candidate : entry.second) {
				bool added = false;
				for (auto &group : groups) {
					if (group.TryAdd(candidate)) {
						added = true;
						break;
					}
				}
				if (!added) {
					groups.emplace_back(candidate);
				}
			}
			for (auto &group : groups) {
				NormalizeGroup(group);
			}
		}
	}

private:
	static bool IsInnerJoin(const LogicalOperator &op) {
		return op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		       op.Cast<LogicalComparisonJoin>().join_type == JoinType::INNER;
	}

	optional_ptr<const PlanSignature> Signature(unique_ptr<LogicalOperator> &op, Candidate &candidate, bool movable) {
		const bool traverse = movable && (IsInnerJoin(*op) || op->type == LogicalOperatorType::LOGICAL_FILTER);
		if (traverse) {
			bool safe = true;
			LogicalOperatorVisitor::EnumerateExpressions(
			    *op, [&](unique_ptr<Expression> *expr) { safe &= CanShareSubplanExpression(**expr); });
			if (!safe) {
				return nullptr;
			}
		}
		vector<reference<const PlanSignature>> children;
		for (auto &child : op->children) {
			auto signature = Signature(child, candidate, traverse);
			if (!signature) {
				return nullptr;
			}
			children.emplace_back(*signature);
		}
		auto create = [&]() {
			return PlanSignature::Create(state, *op, std::move(children));
		};
		if (!movable || op->type != LogicalOperatorType::LOGICAL_GET) {
			return create();
		}
		auto &get = op->Cast<LogicalGet>();
		if (!get.children.empty() || get.dynamic_filters || get.extra_info.sample_options ||
		    get.has_pushed_projection) {
			return create();
		}
		bool shareable = true;
		get.table_filters.VisitFilters([&](const TableFilter &entry, array_ptr<const ProjectionIndex>) {
			const auto &filter = ExpressionFilter::GetExpressionFilter(entry, "CommonJoinFilters");
			shareable &= CanShareSubplanExpression(*filter.expr) && !ExpressionFilter::IsOptionalFilter(filter);
		});
		if (!shareable) {
			return create();
		}
		auto filters = std::move(get.table_filters);
		auto signature = create();
		get.table_filters = std::move(filters);
		candidate.scans.emplace_back(op);
		return signature;
	}

	void FindCandidates(unique_ptr<LogicalOperator> &op) {
		if (IsInnerJoin(*op)) {
			Candidate candidate(op);
			auto signature = Signature(op, candidate, true);
			if (signature) {
				candidates[*signature].push_back(std::move(candidate));
			}
			return;
		}
		for (auto &child : op->children) {
			FindCandidates(child);
		}
	}

	static unique_ptr<Expression> ScanPredicate(LogicalGet &get) {
		vector<unique_ptr<Expression>> expressions;
		get.table_filters.VisitFilters([&](const TableFilter &entry, array_ptr<const ProjectionIndex> columns) {
			const auto &filter = ExpressionFilter::GetExpressionFilter(entry, "CommonJoinFilters");
			expressions.push_back(filter.ToExpression(get, columns));
		});
		if (expressions.empty()) {
			return make_uniq<BoundConstantExpression>(Value::BOOLEAN(true));
		}
		return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(expressions));
	}

	static void ExposeFilterColumns(LogicalOperator &op) {
		if (IsInnerJoin(op)) {
			auto &join = op.Cast<LogicalComparisonJoin>();
			join.left_projection_map.clear();
			join.right_projection_map.clear();
		} else if (op.type == LogicalOperatorType::LOGICAL_FILTER) {
			op.Cast<LogicalFilter>().projection_map.clear();
		} else {
			return;
		}
		for (auto &child : op.children) {
			ExposeFilterColumns(*child);
		}
	}

	void NormalizeGroup(CandidateGroup &candidate_group) {
		auto &group = candidate_group.candidates;
		auto differing_scan = candidate_group.differing_scan;
		if (group.size() < 2 || !differing_scan.IsValid()) {
			return;
		}
		auto &primary = group[0].get();
		idx_t cardinality = 0;
		for (Candidate &candidate : group) {
			auto &op = *candidate.op.get();
			if (!op.has_estimated_cardinality ||
			    op.estimated_cardinality > NumericLimits<idx_t>::Maximum() - cardinality) {
				return;
			}
			cardinality += op.estimated_cardinality;
		}
		if (!CommonSubplanFinder::IsSelectiveMultiTablePlan(*primary.op.get(), cardinality)) {
			return;
		}

		vector<unique_ptr<Expression>> predicates;
		vector<TableIndex> table_indexes;
		for (Candidate &candidate : group) {
			auto &get = candidate.scans[differing_scan.GetIndex()].get()->Cast<LogicalGet>();
			predicates.push_back(ScanPredicate(get));
			table_indexes.push_back(get.table_index);
		}
		for (idx_t i = 0; i < group.size(); i++) {
			auto &candidate = group[i].get();
			auto &op = candidate.op.get();
			const auto old_cardinality = op->estimated_cardinality;
			const auto old_bindings = op->GetColumnBindings();
			auto &scan = candidate.scans[differing_scan.GetIndex()].get();
			auto &get = scan->Cast<LogicalGet>();
			vector<unique_ptr<Expression>> disjuncts;
			for (idx_t j = 0; j < predicates.size(); j++) {
				auto predicate = predicates[j]->Copy();
				ColumnBindingReplacer replacer;
				for (auto index : ProjectionIndex::GetIndexes(get.GetColumnIds().size())) {
					replacer.replacement_bindings.emplace_back(ColumnBinding(table_indexes[j], index),
					                                           ColumnBinding(get.table_index, index));
				}
				replacer.VisitExpression(&predicate);
				disjuncts.push_back(std::move(predicate));
			}
			get.table_filters.ClearFilters();
			get.projection_ids.clear();
			auto guard = make_uniq<LogicalFilter>(
			    BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_OR, std::move(disjuncts)));
			guard->children.push_back(std::move(scan));
			scan = std::move(guard);
			ExposeFilterColumns(*op);
			op->SetEstimatedCardinality(cardinality);
			auto new_bindings = op->GetColumnBindings();
			auto residual = make_uniq<LogicalFilter>(predicates[i]->Copy());
			for (auto &binding : old_bindings) {
				auto entry = std::find(new_bindings.begin(), new_bindings.end(), binding);
				D_ASSERT(entry != new_bindings.end());
				residual->projection_map.emplace_back(NumericCast<idx_t>(entry - new_bindings.begin()));
			}
			residual->SetEstimatedCardinality(old_cardinality);
			residual->children.push_back(std::move(op));
			op = std::move(residual);
		}
	}

private:
	PlanSignatureCreateState state;
	unordered_map<reference<const PlanSignature>, vector<Candidate>, PlanSignatureHash, PlanSignatureEquality>
	    candidates;
};

//===--------------------------------------------------------------------===//
// CommonSubplanOptimizer
//===--------------------------------------------------------------------===//
CommonSubplanOptimizer::CommonSubplanOptimizer(Optimizer &optimizer_p) : optimizer(optimizer_p) {
}

unique_ptr<LogicalOperator> CommonSubplanOptimizer::ProjectCTERef(Binder &binder, unique_ptr<LogicalOperator> ref,
                                                                  const vector<idx_t> &slots) {
	auto &cte = ref->Cast<LogicalCTERef>();
	vector<unique_ptr<Expression>> expressions;
	expressions.reserve(slots.size());
	for (auto slot : slots) {
		expressions.push_back(make_uniq<BoundColumnRefExpression>(
		    cte.chunk_types.at(slot), ColumnBinding(cte.table_index, ProjectionIndex(slot))));
	}
	auto projection = make_uniq<LogicalProjection>(binder.GenerateTableIndex(), std::move(expressions));
	projection->children.push_back(std::move(ref));
	return projection;
}

struct SiblingOutputMatcher::State {
	State(ClientContext &context, unique_ptr<LogicalOperator> &root_p,
	      optional_ptr<const vector<ColumnBinding>> expected)
	    : root(root_p), finder(context), progress(finder.GetAllocator(), expected) {
	}
	unique_ptr<LogicalOperator> &root;
	CommonSubplanFinder finder;
	CommonSubplanFinder::SiblingProgress progress;
	unique_ptr<CommonSubplanFinder::SiblingSelection> selection;
	Group group;
};
SiblingOutputMatcher::SiblingOutputMatcher(ClientContext &context, unique_ptr<LogicalOperator> &root,
                                           optional_ptr<const vector<ColumnBinding>> expected_producer)
    : state(make_uniq<State>(context, root, expected_producer)) {
}
SiblingOutputMatcher::~SiblingOutputMatcher() = default;

optional<vector<idx_t>> SiblingOutputMatcher::Resume(const std::function<bool()> &checkpoint) {
	if (!state) {
		throw InternalException("Cannot resume a completed sibling match");
	}
	auto current = std::move(state);
	if (current->root->children.size() != 2) {
		return vector<idx_t>();
	}
	auto result = current->finder.MatchSiblingOutputs(current->root, current->progress, checkpoint);
	if (!result) {
		state = std::move(current);
	}
	return result;
}

optional<SiblingOutputMatcher::Group>
SiblingOutputMatcher::ResumeGroup(const std::function<bool()> &checkpoint,
                                  const std::function<const vector<ColumnBinding> &(idx_t)> &expected,
                                  const EstimateWork &estimate, const DescribeMember &describe) {
	if (!state) {
		throw InternalException("Cannot resume a completed sibling match");
	}
	auto current = std::move(state);
	auto &progress = current->progress;
	auto &members = current->group.members;
	auto &mappings = current->group.mappings;
	if (mappings.empty()) {
		if (current->root->children.size() < 2) {
			return Group();
		}
		if (current->root->children.size() == 2) {
			if (describe) {
				const auto first = describe(0);
				const auto second = describe(1);
				if (first.input == second.input || (!first.qualifies && !second.qualifies)) {
					return Group();
				}
			}
			members = {0, 1};
		} else {
			if (!current->selection) {
				current->selection = make_uniq<CommonSubplanFinder::SiblingSelection>();
			}
			if (!current->finder.SelectSiblings(current->root, progress, *current->selection, current->group,
			                                    checkpoint, estimate, describe)) {
				state = std::move(current);
				return nullopt;
			}
			current->selection.reset();
			if (members.empty()) {
				return Group();
			}
		}
		progress.primary = members[0];
		if (expected) {
			progress.expected_producer = expected(progress.primary);
		}
		mappings.emplace_back();
	}
	while (mappings.size() < members.size()) {
		progress.sibling = members[mappings.size()];
		auto result = current->finder.MatchSiblingOutputs(current->root, progress, checkpoint);
		if (!result) {
			state = std::move(current);
			return nullopt;
		}
		if (result->empty()) {
			return Group();
		}
		mappings.push_back(progress.reordered ? std::move(*result) : vector<idx_t>());
		// Keep the canonical producer and the signatures collected for the entire sibling list.
		progress.first = false;
		progress.checked = progress.normalized = 0;
		progress.reordered = false;
		progress.consumer.clear();
		progress.slots.clear();
	}
	return std::move(current->group);
}

vector<idx_t> CommonSubplanOptimizer::MatchSiblingOutputs(ClientContext &context, unique_ptr<LogicalOperator> &root) {
	SiblingOutputMatcher matcher(context, root);
	auto result = matcher.Resume([]() { return true; });
	return std::move(*result);
}

unordered_set<TableIndex> CommonSubplanOptimizer::SharedAggregateBindings(ClientContext &context,
                                                                          unique_ptr<LogicalOperator> &root,
                                                                          const std::function<bool()> &checkpoint) {
	CommonSubplanFinder finder(context);
	return finder.SharedAggregateBindings(root, checkpoint);
}

unique_ptr<LogicalOperator> CommonSubplanOptimizer::Optimize(unique_ptr<LogicalOperator> op) {
	CommonJoinFilters join_filters(optimizer.context);
	join_filters.Normalize(op);
	// Bottom-up identification of identical subplans
	CommonSubplanFinder finder(optimizer.context);
	finder.FindCommonSubplans(op);
	finder.ConvertSubplansToCTEs(optimizer, op);
	return op;
}

} // namespace duckdb
