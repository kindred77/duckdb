#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/transaction/meta_transaction.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

#include <atomic>
#include <limits>

namespace duckdb {

static double EstimateTypeWidth(const LogicalType &type, bool &variable, SearchBudget &budget, idx_t depth = 0) {
	budget.RecordMandatoryWork();
	if (depth >= 1000) {
		throw InvalidInputException("CBO statistics exceeded type depth limit");
	}
	if (type.id() == LogicalTypeId::STRUCT) {
		double result = 0;
		for (auto &child : StructType::GetChildTypes(type)) {
			result = MinValue(std::numeric_limits<double>::max(),
			                  result + EstimateTypeWidth(child.second, variable, budget, depth + 1));
		}
		return MaxValue(1.0, result);
	}
	if (type.id() == LogicalTypeId::ARRAY) {
		auto child = EstimateTypeWidth(ArrayType::GetChildType(type), variable, budget, depth + 1);
		return MaxValue(1.0, MinValue(std::numeric_limits<double>::max(), child * double(ArrayType::GetSize(type))));
	}
	variable = variable || !TypeIsConstantSize(type.InternalType());
	return MaxValue<idx_t>(1, GetTypeIdSize(type.InternalType()));
}

bool StatisticsVersion::operator==(const StatisticsVersion &other) const {
	return session == other.session && transaction == other.transaction && query == other.query &&
	       parameters == other.parameters && memo == other.memo;
}

idx_t NativeStatisticsView::GetEstimatedRows() const {
	return relation.cardinality.GetIndex();
}

NativeStatisticsProvider::NativeStatisticsProvider(ClientContext &context_p, const Memo &memo_p, SearchBudget &budget_p,
                                                   idx_t parameter_version)
    : context(context_p), memo(memo_p), budget(budget_p) {
	static std::atomic<idx_t> next_session {1};
	auto &transaction = MetaTransaction::Get(context);
	version = {next_session.fetch_add(1), transaction.global_transaction_id, context.transaction.GetActiveQuery(),
	           parameter_version, memo.GetVersion()};
	CaptureCatalogs();
}

void NativeStatisticsProvider::CaptureCatalogs() {
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		budget.RecordMandatoryWork();
		auto &node = memo.GetOperatorSnapshot(GroupExpressionId(i)).GetOperator();
		if (node.type != LogicalOperatorType::LOGICAL_GET) {
			continue;
		}
		auto table = node.Cast<LogicalGet>().GetTable();
		if (!table) {
			continue;
		}
		auto &catalog = table->ParentCatalog();
		bool known = false;
		for (auto &entry : catalogs) {
			known = known || &entry.catalog.get() == &catalog;
		}
		if (!known) {
			catalogs.push_back({catalog, catalog.GetCatalogVersion(context)});
		}
	}
}

void NativeStatisticsProvider::CheckCurrent() {
	budget.CheckInterrupt();
	if (!context.transaction.HasActiveTransaction()) {
		throw InternalException("stale CBO statistics: transaction ended");
	}
	auto &transaction = MetaTransaction::Get(context);
	if (transaction.global_transaction_id != version.transaction ||
	    context.transaction.GetActiveQuery() != version.query) {
		throw InternalException("stale CBO statistics: query or transaction changed");
	}
	for (auto &entry : catalogs) {
		budget.RecordMandatoryWork();
		if (entry.catalog.get().GetCatalogVersion(context) != entry.version) {
			throw InternalException("stale CBO statistics: catalog changed");
		}
	}
	if (version.memo != memo.GetVersion()) {
		cache.clear();
		version.memo = memo.GetVersion();
		CaptureCatalogs();
	}
}

StatisticsVersion NativeStatisticsProvider::GetVersion() {
	CheckCurrent();
	return version;
}

NativeStatisticsView NativeStatisticsProvider::GetGroupStatistics(GroupId group) {
	CheckCurrent();
	return DeriveGroup(group, 0);
}

NativeStatisticsView NativeStatisticsProvider::GetExpressionStatistics(GroupExpressionId expression) {
	CheckCurrent();
	return DeriveExpression(expression, 0);
}

