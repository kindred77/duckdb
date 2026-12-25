#pragma once

#include "duckdb/execution/native_plan_scope.hpp"
#include "duckdb/planner/bound_query_node.hpp"

namespace duckdb {
class ClientContext;
class LogicalTopN;
class NativeDynamicFilterPlan;
class PhysicalOperator;
class PhysicalPlanGenerator;
struct DynamicFilterData;

enum class TopNStrategy : uint8_t { HEAP, BUCKET };

PhysicalOperator &BuildBucketTopN(ClientContext &context, PhysicalPlanGenerator &generator, LogicalTopN &logical,
                                  PhysicalOperator &child);

//! Frozen native TopN program for one selected input and planning scope.
class NativeTopNRecipe {
public:
	NativeTopNRecipe(ClientContext &context, LogicalTopN &logical, TopNStrategy strategy = TopNStrategy::HEAP);
	~NativeTopNRecipe();
	NativeTopNRecipe(const NativeTopNRecipe &) = delete;
	NativeTopNRecipe &operator=(const NativeTopNRecipe &) = delete;

	bool HasDynamicFilter() const;
	void Bind(ClientContext &context, LogicalTopN &logical) const;
	void Validate(ClientContext &context, LogicalTopN &logical) const;
	PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator, LogicalTopN &logical,
	                        PhysicalOperator &child) const;

private:
	void ValidateSignature(const LogicalTopN &logical, const vector<LogicalType> &actual_input, bool bound) const;

	NativeFrozenPlanScope scope;
	TopNStrategy strategy;
	vector<BoundOrderByNode> orders;
	vector<LogicalType> input_types;
	vector<LogicalType> output_types;
	idx_t limit;
	idx_t offset;
	optional_idx unpruned_offset;
	bool warn_unordered_offset;
	unique_ptr<NativeDynamicFilterPlan> dynamic_program;
};

PhysicalOperator &BuildNativeTopN(ClientContext &context, PhysicalPlanGenerator &generator, PhysicalOperator &child,
                                  vector<LogicalType> types, vector<BoundOrderByNode> orders, idx_t limit, idx_t offset,
                                  shared_ptr<DynamicFilterData> dynamic_filter, idx_t estimated_cardinality,
                                  bool warn_unordered_offset = false);
} // namespace duckdb
