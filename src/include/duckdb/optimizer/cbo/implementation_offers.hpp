#pragma once
#include "duckdb/common/common.hpp"
#include <functional>
#include <optional>

namespace duckdb {
class ClientContext;
class Expression;
class LogicalComparisonJoin;
class PhysicalOperator;
namespace cbo {

using ExecutionRegistration = std::function<void(ClientContext &, const duckdb::PhysicalOperator &)>;
class FilterExecutionBinding {
public:
	virtual ~FilterExecutionBinding() = default;
	virtual void Install(duckdb::PhysicalOperator &op) = 0;
};
struct FilterImplementation {
	double work;
	std::function<unique_ptr<FilterExecutionBinding>(ClientContext &, const Expression &)> bind;
};
using FilterOffer = std::function<std::optional<FilterImplementation>(const Expression &, double, double, bool)>;

// Host policy adapter. Returned bindings must never repeat selection during translation.
FilterOffer GetFilterOffer(ClientContext &context);
bool PruneInputs(ClientContext &context, bool normalize = false);
ExecutionRegistration BindProjection(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                     std::optional<double> rows);
ExecutionRegistration BindHashJoin(ClientContext &context, const LogicalComparisonJoin &join,
                                   std::optional<double> rows);
ExecutionRegistration BindSummary(ClientContext &context, const vector<unique_ptr<Expression>> &expressions,
                                  std::optional<double> rows);

} // namespace cbo
} // namespace duckdb