NativeStatisticsView NativeStatisticsProvider::DeriveGroup(GroupId group, idx_t depth) {
	auto expression = memo.GetRepresentativeExpressionId(group);
	auto result = DeriveExpression(expression, depth);
	auto mapping =
	    memo.GetGroupSlotMapping(group, memo.GetExpressionGroup(expression), [&]() { budget.RecordMandatoryWork(); });
	auto &bindings = memo.GetOriginalOutputBindings(group);
	auto columns = std::move(result.columns);
	auto relation_columns = std::move(result.relation.columns);
	for (idx_t i = 0; i < mapping.size(); i++) {
		budget.RecordMandatoryWork();
		result.columns.push_back(columns[mapping[i]]);
		auto column = relation_columns[mapping[i]];
		column.binding = bindings[i];
		result.relation.columns.push_back(std::move(column));
	}
	// Key positions can change under group equivalence; do not retain positional evidence.
	result.relation.unique_keys.clear();
	return result;
}

NativeStatisticsView NativeStatisticsProvider::DeriveExpression(GroupExpressionId expression, idx_t depth) {
	budget.RecordMandatoryWork();
	const auto memo_version = memo.GetVersion();
	if (depth >= 1000) {
		throw InvalidInputException("CBO statistics exceeded dependency depth limit");
	}
	auto found = cache.find(expression.index);
	if (found != cache.end()) {
		return found->second;
	}
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	auto node = snapshot.CopyOperatorWithoutChildren();
	vector<NativeStatisticsView> children;
	vector<reference<const RelationStats>> child_stats;
	bool known_rows = true;
	for (auto group : memo.GetChildGroups(expression)) {
		children.push_back(DeriveGroup(group, depth + 1));
		known_rows = known_rows && children.back().rows.IsValid();
	}
	for (idx_t i = 0; i < children.size(); i++) {
		auto &bindings = snapshot.GetChildOutputBindings()[i];
		for (idx_t slot = 0; slot < bindings.size(); slot++) {
			budget.RecordMandatoryWork();
			children[i].relation.columns[slot].binding = bindings[slot];
		}
		child_stats.push_back(children[i].relation);
		// Only node-local helpers below inspect these layouts; they never estimate the carriers.
		node->children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[i], bindings));
	}
	node->ResolveOperatorTypes();
	NativeStatisticsView result;
	auto partition = memo.GetPartitionEstimate(expression);
	optional_idx partition_rows;
	bool partition_rows_known = false;
	if (partition) {
		auto source = DeriveGroup(partition->source, depth + 1);
		auto source_rows = source.GetEstimatedRows();
		if (partition->total_rows) {
			auto cumulative_rows = [&](idx_t prefix) -> idx_t {
				if (prefix >= partition->total_rows) {
					return source_rows;
				}
				auto estimate = static_cast<long double>(source_rows) * prefix / partition->total_rows;
				return estimate >= static_cast<long double>(source_rows) ? source_rows : static_cast<idx_t>(estimate);
			};
			partition_rows = cumulative_rows(partition->upper_rows) - cumulative_rows(partition->lower_rows);
			partition_rows_known = source.rows.IsValid();
		} else {
			partition_rows = source_rows;
		}
	}
	optional<RelationStats> relation;
	if (node->type == LogicalOperatorType::LOGICAL_GET) {
		auto &get = node->Cast<LogicalGet>();
		if (get.function.cardinality && get.bind_data) {
			budget.RecordMandatoryWork();
			auto source = get.function.cardinality(context, get.bind_data.get());
			if (source && source->has_estimated_cardinality) {
				result.rows = source->estimated_cardinality;
			}
		}
		known_rows = result.rows.IsValid();
		relation = RelationStatisticsHelper::ExtractGetStats(get, context, known_rows ? result.rows.GetIndex() : 1,
		                                                     partition_rows);
		result.source = known_rows ? StatisticsSource::NATIVE_SOURCE : StatisticsSource::UNKNOWN;
	} else if (node->type == LogicalOperatorType::LOGICAL_FILTER && partition_rows.IsValid()) {
		relation =
		    RelationStatisticsHelper::ExtractFilterStats(node->Cast<LogicalFilter>(), child_stats[0], partition_rows);
	} else if (node->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		// Structural refinements need real children. Derive from supplied column domains only.
		node->children.clear();
		relation =
		    RelationStatisticsHelper::ExtractAggregationStats(node->Cast<LogicalAggregate>(), child_stats[0], context);
	} else if (node->type == LogicalOperatorType::LOGICAL_TOP_N) {
		auto &topn = node->Cast<LogicalTopN>();
		LogicalLimit limit(BoundLimitNode::ConstantValue(topn.limit), BoundLimitNode::ConstantValue(topn.offset));
		limit.children = std::move(node->children);
		relation = RelationStatisticsHelper::ExtractLimitStats(limit, child_stats[0]);
	} else {
		relation = RelationStatisticsHelper::ExtractOperatorStats(*node, context, child_stats);
	}
	if (!relation) {
		throw NotImplementedException("No local native statistics service for %s", node->GetName());
	}
	result.relation = std::move(*relation);
	if (partition && node->type != LogicalOperatorType::LOGICAL_EMPTY_RESULT) {
		if (node->type != LogicalOperatorType::LOGICAL_FILTER && node->type != LogicalOperatorType::LOGICAL_GET) {
			RelationStatisticsHelper::ApplyCardinality(result.relation, partition_rows.GetIndex());
		}
		known_rows = partition_rows_known;
		result.rows = optional_idx();
		result.source = known_rows ? StatisticsSource::NATIVE_ESTIMATE : StatisticsSource::UNKNOWN;
	}
	if (known_rows) {
		result.rows = result.relation.cardinality.GetIndex();
		if (result.source == StatisticsSource::UNKNOWN) {
			result.source = StatisticsSource::NATIVE_ESTIMATE;
		}
	}
	for (idx_t i = 0; i < result.relation.columns.size(); i++) {
		budget.RecordMandatoryWork();
		NativeColumnStatistics column;
		column.type = snapshot.GetOperator().types[i];
		auto &domain = result.relation.columns[i].current_domain;
		if (domain.source != DistinctCountSource::CARDINALITY) {
			column.distinct_count = domain.distinct_count.GetIndex();
		}
		if (node->type == LogicalOperatorType::LOGICAL_GET) {
			auto &get = node->Cast<LogicalGet>();
			auto &column_id = get.GetColumnIndex(result.relation.columns[i].binding);
			unique_ptr<BaseStatistics> metadata;
			if (get.bind_data && get.function.statistics_extended) {
				TableFunctionGetStatisticsInput input(get.bind_data.get(), column_id);
				metadata = get.function.statistics_extended(context, input);
			} else if (get.bind_data && get.function.statistics) {
				metadata = get.function.statistics(context, get.bind_data.get(), column_id.GetPrimaryIndex());
			}
			if (metadata && metadata->GetType().EqualsIncludingCollation(column.type)) {
				column.statistics = make_shared_ptr<BaseStatistics>(std::move(*metadata));
			}
		} else if (node->type == LogicalOperatorType::LOGICAL_PROJECTION &&
		           node->expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			column.statistics = make_shared_ptr<BaseStatistics>(
			    BaseStatistics::FromConstant(node->expressions[i]->Cast<BoundConstantExpression>().GetValue()));
		}
		optional<ColumnBinding> input_binding;
		if (node->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto &expression = *node->expressions[i];
			if (expression.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF) {
				auto &ref = expression.Cast<BoundColumnRefExpression>();
				if (!ref.Depth()) {
					input_binding = ref.Binding();
				}
			}
		} else if (node->type == LogicalOperatorType::LOGICAL_FILTER ||
		           node->type == LogicalOperatorType::LOGICAL_ORDER_BY ||
		           node->type == LogicalOperatorType::LOGICAL_TOP_N ||
		           node->type == LogicalOperatorType::LOGICAL_UNNEST ||
		           node->type == LogicalOperatorType::LOGICAL_LIMIT ||
		           node->type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT ||
		           (node->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN &&
		            node->Cast<LogicalComparisonJoin>().join_type == JoinType::INNER)) {
			input_binding = result.relation.columns[i].binding;
		}
		if (input_binding) {
			for (auto &child : children) {
				auto slot = child.relation.FindColumn(*input_binding);
				if (!slot.IsValid()) {
					continue;
				}
				auto &source = child.columns[slot.GetIndex()];
				if (column.type.EqualsIncludingCollation(source.type)) {
					column.statistics = source.statistics;
					if (!column.distinct_count.IsValid() && source.distinct_count.IsValid()) {
						column.distinct_count =
						    MinValue(source.distinct_count.GetIndex(), result.relation.cardinality.GetIndex());
					}
				}
				break;
			}
		}
		result.width_bytes =
		    MinValue(std::numeric_limits<double>::max(),
		             result.width_bytes + EstimateTypeWidth(column.type, result.has_variable_width, budget));
		result.columns.push_back(std::move(column));
	}
	if (memo.GetVersion() != memo_version) {
		throw InternalException("Memo changed during CBO statistics derivation");
	}
	CheckCurrent();
	cache.emplace(expression.index, result);
	return result;
}

} // namespace duckdb
