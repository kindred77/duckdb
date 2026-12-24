#pragma once
#include "duckdb/optimizer/cbo/engine/search_engine.hpp"

namespace duckdb {
namespace cbo {
template <class F>
class FixtureInputs final : public InputPolicy {
public:
	explicit FixtureInputs(F fn) : fn(std::move(fn)) {
	}
	ChildOptimizationRequest Request(idx_t slot, const OptimizationContextKey &parent,
	                                 const vector<shared_ptr<const CostContext>> &selected) const override {
		return fn(slot, parent, selected);
	}

private:
	mutable F fn;
};
template <class F>
auto MakeFixtureInputs(F fn) {
	auto policy = make_shared_ptr<FixtureInputs<F>>(std::move(fn));
	return policy;
}
template <class F>
class FixturePrice final : public QuoteProgram {
public:
	explicit FixturePrice(F fn) : fn(std::move(fn)) {
	}
	optional<FinalizedCandidate> Evaluate(const CostContext &owner, SearchBudget &budget, bool initial,
	                                      unique_ptr<QuoteState> &) const override {
		return fn(owner, budget, initial);
	}

private:
	mutable F fn;
};
template <class F>
auto MakeFixturePrice(F fn) {
	auto policy = make_shared_ptr<FixturePrice<F>>(std::move(fn));
	return CostEvaluation(std::move(policy));
}
template <class F>
class FixtureProperties final : public PropertyDerivation {
public:
	explicit FixtureProperties(F fn) : fn(std::move(fn)) {
	}
	DerivedProperties Derive(const RequiredProperties &required,
	                         const vector<reference<const DerivedProperties>> &children) const override {
		return fn(required, children);
	}

private:
	mutable F fn;
};
template <class F>
auto MakeFixtureProperties(F fn) {
	auto policy = make_shared_ptr<FixtureProperties<F>>(std::move(fn));
	return policy;
}
} // namespace cbo
} // namespace duckdb
