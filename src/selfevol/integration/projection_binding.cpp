#include "duckdb/selfevol/common/connection_keys.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/lowering/projection_lowering.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/common/types/data_chunk.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/common/vector/string_vector.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *PROJECTION_KEY = connection_keys::PROJECTION_BINDING;
const char PROJECTION_TAG = 0;
class ProjectionExperimentState final : public ClientContextState {
public:
	explicit ProjectionExperimentState(shared_ptr<const ProjectionKernel> code_p) : code(std::move(code_p)) {
	}
	const void *GetStateTag() const override {
		return &PROJECTION_TAG;
	}
	shared_ptr<const ProjectionKernel> code;
	FusionMode mode = FusionMode::OFF;
};

} // namespace

void ProjectionExperiment::Enable(ClientContext &context, shared_ptr<const ProjectionKernel> code) {
	if (!code || !code->Graph().IsScalarRegion()) {
		throw InvalidInputException("Unsupported projection program");
	}
	auto state = make_shared_ptr<ProjectionExperimentState>(std::move(code));
	auto registered = context.GetContext().GetRegisteredState().GetOrInsert(PROJECTION_KEY, state);
	if (registered.get() != state.get()) {
		throw InvalidInputException("Projection experiment already registered");
	}
}
#ifdef SELFEVOL_TEST_HOOKS
namespace test_hooks {
DUCKDB_API void EnableFusion(ClientContext &context, FusionMode mode) {
	auto state = make_shared_ptr<ProjectionExperimentState>(nullptr);
	state->mode = mode;
	if (context.GetContext().GetRegisteredState().GetOrInsert(PROJECTION_KEY, state) != state) {
		throw InvalidInputException("Projection experiment already registered");
	}
}
} // namespace test_hooks
#endif


FusionMode ProjectionExperiment::Fusion(ClientContext &context) {
	auto mode = FusionMode::OFF;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &PROJECTION_TAG) {
			mode = s.Cast<ProjectionExperimentState>().mode;
		}
	});
	return mode;
}

void ProjectionExperiment::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    PROJECTION_KEY, [](ClientContextState &s) { return s.GetStateTag() == &PROJECTION_TAG; });
}

static shared_ptr<const ProjectionKernel> ActiveProjection(ClientContext &context) {
	shared_ptr<const ProjectionKernel> code;
	context.GetContext().GetRegisteredState().ForEachState([&](ClientContextState &s) {
		if (s.GetStateTag() == &PROJECTION_TAG) {
			code = s.Cast<ProjectionExperimentState>().code;
		}
	});
	return code;
}

bool ProjectionExperiment::Active(ClientContext &context) {
	return ActiveProjection(context) != nullptr;
}

vector<unique_ptr<Expression>> ProjectionExperiment::Singleton(const PhysicalColumnDataScan &scan) {
	return ProjectionLowering::Singleton(scan);
}

