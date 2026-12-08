//===----------------------------------------------------------------------===//
//                         DuckDB
//
// duckdb/optimizer/topn_optimizer.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/constants.hpp"
#include "duckdb/common/enums/expression_type.hpp"
#include "duckdb/common/optional_ptr.hpp"
#include "duckdb/common/shared_ptr.hpp"
#include "duckdb/common/types.hpp"
#include "duckdb/planner/column_binding.hpp"

namespace duckdb {
class ClientContext;
class LogicalOperator;
class Expression;
class LogicalTopN;
class Optimizer;
struct DynamicFilterData;
class NativeDynamicFilterPlan;

class TopN {
public:
	explicit TopN(ClientContext &context);

	//! Optimize ORDER BY + LIMIT to TopN
	unique_ptr<LogicalOperator> Optimize(unique_ptr<LogicalOperator> op);
	//! Whether we can perform the optimization on this operator
	static bool CanOptimize(LogicalOperator &op, optional_ptr<ClientContext> context = nullptr);
	//! Pure native TopN policy, including the complete paired pruning region.
	static unique_ptr<NativeDynamicFilterPlan> DescribeDynamicFilters(ClientContext &context, LogicalTopN &op);
	static shared_ptr<DynamicFilterData> BindDynamicFilters(ClientContext &context, LogicalTopN &op,
	                                                        const NativeDynamicFilterPlan &plan);
	static void ValidateDynamicFilters(ClientContext &context, LogicalTopN &op, const NativeDynamicFilterPlan &plan,
	                                   const shared_ptr<DynamicFilterData> &data);
	//! Pure scan placement; no execution-time boundary is allocated or read.
	static unique_ptr<NativeDynamicFilterPlan>
	DescribeDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child, ColumnBinding binding,
	                               const LogicalType &type, bool nulls_first, ExpressionType comparison_type);
	//! Validate frozen placement, then bind a new query-owned boundary to every receiver.
	static shared_ptr<DynamicFilterData> BindDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child,
	                                                                const NativeDynamicFilterPlan &plan);
	static void ValidateDynamicFilterBinding(ClientContext &context, LogicalOperator &child,
	                                         const NativeDynamicFilterPlan &plan,
	                                         const shared_ptr<DynamicFilterData> &data);
	//! Pushes a dynamic filter "binding <comparison_type> [boundary]" into the scans below the operator that produce
	//! the column. Returns the filter, or nullptr if no scan can evaluate it.
	static shared_ptr<DynamicFilterData> PushDynamicFilterIntoScans(ClientContext &context, LogicalOperator &child,
	                                                                ColumnBinding binding, const LogicalType &type,
	                                                                bool nulls_first, ExpressionType comparison_type);

private:
	static unique_ptr<NativeDynamicFilterPlan>
	DescribeDynamicFilterIntoScansInternal(ClientContext &context, LogicalOperator &child, ColumnBinding binding,
	                                       const LogicalType &type, bool nulls_first, ExpressionType comparison_type,
	                                       optional_ptr<LogicalTopN> topn);
	static shared_ptr<DynamicFilterData> BindDynamicFilterIntoScansInternal(ClientContext &context,
	                                                                        LogicalOperator &child,
	                                                                        const NativeDynamicFilterPlan &plan,
	                                                                        optional_ptr<LogicalTopN> topn);
	static void ValidateDynamicFilterBindingInternal(ClientContext &context, LogicalOperator &child,
	                                                 const NativeDynamicFilterPlan &plan,
	                                                 const shared_ptr<DynamicFilterData> &data,
	                                                 optional_ptr<LogicalTopN> topn);
	static void ValidateDynamicFilterPlacement(ClientContext &context, LogicalOperator &child,
	                                           const NativeDynamicFilterPlan &plan, optional_ptr<LogicalTopN> topn);
	static unique_ptr<Expression> DynamicFilterPredicate(const NativeDynamicFilterPlan &plan, idx_t target,
	                                                     const shared_ptr<DynamicFilterData> &data);
	void PushdownDynamicFilters(LogicalTopN &op);

private:
	ClientContext &context;
};

} // namespace duckdb
