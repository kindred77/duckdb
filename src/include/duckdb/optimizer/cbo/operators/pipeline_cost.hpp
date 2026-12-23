#pragma once

#include "duckdb/common/shared_ptr.hpp"
namespace duckdb {
struct NativeScalarProperties;
namespace cbo {
class CostProgram;
shared_ptr<const CostProgram> LimitCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> CrossProductCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> SetCost(const NativeScalarProperties &scalar, bool concatenate);
shared_ptr<const CostProgram> TableInputCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> RuntimeValuesCost(const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> PivotCost(const NativeScalarProperties &scalar);
} // namespace cbo
} // namespace duckdb
