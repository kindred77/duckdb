#pragma once

#include "duckdb/common/types/value.hpp"
#include "duckdb/selfevol/program/program.hpp"

namespace duckdb {
namespace selfevol {
//! Maintenance/test oracle for one logical row. A present NULL BOOLEAN means UNKNOWN.
//! An empty optional rejects the binding. Never used by PhysicalFilter.
std::optional<Value> EvaluateFilterReference(const Program &program, const vector<Value> &columns,
                                             const vector<Value> &constants);
//! Ordered values for one logical row. SQL NULL is carried by each Value.
std::optional<vector<Value>> EvaluateProjectionReference(const Program &program, const vector<Value> &columns,
                                                         const vector<Value> &constants);
} // namespace selfevol
} // namespace duckdb
