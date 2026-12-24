#pragma once

#include "duckdb/common/shared_ptr.hpp"

namespace duckdb {
struct NativeScalarProperties;
namespace cbo {
class CostProgram;
enum class ScanPath : uint8_t { ORDINARY, STAGED, LOOKUP };
shared_ptr<const CostProgram> ScanCost(ScanPath path, const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> FilterCost(bool staged, const NativeScalarProperties &scalar);
shared_ptr<const CostProgram> ProjectionCost(const NativeScalarProperties &scalar,
                                             shared_ptr<const CostProgram> filter = nullptr);
} // namespace cbo
} // namespace duckdb
