#pragma once

#include "duckdb/common/common.hpp"
#include <functional>
#include <optional>

namespace duckdb {
class ClientContext;
class Expression;
class LogicalComparisonJoin;
class PhysicalOperator;
namespace selfevol {

using OperatorRegistration = std::function<void(ClientContext &, const PhysicalOperator &)>;

//! Price the already selected projection before sealing. The returned action only records its execution instance.
OperatorRegistration SelectProjection(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                      std::optional<double> rows);

OperatorRegistration SelectHashJoin(ClientContext &context, const LogicalComparisonJoin &join,
                                    std::optional<double> rows);

} // namespace selfevol
} // namespace duckdb
