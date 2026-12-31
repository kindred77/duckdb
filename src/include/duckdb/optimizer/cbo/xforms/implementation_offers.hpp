#pragma once
#include "duckdb/common/common.hpp"
#include <functional>
#include <optional>

namespace duckdb {
class ClientContext;
class Expression;
enum class PhysicalOperatorType : uint8_t;
class PhysicalOperator;
namespace cbo {

struct ExecutionRegistration {
	PhysicalOperatorType type;
	std::function<void(ClientContext &, const duckdb::PhysicalOperator &)> bind;
};

struct OperatorOffer {
	shared_ptr<const ExecutionRegistration> registration;
	std::function<bool(idx_t)> cheaper;
};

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
FilterOffer GetFilterOffer(ClientContext &context, idx_t conjuncts);
bool PruneInputs(ClientContext &context, bool normalize = false);
OperatorOffer GetOperatorOffer(ClientContext &context);

} // namespace cbo
} // namespace duckdb
