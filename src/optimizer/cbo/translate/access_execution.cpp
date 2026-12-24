#include "selection_bindings.hpp"
#include "duckdb/optimizer/cbo/translate/access_mapping.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/execution/operator/scan/physical_dummy_scan.hpp"
#include "duckdb/execution/operator/scan/physical_empty_result.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/operator/list.hpp"

namespace duckdb {
namespace cbo {
const cbo::PhysicalExpression &StagedFilterSource(const cbo::PhysicalExpression &node) {
	reference<const cbo::PhysicalExpression> source = *node.children[0];
	while (NativeBinding(source.get()).implementation == NativePhysicalImplementation::PROJECTION &&
	       source.get().children.size() == 1) {
		source = *source.get().children[0];
	}
	if (NativeBinding(source.get()).implementation != NativePhysicalImplementation::TABLE_SCAN) {
		throw InternalException("Staged Filter lost its selected ordinary scan");
	}
	return source.get();
}

namespace {
struct ScanExecution final : cbo::TypedPhysicalBinding<ScanExecution> {
	explicit ScanExecution(LogicalGet &get) : source(get), scan(PrepareNativeScan(get)) {
	}
	reference<LogicalGet> source;
	unique_ptr<NativeScanBinding> scan;
	bool empty_output = false;
};
struct FilterExecution final : cbo::TypedPhysicalBinding<FilterExecution> {
	NativeFilterBinding filter;
};

class ScanEmitter : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		if (binding.implementation == NativePhysicalImplementation::TABLE_SCAN) {
			const auto scan = binding.Find<TableScanPlan>();
			if ((scan && *scan) || (!scan && binding.parameters)) {
				throw InternalException("Unexpected frozen program on a normal native scan");
			}

			return;
		}

		const auto &program = SelectedProgram<TableScanPlan>(node, "Missing frozen staged source program");
		if (binding.implementation == NativePhysicalImplementation::STAGED_FILTER) {
			if (!program.compact_output || program.final_columns.size() != logical.types.size()) {
				throw InternalException("Staged Filter has no frozen final source projection");
			}
			StagedFilterSource(node);
		}
		preflight.BeforeResolution(
		    [&program, &logical, &context = preflight.context]() { program.Bind(context, logical); });
	}

	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();

