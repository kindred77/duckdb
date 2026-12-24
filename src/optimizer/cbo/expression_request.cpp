#include "expression_request.hpp"
#include "duckdb/optimizer/cbo/native_implementation.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "source_properties.hpp"

namespace duckdb {
namespace cbo {

CostRelation ExpressionRequest::EstimateRelation(const NativeStatisticsEstimate &estimate) {
	const auto rows = double(estimate.estimated_rows);
	return {rows, rows, estimate.width_bytes, estimate.has_unknown_rows, estimate.has_variable_width};
}

CostRelation ExpressionRequest::RepresentativeRelation(GroupId group) {
	// Slot remapping does not change cardinality, total width or variable-width status.
	return EstimateRelation(query.statistics.GetExpressionEstimate(query.memo.GetRepresentativeExpressionId(group)));
}
optional<SearchCandidate> ExpressionRequest::Build(GroupExpressionId expression,
                                                   NativePhysicalImplementation implementation,
                                                   const RequiredProperties &required,
                                                   const SearchEnvironment &environment, NativeCandidateWork &work,
                                                   PhysicalOperatorId requested_family,
                                                   optional_ptr<RequestProgress> resume, GroupExpressionId physical) {
	if (resume && resume->completion) {
		return builder.CompleteCandidate(*resume->completion, implementation, required, environment, work,
		                                 resume->slots.walk);
	}
	if (!resume || !resume->started) {
		work.Step();
		if (resume) {
			resume->started = true;
		}
	} else {
		work.budget.CheckInterrupt();
	}
	const auto version = query.GetMemoVersion();
	const auto &snapshot = query.memo.GetOperatorSnapshot(expression);
	const auto &op = snapshot.GetOperator();
	ImplementationTemplate seed;
	auto available = [&](const cbo::ImplementationRule &rule) {
		return !rule.available || rule.available(query.metadata, environment);
	};
	if (!physical.IsValid()) {
		if (!requested_family.IsValid()) {
			for (auto entry : query.registry.ImplementationCandidates(
			         query.memo.GetOperatorSnapshot(expression).GetOperator().type)) {
				const auto &rule = entry.get();
				if (!rule.publication && *rule.native == implementation && available(rule)) {
					requested_family = rule.family;
					break;
				}
			}
			if (!requested_family.IsValid()) {
				return nullopt;
			}
		}
		auto rule = query.registry.FindImplementation(requested_family);
		if (!rule || !available(*rule)) {
			return nullopt;
		}
		seed = rule->Select(query.memo, expression, requested_family);
	} else {
		auto rule = query.registry.FindImplementation(query.memo.GetPhysicalExpression(physical).implementation);
		if (!rule || !available(*rule)) {
			return nullopt;
		}
	}
	const auto &children = physical.IsValid() ? query.memo.GetChildGroups(physical) : seed.children;
	auto definition = physical.IsValid() ? query.memo.GetPhysicalExpression(physical).op : seed.physical.op;
	if (!definition) {
		throw InternalException("Missing native physical definition");
	}
	auto properties = cbo::SingleHostProperties({});
	if (!definition->AcceptsArity(children.size())) {
		throw InternalException("Invalid native physical input count");
	}
	definition->DeriveLocalProperties(properties);
	const auto &scalar = snapshot.GetScalarProperties([&]() { work.Step(); });
	auto expression_count = scalar.node_count;

	if (!scalar.supported_bindings || !NativeAdmission::IsSupported(op, implementation, children.size())) {
		return nullopt;
	}
	const auto positional = definition->Positional(required.positional_input, scalar);
	if (required.positional_input != PositionalInput::NONE && positional != PositionalInput::SCAN &&
	    positional != required.positional_input) {
		return nullopt;
	}
	if (required.sample_scan_input && !properties.sample_scan_input) {
		return nullopt;
	}
	if (required.filter_scan_input && !properties.filter_scan_input) {
		return nullopt;
	}
	const auto source_kind = definition->Sources();

	if (required.single_source && source_kind == SourceBehavior::MULTIPLE) {
		return nullopt;
	}
	SearchCandidate result;
	result.physical_operator = definition->family;
	result.expression = expression;
	result.op = definition;
	result.children = children;
	RequestProgress scratch;
	auto &progress = resume ? *resume : scratch;
	auto &layout = progress.slots;
	inputs.PrepareOutputLayout(expression, layout, work);
	auto &output_slots = *layout.outputs;
	properties.positional_input = positional;
	auto pricing = definition->PrepareCost(scalar);
	cbo::RequestCostInputs request_inputs {query.context,
	                                       query.memo,
	                                       query.statistics,
	                                       query.sources,
	                                       expression,
	                                       query.metadata,
	                                       scalar,
	                                       required,
	                                       environment,
	                                       work,
	                                       [&]() { query.GetVersion(); },
	                                       *definition,
	                                       output_slots,
	                                       layout.child_slots,
	                                       progress.representative_input};
	if (pricing && !progress.request_cost) {
		progress.request_cost = pricing->StartRequest();
	}
	if (progress.request_cost && !progress.request_cost->Derive(request_inputs, output_slots, properties)) {
		return nullopt;
	}
	inputs.PrepareChildRequests(children, layout, work);
	if (!properties_task.PrepareProperties(result, std::move(properties), request_inputs, progress, bool(resume))) {
		return nullopt;
	}
	auto estimate = query.statistics.GetExpressionEstimate(expression);
	result.cost.output = EstimateRelation(estimate);
	const auto rows = result.cost.output.global_rows;
	result.cost.topology = environment.topology;
	auto &cost_inputs = resume ? progress.cost_inputs : result.cost.inputs;
	while (cost_inputs.size() < children.size()) {
		auto child = children[cost_inputs.size()];
		work.Step();
		if (progress.request_cost && progress.request_cost->NeedsColumns()) {
			progress.representative_input = query.statistics.GetGroupStatisticsSnapshot(child);
			const auto child_rows = double(progress.representative_input->estimated_rows);
			cost_inputs.push_back({child_rows, child_rows, progress.representative_input->width_bytes,
			                       !progress.representative_input->rows.IsValid(),
			                       progress.representative_input->has_variable_width});
		} else {
			cost_inputs.push_back(RepresentativeRelation(child));
		}
	}

	if (resume) {
		result.cost.inputs = cost_inputs;
	}
	result.cost.extra_cpu_work =
	    MinValue(std::numeric_limits<double>::max(),
	             double(expression_count) *
	                 (result.cost.inputs.empty() ? result.cost.output.local_rows : result.cost.inputs[0].local_rows));
	definition->ConfigureCost(result.cost);
	shared_ptr<const cbo::FamilyParameters> request_parameters;
	if (progress.request_cost && !progress.request_cost->Quote(request_inputs, result.cost, request_parameters)) {
		return nullopt;
	}
	if (progress.request_cost) {
		if (auto bound = progress.request_cost->Bind()) {
			pricing = std::move(bound);
		}
	}
	if (pricing) {
		result.cost.extra_cpu_work = pricing->ExpressionWork(result.cost);
	}
	if (version != query.GetMemoVersion()) {
		throw InternalException("Memo changed during native physical candidate registration");
	}
	PendingRecipe completion(std::move(result), estimate.estimated_rows);
	completion.program = std::move(request_parameters);
	completion.expression_count = expression_count;
	completion.pricing = std::move(pricing);
	return builder.CompleteCandidate(std::move(completion), implementation, required, environment, work,
	                                 resume ? &resume->completion : nullptr, resume ? &resume->slots.walk : nullptr);
}

} // namespace cbo
} // namespace duckdb
