#pragma once
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"

namespace duckdb {
namespace cbo {

class FixedInputs final : public InputPolicy {
public:
	explicit FixedInputs(vector<RequiredProperties> requests, optional_idx source = {},
	                     vector<optional_idx> order_inputs = {})
	    : requests(std::move(requests)), source(source), order_inputs(std::move(order_inputs)) {
	}
	ChildOptimizationRequest Request(idx_t index, const OptimizationContextKey &context_key,
	                                 const vector<shared_ptr<const CostContext>> &) const override {
		const auto &required = context_key.required;
		if (index >= requests.size()) {
			throw InternalException("Invalid native physical child request");
		}
		auto request = requests[index];
		if (source.IsValid() && index == source.GetIndex()) {
			request.order.scope = required.order.scope;
			for (auto key : required.order.keys) {
				if (key.slot >= order_inputs.size() || !order_inputs[key.slot].IsValid()) {
					request.order = OrderSpec();
					break;
				}
				key.slot = order_inputs[key.slot].GetIndex();
				request.order.keys.push_back(std::move(key));
			}
		}
		return ChildOptimizationRequest(std::move(request));
	}

private:
	const vector<RequiredProperties> requests;
	const optional_idx source;
	const vector<optional_idx> order_inputs;
};

class FixedProperties final : public PropertyDerivation {
public:
	explicit FixedProperties(DerivedProperties value) : value(std::move(value)) {
	}
	DerivedProperties Derive(const RequiredProperties &,
	                         const vector<reference<const DerivedProperties>> &) const override {
		return value;
	}

private:
	const DerivedProperties value;
};

} // namespace cbo
} // namespace duckdb
