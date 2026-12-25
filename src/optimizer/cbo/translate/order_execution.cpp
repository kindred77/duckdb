#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "selection_bindings.hpp"
#include "duckdb/common/reference_map.hpp"
#include "duckdb/optimizer/cbo/translate/order_mapping.hpp"
#include "binding_validation.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/operator/join/physical_join.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/top_key_plan.hpp"
#include "duckdb/execution/top_n_plan.hpp"
#include "duckdb/optimizer/group_by_top_key.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_top_key_filter.hpp"
#include "duckdb/planner/operator/logical_sample.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct SelectedBoundaryNode {
	reference<cbo::PhysicalExpression> selected;
	reference<LogicalOperator> logical;
	TopNStrategy strategy = TopNStrategy::HEAP;
};

struct SelectedBounds final : TypedPhysicalBinding<SelectedBounds> {
	reference_map_t<const LogicalTopKeyFilter, SelectedBoundaryNode> top_keys;
	vector<SelectedBoundaryNode> top_ns;
	void Bind(ClientContext &context, LogicalOperator &logical, const std::function<void()> &checkpoint) {
		if (!top_keys.empty()) {
			vector<NativeTopKeyPair> pairs;
			if (!GroupByTopKey::DescribeExistingPairs(logical, pairs, checkpoint, false)) {
				throw InternalException("Selected native graph contains an unpaired TopKey filter");
			}
			for (auto &pair : pairs) {
				checkpoint();
				auto &entry = top_keys.at(*pair.filter);
				auto &filter = entry.logical.get().Cast<LogicalTopKeyFilter>();
				auto program = make_shared_ptr<NativeTopKeyRecipe>(context, filter, pair.dynamic_filter_candidate);
				program->Bind(context, filter);
				NativeBinding(entry.selected.get()).Set(std::move(program));
			}
		}
		for (auto &entry : top_ns) {
			checkpoint();
			auto &top = entry.logical.get().Cast<LogicalTopN>();
			auto program = make_shared_ptr<NativeTopNRecipe>(context, top, entry.strategy);
			program->Bind(context, top);
			NativeBinding(entry.selected.get()).Set(std::move(program));
		}
	}
};
void ValidateTopKeyPairs(ClientContext &context, LogicalOperator &logical) {
	vector<NativeTopKeyPair> pairs;
	if (!GroupByTopKey::DescribeExistingPairs(
	        logical, pairs, [&]() { context.InterruptCheck(); }, false)) {
		throw InternalException("Native physical graph contains an unpaired TopKey filter");
	}
}

struct OrderExecution final : TypedPhysicalBinding<OrderExecution> {
	vector<idx_t> positions;
};
class OrderEmitter final : public NativeExecutionMapping {
public:
	void Extract(const ExtractedOccurrence &occurrence) const override {
		if (occurrence.selection.enforcer) {
			const auto keys = occurrence.recipe.EnforcedKeys();
			if (!keys || keys->size() != occurrence.recipe.enforced_order.keys.size()) {
				throw InternalException("Selected native ORDER lost its normalized keys");
			}
			for (const auto &key : *keys) {
				occurrence.budget.RecordMandatoryWork();
				NativeBinding(occurrence.node).enforced_keys.push_back(key.Copy());
			}
		}
	}
	void BindEnforcer(const EnforcedOccurrence &occurrence) const override {
		auto &node = occurrence.node;
		auto &budget = occurrence.budget;
		auto &specification = occurrence.recipe.enforced_order;
		auto &mapping = occurrence.mapping;
		if (NativeBinding(node).implementation != NativePhysicalImplementation::ORDER ||
		    specification.keys.size() != NativeBinding(node).enforced_keys.size()) {
			throw InternalException("Native selected order has invalid keys");
		}
		const auto &input = *node.children[0];

		for (idx_t i = 0; i < NativeBinding(node).enforced_keys.size(); i++) {
			budget.RecordMandatoryWork();
			auto &key = NativeBinding(node).enforced_keys[i];
			const auto source_slot = specification.keys[i].slot;
			const auto position = input.output_positions.at(mapping.GetTarget(source_slot));
			ExpressionIterator::VisitExpressionClassMutable(
			    key.expression, ExpressionClass::BOUND_COLUMN_REF, [&](unique_ptr<Expression> &expression) {
				    budget.RecordMandatoryWork();
				    auto &column = expression->Cast<BoundColumnRefExpression>();
				    if (column.Depth() ||
				        column.Binding() != ColumnBinding(TableIndex(0), ProjectionIndex(source_slot))) {
					    throw InternalException("Invalid normalized native selection sort binding");
				    }
				    expression = column.WithBinding(input.bound_outputs.at(position));
			    });
		}
		NativeBinding(node).local_operator = make_uniq<LogicalOrder>(std::move(NativeBinding(node).enforced_keys));
		node.bound_outputs = NativeRuleFragment::ResolveLocalLayout(
		    *NativeBinding(node).local_operator, {{NativeBinding(input).local_operator->types, input.bound_outputs}});
		node.output_positions = input.output_positions;
		NativeBinding(node).local_operator->SetEstimatedCardinality(node.estimated_cardinality);
	}

