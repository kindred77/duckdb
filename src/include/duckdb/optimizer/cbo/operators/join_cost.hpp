#pragma once

#include "duckdb/optimizer/cbo/native_operator_view.hpp"

namespace duckdb {
class LogicalComparisonJoin;
class TupleDataLayout;
namespace cbo {
class CostProgram;

shared_ptr<const CostProgram> HashJoinCost(const NativeScalarProperties &scalar, const LogicalComparisonJoin &join);
shared_ptr<const CostProgram> ComparisonCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> AsOfLoopCost(const NativeScalarProperties &scalar, idx_t comparisons);
shared_ptr<const CostProgram> BlockwiseCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> PositionalCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> RecursiveProbeCost(const NativeScalarProperties &scalar, idx_t residuals);
optional<double> GroupedJoinMemory(ClientContext &context, const TupleDataLayout &layout, double groups, double width,
                                   double result_vectors);

} // namespace cbo
} // namespace duckdb
