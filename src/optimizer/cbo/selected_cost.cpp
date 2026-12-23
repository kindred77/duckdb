#include "selected_cost.hpp"

namespace duckdb {
namespace cbo {

struct SelectedCostJob final : QuoteState {
	CostContextId id;
	optional_ptr<SearchBudget> budget;
	shared_ptr<const NativeCandidateParameters> base;
	shared_ptr<const NativeStatisticsSnapshot> statistics;
	shared_ptr<const NativeStatisticsSnapshot> baseline;
	vector<shared_ptr<const CostContext>> children;
	FinalizedCandidate result;
	OptimizationInputs bindings;
	unique_ptr<cbo::CostPreparationTask> pricing;
	shared_ptr<const cbo::FamilyParameters> program;
	RegistrationProgress registration;
	idx_t next_child = 0;
	bool started = false;
	bool ready = false;
};

class SelectedQuote final : public QuoteProgram {
public:
	SelectedQuote(SearchSnapshot &query, RecipeCatalog &recipes, const SearchCandidate &candidate,
	              NativePhysicalImplementation implementation, const SearchEnvironment &environment,
	              double expression_work, shared_ptr<const CostProgram> pricing)
	    : query(query), recipes(recipes), version(query.GetMemoVersion()), base(NativeParameters(candidate.parameters)),
	      cost(candidate.cost), properties(candidate.properties), implementation(implementation),
	      environment(environment), expression_work(expression_work), pricing(std::move(pricing)) {
	}
	optional<FinalizedCandidate> Evaluate(const CostContext &owner, SearchBudget &budget, bool initial,
	                                      unique_ptr<QuoteState> &finalization) const override {
		NativeCandidateWork work {budget, initial};
		const bool resumable =
		    !initial && owner.id.IsValid() && budget.HasLocalLimit() && !budget.HasThrowingWorkLimit();
		auto saved = initial ? nullptr : unique_ptr_cast<QuoteState, SelectedCostJob>(std::move(finalization));
		if (saved && (saved->id != owner.id || saved->budget.get() != &budget || saved->base != base ||
		              saved->statistics != owner.statistics || saved->baseline != owner.baseline_statistics ||
		              saved->children != owner.children || !(saved->bindings == owner.key.inputs))) {
			saved.reset();
		}
		SelectedCostJob scratch;
		auto &cursor = saved ? *saved : scratch;
		auto finish = [&](const NativeCandidateParameters &recipe) {
			auto &result = cursor.result;
			auto &program = cursor.program;
			const auto &estimate = result.statistics ? result.statistics->current : owner.statistics;
			BindNativeParameters(result, recipes.Register(recipe.expression, implementation, recipe.enforced_order,
			                                              estimate->GetCardinalityForPlan(), work, std::move(program),
			                                              recipe.physical_operator, cursor.registration));
			return std::move(result);
		};
		try {
			if (!cursor.started) {
				work.Step();
				cursor.result.cost = cost;
				cursor.started = true;
			} else {
				budget.CheckInterrupt();
				if (cursor.ready) {
					return finish(recipes.ValidateParameters(base, base->id));
				}
				auto inputs = std::move(cursor.result.cost.inputs);
				auto output = cursor.result.cost.output;
				cursor.result.cost = cost;
				cursor.result.cost.inputs = std::move(inputs);
				cursor.result.cost.output = output;
			}
			query.GetVersion();
			if (version != query.GetMemoVersion() || !owner.statistics || !owner.baseline_statistics ||
			    owner.children.size() != cost.inputs.size()) {
				throw InternalException("Stale or incomplete native cost statistics");
			}
			auto &result = cursor.result;
			if (!cursor.next_child) {
				result.cost.output = CostRelation::FromSingleHostStatistics(*owner.statistics);
			}
			auto rows = result.cost.output.global_rows;
			for (auto &i = cursor.next_child; i < owner.children.size(); i++) {
				work.Step();
				auto &child = owner.children[i];
				if (!child || !child->statistics || !child->baseline_statistics) {
					throw InternalException("Native cost statistics require the selected child pair");
				}
				if (!std::isfinite(child->cost.global_rows) || child->cost.global_rows < 0 ||
				    !std::isfinite(child->cost.local_rows) || child->cost.local_rows < 0) {
					throw InternalException("Invalid selected child row estimate");
				}
				result.cost.inputs[i] = child->SelectedRelation();
				result.cost.output.has_unknown_rows =
				    result.cost.output.has_unknown_rows || result.cost.inputs[i].has_unknown_rows;
			}
			{
				vector<reference<const DerivedProperties>> properties;
				for (auto &child : owner.children) {
					properties.push_back(child->properties);
				}
				result.properties = this->properties->Derive(owner.key.required, properties);
			}
			auto units = result.cost.inputs.empty() ? rows : result.cost.inputs[0].local_rows;
			result.cost.extra_cpu_work = pricing
			                                 ? pricing->ExpressionWork(result.cost)
			                                 : MinValue(std::numeric_limits<double>::max(), expression_work * units);
			const auto &recipe = recipes.ValidateParameters(base, base->id);
			auto &program = cursor.program;
			if (owner.enforcer && recipe.estimated_cardinality == owner.statistics->GetCardinalityForPlan()) {
				BindNativeParameters(result, base);
				return std::move(result);
			}
			if (pricing && !cursor.pricing) {
				cursor.pricing = pricing->Start();
			}
			if (cursor.pricing) {
				cbo::SelectedCostInputs inputs {
				    query.context,
				    query.memo.GetOperatorSnapshot(recipe.expression).GetOperator(),
				    work,
				    query.memo,
				    owner,
				    query.sources,
				    query.metadata,
				    result,
				    recipe.parameters,
				    query.selected_layouts,
				    environment,
				    [&](idx_t slot, Memo::SlotMappingProgress &mapping) {
					    return query.metadata.GetFunctionInputColumns(recipe.expression, work, *owner.children.at(slot),
					                                                  mapping, slot);
				    },
				    program,
				    [&](const CostContext &child) { return recipes.Parameters(child).physical_operator; },
				    [&](idx_t slot, Memo::SlotMappingProgress &mapping) {
					    return query.metadata.FunctionInputRelation(recipe.expression, work, *owner.children.at(slot),
					                                                slot, mapping);
				    },
				    [&]() {
					    query.GetVersion();
				    }};
				if (!cursor.pricing->Apply(inputs, result.cost)) {
					return nullopt;
				}
			}
			if (!program) {
				program = recipe.parameters;
			}
			// Registration may suspend after the parameter program has taken ownership of the expressions.
			cursor.ready = true;
			return finish(recipe);
		} catch (const NativeCandidateBudgetExhausted &) {
			if (resumable) {
				if (!saved) {
					saved = make_uniq<SelectedCostJob>(std::move(scratch));
					saved->id = owner.id;
					saved->budget = budget;
					saved->base = base;
					saved->statistics = owner.statistics;
					saved->baseline = owner.baseline_statistics;
					saved->children = owner.children;
				}
				saved->bindings = owner.key.inputs;
				finalization = std::move(saved);
			}
			return nullopt;
		}
	}

private:
	SearchSnapshot &query;
	RecipeCatalog &recipes;
	SearchSnapshot::MemoVersion version;
	shared_ptr<const NativeCandidateParameters> base;
	CostInput cost;
	shared_ptr<const PropertyDerivation> properties;
	NativePhysicalImplementation implementation;
	SearchEnvironment environment;
	double expression_work;
	shared_ptr<const CostProgram> pricing;
};
void SelectedCost::FinalizePlanCost(SearchCandidate &candidate, NativePhysicalImplementation implementation,
                                    double expression_work, const SearchEnvironment &environment,
                                    NativeCandidateWork &work, shared_ptr<const cbo::CostProgram> pricing) {
	work.Step();
	candidate.derive_plan_statistics = !pricing || !pricing->DerivesStatistics();
	candidate.pricing = CostEvaluation(make_shared_ptr<SelectedQuote>(
	    query, recipes, candidate, implementation, environment, expression_work, std::move(pricing)));
}
} // namespace cbo
} // namespace duckdb
