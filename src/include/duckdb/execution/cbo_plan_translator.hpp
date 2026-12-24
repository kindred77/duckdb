#pragma once

#include "duckdb/optimizer/cbo/operators/physical_plan.hpp"

namespace duckdb {
enum class DebugVectorVerification : uint8_t;
class ClientContext;
class NativePlanSelection;
class CBOPlanTranslator;
class LogicalDependencyList;
class PhysicalPlan;
namespace cbo {

//! Only a fully prepared plan may cross the execution boundary. Translation consumes it once.
class SealedPhysicalPlan {
	friend class duckdb::NativePlanSelection;
	friend class duckdb::CBOPlanTranslator;

public:
	SealedPhysicalPlan(SealedPhysicalPlan &&) = default;
	SealedPhysicalPlan(const SealedPhysicalPlan &) = delete;

private:
	SealedPhysicalPlan(ClientContext &context_p, PhysicalPlan plan_p, DebugVectorVerification verification)
	    : context(context_p), plan(std::move(plan_p)), verification(verification) {
	}

	ClientContext &context;
	PhysicalPlan plan;
	const DebugVectorVerification verification;
};

} // namespace cbo

class CBOPlanTranslator {
public:
	static unique_ptr<PhysicalPlan> Translate(ClientContext &context, cbo::SealedPhysicalPlan sealed,
	                                          optional_ptr<LogicalDependencyList> dependencies = nullptr);
};

} // namespace duckdb
