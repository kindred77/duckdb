#pragma once

#include "duckdb/planner/bound_query_node.hpp"
#include "duckdb/execution/native_plan_scope.hpp"
#include <functional>

namespace duckdb {
class ClientContext;
class LogicalTopKeyFilter;
class NativeDynamicFilterPlan;
class PhysicalOperator;
class PhysicalPlanGenerator;
struct DynamicFilterData;

//! Frozen only after selecting a child inside a validated complete TopN region.
class NativeTopKeyRecipe {
public:
	NativeTopKeyRecipe(ClientContext &context, LogicalTopKeyFilter &logical, bool dynamic_candidate);
	~NativeTopKeyRecipe();
	NativeTopKeyRecipe(const NativeTopKeyRecipe &) = delete;
	NativeTopKeyRecipe &operator=(const NativeTopKeyRecipe &) = delete;

	bool HasDynamicFilter() const;
	void Bind(ClientContext &context, LogicalTopKeyFilter &logical) const;
	void Validate(ClientContext &context, const LogicalTopKeyFilter &logical) const;
	PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator, LogicalTopKeyFilter &logical,
	                        PhysicalOperator &child) const;

private:
	void ValidateSignature(const LogicalTopKeyFilter &logical, const vector<LogicalType> &actual_input,
	                       bool bound) const;

	NativeFrozenPlanScope scope;
	vector<BoundOrderByNode> orders;
	vector<LogicalType> input_types;
	vector<LogicalType> output_types;
	idx_t limit;
	unique_ptr<NativeDynamicFilterPlan> dynamic_program;
};

//! Eager one-state floor and key-only peak estimate up to a local-state capacity; no spill guarantee.
struct NativeTopKeyMemory {
	double initial_bytes = 0;
	double peak_bytes = 0;
	double key_bytes = 0;
	bool variable_width = false;
	double PeakBytes(idx_t state_capacity) const;

private:
	friend class NativeTopKeyMemoryBuilder;
	double shared_bytes = 0;
	double local_bytes = 0;
};

//! Retain the remaining type walk across planning checkpoints.
class NativeTopKeyMemoryBuilder {
public:
	void AddKey(const LogicalType &type);
	idx_t KeyCount() const {
		return key_types.size();
	}
	NativeTopKeyMemory Describe(idx_t limit, idx_t state_capacity, const std::function<void()> &checkpoint);

private:
	vector<LogicalType> key_types;
	struct Frame {
		explicit Frame(const LogicalType &type) : type(type) {
		}
		LogicalType type;
		idx_t child = 0;
	};
	vector<Frame> pending;
	idx_t next_key = 0;
	idx_t type_nodes = 0;
};

NativeTopKeyMemory DescribeNativeTopKeyMemory(const vector<LogicalType> &key_types, idx_t limit, idx_t state_capacity,
                                              const std::function<void()> &checkpoint = {});

//! A single native constructor; the frozen CBO path does not select another algorithm.
PhysicalOperator &BuildNativeTopKeyFilter(ClientContext &context, PhysicalPlanGenerator &generator,
                                          PhysicalOperator &child, vector<LogicalType> types,
                                          vector<BoundOrderByNode> orders, idx_t limit,
                                          shared_ptr<DynamicFilterData> dynamic_filter, idx_t estimated_cardinality);
} // namespace duckdb
