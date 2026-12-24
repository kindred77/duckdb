#pragma once
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"
#include "duckdb/execution/window_plan.hpp"
namespace duckdb {
namespace cbo {
struct NativeWindowSourceProgress {
	idx_t next = 0;
	PhysicalSourceCapabilities result;
};

PhysicalSourceCapabilities DescribeWindowSource(const NativeWindowPlan &program, PhysicalSourceCapabilities input,
                                                optional_ptr<NativeCandidateWork> work,
                                                NativeWindowSourceProgress &progress);
NativeWindowPlan DescribeWindow(CostMetadata &metadata, GroupExpressionId expression, NativeCandidateWork &work);
} // namespace cbo
} // namespace duckdb