		auto &fixed = binding.Execution<ScanExecution>();
		auto &scan = EmitNativeScan(generator, fixed.source.get(), *fixed.scan);
		if (fixed.empty_output) {
			// An empty native projection otherwise means identity.
			scan.types.clear();
		}
		return scan;
	}
};
class ScanAccess final : public ScanEmitter {
public:
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);

		binding.Prepare<ScanExecution>(binding.local_operator->Cast<LogicalGet>());
	}
};
class StagedFilterAccess final : public ScanEmitter {
public:
	bool CoversInputs() const override {
		return true;
	}
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &get = NativeBinding(StagedFilterSource(node)).local_operator->Cast<LogicalGet>();
		if (!get.function.projection_pushdown) {
			throw InternalException("Staged source requires native projection support");
		}
		get.projection_ids.clear();
		for (auto index : binding.Require<TableScanPlan>()->final_columns) {
			get.projection_ids.emplace_back(index);
		}
		get.types = binding.local_operator->types;
		get.estimated_cardinality = binding.local_operator->estimated_cardinality;
		auto &fixed = binding.Prepare<ScanExecution>(get);
		fixed.empty_output = binding.local_operator->types.empty();
		auto &scan = *fixed.scan;
		if (fixed.empty_output && (scan.project || !scan.residual.empty())) {
			throw InternalException("Zero-output staged Filter requires a direct native source");
		}
	}
};
class FilterAccess final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		if (NativeBinding(node).Find<FilterImplementation>()) {
			SelectedProgram<FilterImplementation>(node, "Missing selected filter program");
		} else {
			NativeExecutionMapping::ValidateLocal(preflight, node, logical);
		}
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &filter = binding.local_operator->Cast<LogicalFilter>();
		auto choice = binding.Find<cbo::FilterImplementation>();
		auto &fixed = binding.Prepare<FilterExecution>().filter;
		fixed = PrepareNativeFilter(filter, choice != nullptr);
		if (choice) {
			vector<unique_ptr<Expression>> terms;
			for (auto &expr : filter.expressions) {
				terms.push_back(expr->Copy());
			}
			auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
			fixed.selected = (*choice)->bind(context, *predicate);
			if (!fixed.selected) {
				throw InvalidInputException("Selected filter binding unavailable");
			}
		}
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();

		return BuildNativeFilter(context, generator, binding.local_operator->Cast<LogicalFilter>(), inputs.at(0).get(),
		                         binding.Execution<FilterExecution>().filter);
	}
};
class ProjectionAccess final : public NativeExecutionMapping {
public:
	void Extract(const ExtractedOccurrence &occurrence) const override {
		NativeBinding(occurrence.node).Prepare<ProjectionExecution>().omit =
		    occurrence.selection.input.operation == CostOperation::PASS_THROUGH;
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &fixed = binding.Prepare<ProjectionExecution>();
		auto &projection = binding.local_operator->Cast<LogicalProjection>();
		auto &input = *node.children.at(0);
		auto omit = CanOmitNativeProjection(projection, NativeBinding(input).local_operator->types);
		if (fixed.omit && *fixed.omit != omit) {
			throw InternalException("Selected projection changed its priced layout before sealing");
		}
		fixed.omit = omit;
		if (!omit) {
			auto rows = input.known_rows;
			fixed.register_operator =
			    cbo::BindProjection(context, projection.expressions,
			                        rows.IsValid() ? std::optional<double>(rows.GetIndex()) : std::nullopt);
		}
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();

		auto &fixed = binding.Execution<ProjectionExecution>();
		auto &child = inputs.at(0).get();
		if (*fixed.omit) {
			return child;
		}
		auto &local = *binding.local_operator;
		auto &projection = generator.Make<duckdb::PhysicalProjection>(local.types, std::move(local.expressions),
		                                                              local.estimated_cardinality);
		projection.children.emplace_back(child);
		if (fixed.register_operator) {
			fixed.register_operator(context, projection);
		}
		return projection;
	}
};
class LimitAccess final : public NativeExecutionMapping {
public:
	void Extract(const ExtractedOccurrence &occurrence) const override {
		const auto &plan = occurrence.selection;
		if (plan.children.size() != 1 || !plan.children[0]) {
			throw InternalException("Selected LIMIT diagnostic has an invalid child");
		}
		occurrence.node.warn_unordered_offset =
		    NativeBinding(occurrence.node)
		        .local_operator->Cast<LogicalLimit>()
		        .RequiresOffsetOrderWarning(plan.children[0]->properties.preserve_source_order);
	}

	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();

		auto &limit = binding.local_operator->Cast<LogicalLimit>();
		auto &child = inputs.at(0).get();
		PhysicalPlanGenerator::ValidateLimitOffsetOrder(context, limit, child);
		auto &result = generator.Make<duckdb::PhysicalStreamingLimit>(
		    limit.types, std::move(limit.limit_val), std::move(limit.offset_val), limit.estimated_cardinality, false);
		result.children.emplace_back(child);
		return result;
	}
};
template <class OP>
class ConstantAccess final : public NativeExecutionMapping {
public:
	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();

		auto &local = *binding.local_operator;
		return generator.Make<OP>(local.types, local.estimated_cardinality);
	}
};
} // namespace
const ExecutionMapping &ScanMapping() {
	static const NoDestructor<ScanAccess> mapping;
	return *mapping;
}
const ExecutionMapping &StagedFilterMapping() {
	static const NoDestructor<StagedFilterAccess> mapping;
	return *mapping;
}
const ExecutionMapping &FilterMapping() {
	static const NoDestructor<FilterAccess> mapping;
	return *mapping;
}
const ExecutionMapping &ProjectionMapping() {
	static const NoDestructor<ProjectionAccess> mapping;
	return *mapping;
}
const ExecutionMapping &LimitMapping() {
	static const NoDestructor<LimitAccess> mapping;
	return *mapping;
}
const ExecutionMapping &DummyMapping() {
	static const NoDestructor<ConstantAccess<duckdb::PhysicalDummyScan>> mapping;
	return *mapping;
}
const ExecutionMapping &EmptyMapping() {
	static const NoDestructor<ConstantAccess<duckdb::PhysicalEmptyResult>> mapping;
	return *mapping;
}
} // namespace cbo
} // namespace duckdb
