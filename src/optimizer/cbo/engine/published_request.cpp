#include "fixed_request.hpp"
#include "candidate_preparation.hpp"
#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "../base/source_properties.hpp"

namespace duckdb {
namespace cbo {

class PublishedQuote final : public QuoteProgram {
public:
	PublishedQuote(shared_ptr<const NativeCandidateParameters> parameters, DerivedProperties output)
	    : parameters(std::move(parameters)), output(std::move(output)) {
	}
	optional<FinalizedCandidate> Evaluate(const CostContext &owner, SearchBudget &, bool,
	                                      unique_ptr<QuoteState> &) const override {
		FinalizedCandidate fixed;
		BindNativeParameters(fixed, parameters);
		fixed.properties = output;
		const auto &definition = *parameters->definition;
		fixed.cost = owner.PrepareLocalInput(definition);
		vector<reference<const DerivedProperties>> inputs;
		for (const auto &child : owner.children) {
			inputs.emplace_back(child->properties);
		}
		definition.DeriveProperties(inputs, fixed.properties);
		return fixed;
	}

private:
	shared_ptr<const NativeCandidateParameters> parameters;
	DerivedProperties output;
};
SearchCandidate CandidatePreparation::PreparePublication(const PhysicalExpressionDescriptor &descriptor,
                                                         NativeCandidateWork &work, InputLayout &layout,
                                                         const RequiredProperties &required) {
	const auto &op = *descriptor.op->TryCast<cbo::PublishedOperator>();
	const auto group = query.memo.GetExpressionGroup(descriptor.origin);
	auto children = op.Inputs(query.memo, descriptor.origin);
	const auto family = query.registry.FindFamily(descriptor.implementation);
	if (!family || family->publication != op.snapshot) {
		throw InternalException("Foreign published implementation snapshot");
	}
	inputs.AppendColumns(group, work, layout.columns);
	inputs.PrepareChildRequests(children, layout, work);
	SearchCandidate result;
	result.expression = descriptor.origin;
	result.source_transform = descriptor.source_transform;
	result.physical_operator = descriptor.implementation;
	result.op = descriptor.op;
	result.executable = true;
	result.children = std::move(children);
	result.derive_plan_statistics = true;
	if (!op.UnaryCoverage()) {
		inputs.PrepareStatisticsRequests(result, work, layout.walk);
	}
	for (idx_t slot = 0; slot < layout.requests.size(); slot++) {
		op.RequireInput(slot, required, layout.requests[slot]);
	}
	result.inputs = make_shared_ptr<FixedInputs>(std::move(layout.requests));
	auto output = cbo::SingleHostProperties(std::move(layout.columns));
	const auto estimate = query.statistics.GetExpressionEstimate(descriptor.origin);
	auto parameters =
	    recipes.FreezeCandidateParameters(descriptor.origin, NativePhysicalImplementation::PUBLISHED, {},
	                                      estimate.estimated_rows, {}, descriptor.implementation, descriptor.op);
	BindNativeParameters(result, parameters);
	result.pricing = CostEvaluation(make_shared_ptr<PublishedQuote>(parameters, std::move(output)));
	return result;
}

} // namespace cbo
} // namespace duckdb