unique_ptr<ProjectionBinding> ProjectionExperiment::BindCounts(ClientContext &context,
                                                               const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() < 2 || aggregates.size() > Program::MAX_OUTPUTS || !ActiveProjection(context)) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> predicates;
	auto builtin = GetBuiltinAggregateFunction(context, "count_star", {});
	for (auto &entry : aggregates) {
		auto &agg = entry->Cast<BoundAggregateExpression>();
		auto &fn = agg.Function();
		auto &filter = agg.GetFilter();
		if (!filter || !filter->IsConsistent() || filter->CanThrow() || filter->IsVolatile() || agg.IsDistinct() ||
		    agg.GetOrderBys() || agg.BindInfo() || !agg.GetChildren().empty() || fn.GetDefinition() != builtin ||
		    fn.GetStateClusterUpdateCallback() != builtin->GetStateClusterUpdateCallback() ||
		    fn.GetStateUpdateCallback() != builtin->GetStateUpdateCallback() ||
		    fn.GetStateCombineCallback() != builtin->GetStateCombineCallback() ||
		    fn.GetStateFinalizeCallback() != builtin->GetStateFinalizeCallback()) {
			return nullptr;
		}
		predicates.push_back(filter->Copy());
	}
	auto binding = Bind(context, predicates);
	if (!binding || !binding->region || binding->outputs.size() != predicates.size()) {
		return nullptr;
	}
	return binding;
}
unique_ptr<ProjectionBinding> ProjectionExperiment::BindResidual(ClientContext &context, const Expression &predicate,
                                                                 vector<idx_t> &widen) {
	auto code = ActiveProjection(context);
	if (!code || predicate.GetReturnType() != LogicalType::BOOLEAN || !code->Graph().IsScalarRegion()) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> expressions;
	bool wide = ProjectionPrograms::Classify(code->Graph()) == ProjectionKind::WIDE_PRODUCT;
	expressions.push_back(
	    ExpressionIterator::PreorderReplace(predicate.Copy(), [&](const Expression &expr) -> unique_ptr<Expression> {
		    vector<idx_t> refs;
		    if (!wide || !ProjectionLowering::BindCast(expr, LogicalType::INTEGER, LogicalType::BIGINT, refs)) {
			    return nullptr;
		    }
		    widen.push_back(refs.front());
		    return make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, refs.front());
	    }));
	auto binding = ProjectionLowering::Describe(context, expressions);
	if (!binding || !binding->region || !code->Graph().Matches(*binding->region) || binding->outputs.size() != 1 ||
	    binding->masked_payload.IsValid()) {
		return nullptr;
	}
	return make_uniq<ProjectionBinding>(std::move(*binding), std::move(code));
}

unique_ptr<ProjectionBinding> ProjectionExperiment::Bind(ClientContext &context,
                                                         const vector<unique_ptr<Expression>> &expressions) {
	auto code = ActiveProjection(context);
	if (!code) {
		return nullptr;
	}
	auto binding = ProjectionLowering::Describe(context, expressions);
	if (!binding || !code->Graph().Matches(binding->Graph())) {
		// A packed key can be reused independently of other pure outputs.
		if (!binding || binding->outputs.size() < 2) {
			return nullptr;
		}
		const auto kind = ProjectionPrograms::Classify(code->Graph());
		if (kind != ProjectionKind::DOUBLE_BANDS && kind != ProjectionKind::PACKED_BANDS &&
		    kind != ProjectionKind::DATE_BANDS) {
			return nullptr;
		}
		for (auto pos : binding->outputs) {
			if (expressions[pos]->GetReturnType() != LogicalType::UHUGEINT) {
				continue;
			}
			vector<unique_ptr<Expression>> single;
			single.push_back(expressions[pos]->Copy());
			auto part = ProjectionLowering::Describe(context, single);
			if (!part || !code->Graph().Matches(part->Graph())) {
				continue;
			}
			part->output = part->outputs.front() = pos;
			for (idx_t j = 0; j < expressions.size(); j++) {
				if (j != pos) {
					part->native_outputs.push_back(j);
				}
			}
			return make_uniq<ProjectionBinding>(std::move(*part), std::move(code));
		}
		return nullptr;
	}
	return make_uniq<ProjectionBinding>(std::move(*binding), std::move(code));
}

ProjectionObservation::ProjectionObservation(shared_ptr<PendingProjections> pending, ClientContext &context,
                                             const vector<unique_ptr<Expression>> &expressions)
    : pending(std::move(pending)) {
	// Describe limits computed outputs separately from pass-through columns.
	if (expressions.size() <= Program::MAX_INPUTS) {
		binding = ProjectionLowering::Describe(context, expressions);
	}
	if (binding) {
		pattern.computation = static_cast<uint8_t>(binding->kind);
		pattern.graph = binding->Graph();
	}
	pattern.count = MinValue<idx_t>(expressions.size(), ProjectionPattern::MAX_OUTPUTS);
	pattern.truncated = expressions.size() > pattern.count;
	for (idx_t i = 0; i < pattern.count; i++) {
		pattern.outputs[i] = ComputationPattern::Describe(*expressions[i]);
	}
}

} // namespace selfevol
} // namespace duckdb
