//===----------------------------------------------------------------------===//
//
//                         DuckDB
//
// duckdb/execution/native_plan_helpers.hpp
//
//
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb/common/enums/order_preservation_type.hpp"
#include "duckdb/common/arena_linked_list.hpp"
#include "duckdb/common/enums/cte_execution_policy.hpp"
#include "duckdb/common/helper.hpp"
#include "duckdb/planner/logical_tokens.hpp"
#include <functional>

namespace duckdb {
class ClientContext;
class Expression;
class LogicalOperator;
class PhysicalOperator;
class PhysicalPlan;
class PhysicalPlanGenerator;
class NativeTableInOutInputPlan;
class LogicalComparisonJoin;
struct ColumnIndex;

PhysicalOperator &BuildNativeRecursiveKeyJoin(ClientContext &context, PhysicalPlanGenerator &generator,
                                              LogicalComparisonJoin &op, PhysicalOperator &probe,
                                              PhysicalOperator &state);

PhysicalOperator &BuildDelimJoin(ClientContext &context, PhysicalPlanGenerator &generator, LogicalComparisonJoin &op,
                                 PhysicalOperator &plan, idx_t delim_index);

unique_ptr<Expression> PrepareRecursiveKey(ClientContext &context, const LogicalType &type, idx_t key, idx_t column,
                                           unique_ptr<Expression> &normalizer);

class NativeAsOfLoopPlan;
shared_ptr<const NativeAsOfLoopPlan> BindAsOfLoopPlan(ClientContext &context, const LogicalComparisonJoin &op,
                                                      idx_t probe_width, double &state_bytes);
void ValidateAsOfLoopPlan(const NativeAsOfLoopPlan &plan, const LogicalComparisonJoin &op, idx_t probe_width);
PhysicalOperator &BuildAsOfLoopPlan(ClientContext &context, PhysicalPlanGenerator &generator,
                                    const NativeAsOfLoopPlan &plan, LogicalComparisonJoin &op, PhysicalOperator &probe,
                                    PhysicalOperator &build);

bool SupportsAsOfLoopJoin(const LogicalComparisonJoin &op);

void ResolveNativePlanBindings(ClientContext &context, LogicalOperator &logical);
void ResolveNativePlanColumns(ClientContext &context, LogicalOperator &logical);
enum class DebugVectorVerification : uint8_t;
DebugVectorVerification NativeRootVerification(ClientContext &context);
PhysicalOperator &PrepareNativePlanRoot(ClientContext &context, PhysicalPlan &plan, PhysicalOperator &root,
                                        idx_t cardinality);
unique_ptr<PhysicalPlan> FinishNativePlan(ClientContext &context, unique_ptr<PhysicalPlan> plan, PhysicalOperator &root,
                                          idx_t cardinality);

PhysicalOperator &BuildNativeProjection(PhysicalPlanGenerator &generator, LogicalProjection &op,
                                        PhysicalOperator &child);
struct NativeFilterBinding;
PhysicalOperator &BuildNativeFilter(ClientContext &context, PhysicalPlanGenerator &generator, LogicalFilter &op,
                                    PhysicalOperator &child, NativeFilterBinding &binding);
PhysicalOperator &BuildNativeOrder(PhysicalPlanGenerator &generator, LogicalOrder &op, PhysicalOperator &child,
                                   vector<idx_t> projection_map);
PhysicalOperator &BuildNativeUnnest(PhysicalPlanGenerator &generator, LogicalUnnest &op, PhysicalOperator &child);
PhysicalOperator &BuildNativeCrossProduct(PhysicalPlanGenerator &generator, LogicalCrossProduct &op,
                                          PhysicalOperator &left, PhysicalOperator &right);
bool NeedsNativeScanProjection(const vector<ColumnIndex> &column_ids, idx_t returned_columns);
PhysicalOperator &BuildNativeTableInOut(ClientContext &context, PhysicalPlanGenerator &generator, LogicalGet &op,
                                        PhysicalOperator &input, vector<ColumnIndex> column_ids,
                                        optional_ptr<const NativeTableInOutInputPlan> input_plan);
struct CTEProducerPlan {
	OrderPreservationType source_order;
	bool use_batch_index;
	static CTEProducerPlan Bind(OrderPreservationType order, bool batch, bool preserve_insertion_order, idx_t threads) {
		const bool preserve = order == OrderPreservationType::FIXED_ORDER ||
		                      (order == OrderPreservationType::INSERTION_ORDER && preserve_insertion_order);
		return {preserve ? order : OrderPreservationType::NO_ORDER, preserve && threads > 1 && batch};
	}
};
PhysicalOperator &BuildNativeMaterializedCTE(ClientContext &context, PhysicalPlanGenerator &generator,
                                             LogicalMaterializedCTE &op, const vector<LogicalType> &producer_types,
                                             bool cte_body_has_side_effects, CTEExecutionPolicy policy,
                                             const std::function<CTEProducerPlan(PhysicalOperator &)> &producer_plan,
                                             const std::function<PhysicalOperator &(idx_t)> &child);
PhysicalOperator &BuildNativeExplain(ClientContext &context, PhysicalPlanGenerator &generator, LogicalExplain &op,
                                     PhysicalOperator &child, bool single_plan, string logical_plan_opt);
PhysicalOperator &BuildNativeMergeInto(ClientContext &context, PhysicalPlanGenerator &generator, LogicalMergeInto &op,
                                       PhysicalOperator &input);
PhysicalOperator &BuildNativeInsert(ClientContext &context, PhysicalPlanGenerator &generator, LogicalInsert &op,
                                    optional_ptr<PhysicalOperator> input);
PhysicalOperator &BuildNativeExport(PhysicalPlanGenerator &generator, LogicalExport &op,
                                    optional_ptr<PhysicalOperator> input);
PhysicalOperator &BuildNativeSetVariable(PhysicalPlanGenerator &generator, LogicalSet &op, PhysicalOperator &input);
PhysicalOperator &BuildNativeVacuum(PhysicalPlanGenerator &generator, LogicalVacuum &op,
                                    optional_ptr<PhysicalOperator> input);
PhysicalOperator &BuildNativeCreateType(PhysicalPlanGenerator &generator, LogicalCreate &op,
                                        optional_ptr<PhysicalOperator> input);
PhysicalOperator &BuildNativeCreateTable(ClientContext &context, PhysicalPlanGenerator &generator,
                                         LogicalCreateTable &op, const std::function<PhysicalOperator &()> &input);
PhysicalOperator &BuildNativePrepare(PhysicalPlanGenerator &generator, LogicalPrepare &op);
} // namespace duckdb