	void Seal(ClientContext &, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &order = binding.local_operator->Cast<LogicalOrder>();
		auto width = NativeBinding(*node.children.at(0)).local_operator->types.size();
		binding.Prepare<OrderExecution>().positions =
		    duckdb::PhysicalJoin::FillProjectionMap(width, order.projection_map);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &order = binding.local_operator->Cast<LogicalOrder>();
		auto &child = inputs.at(0).get();

		return BuildNativeOrder(generator, order, child, std::move(binding.Execution<OrderExecution>().positions));
	}
};

template <class LOGICAL, class RECIPE, TopNStrategy STRATEGY = TopNStrategy::HEAP>
class TopEmitter final : public NativeExecutionMapping {
public:
	void Extract(const ExtractedOccurrence &occurrence) const override {
		auto &bounds = occurrence.bindings.Pass<SelectedBounds>();
		auto &node = occurrence.node;
		auto &logical = *NativeBinding(node).local_operator;
		if constexpr (std::is_same<LOGICAL, LogicalTopKeyFilter>::value) {
			bounds.top_keys.emplace(logical.Cast<LogicalTopKeyFilter>(), SelectedBoundaryNode {node, logical});
		} else {
			bounds.top_ns.push_back({node, logical, STRATEGY});
			node.warn_unordered_offset = logical.Cast<LogicalTopN>().warn_unordered_offset;
		}
	}

	void ValidateLocal(BindingValidation &validation, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		if constexpr (std::is_same<LOGICAL, LogicalTopKeyFilter>::value) {
			SelectedProgram<RECIPE>(node, "Missing frozen native TopKey program")
			    .Validate(validation.context, logical.Cast<LOGICAL>());
			validation.CheckGraph(ValidateTopKeyPairs);
		} else {
			SelectedProgram<RECIPE>(node, "Missing frozen native TopN program")
			    .Validate(validation.context, logical.Cast<LOGICAL>());
		}
	}
	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return binding.Require<RECIPE>()->Build(context, generator, binding.local_operator->Cast<LOGICAL>(),
		                                        inputs.at(0).get());
	}
};

struct WindowExecution final : TypedPhysicalBinding<WindowExecution> {
	NativeWindowPlan plan;
};
class WindowEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &, PhysicalExpression &node, LogicalOperator &logical) const override {
		auto &program = NativeBinding(node).Prepare<WindowExecution>().plan;
		program = SelectedProgram<NativeWindowRecipe>(node, "Missing frozen native Window program").Copy();
		if (program.child_types != logical.children[0]->types || program.output_types != logical.types) {
			throw InternalException("Frozen native Window program has a different input or output schema");
		}
	}

	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return BuildNativeWindowPlan(context, generator, inputs.at(0).get(),
		                             std::move(binding.Execution<WindowExecution>().plan),
		                             binding.local_operator->estimated_cardinality);
	}
};

struct SampleExecution final : TypedPhysicalBinding<SampleExecution> {
	NativeSamplePlan plan;
};
class SampleEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &, PhysicalExpression &node, LogicalOperator &op) const override {
		auto &binding = NativeBinding(node);
		auto &program = binding.Prepare<SampleExecution>().plan;
		program = SelectedProgram<NativeSampleRecipe>(node, "Missing frozen native SAMPLE program").Copy();
		auto implementation = binding.implementation;
		auto &logical = op.Cast<LogicalSample>();
		if (program.scan_pushdown != (implementation == NativePhysicalImplementation::SAMPLE_SCAN)) {
			throw InternalException("Native sampling scan recipe has a different implementation");
		}
		auto &options = *logical.sample_options;
		if (!program.options || program.options->method != options.method ||
		    program.options->sample_size != options.sample_size ||
		    program.options->is_percentage != options.is_percentage || program.options->seed != options.seed ||
		    program.options->repeatable != options.repeatable) {
			throw InternalException("Frozen native SAMPLE program has different options");
		}
	}

	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return BuildNativeSamplePlan(context, generator, inputs.at(0).get(),
		                             std::move(binding.Execution<SampleExecution>().plan),
		                             binding.local_operator->estimated_cardinality);
	}
};
} // namespace
const ExecutionMapping &OrderMapping() {
	static const NoDestructor<OrderEmitter> mapping;
	return *mapping;
}
const ExecutionMapping &TopNMapping() {
	static const NoDestructor<TopEmitter<LogicalTopN, NativeTopNRecipe>> mapping;
	return *mapping;
}
const ExecutionMapping &BucketTopNMapping() {
	static const NoDestructor<TopEmitter<LogicalTopN, NativeTopNRecipe, TopNStrategy::BUCKET>> mapping;
	return *mapping;
}
const ExecutionMapping &TopKeyMapping() {
	static const NoDestructor<TopEmitter<LogicalTopKeyFilter, NativeTopKeyRecipe>> mapping;
	return *mapping;
}
const ExecutionMapping &WindowMapping() {
	static const NoDestructor<WindowEmitter> mapping;
	return *mapping;
}
const ExecutionMapping &SampleMapping() {
	static const NoDestructor<SampleEmitter> mapping;
	return *mapping;
}

} // namespace cbo
} // namespace duckdb
