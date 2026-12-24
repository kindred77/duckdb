#include "duckdb/execution/asof_loop_plan.hpp"
#include "../engine/recursive_probe.hpp"
#include "duckdb/execution/recursive_probe_plan.hpp"
#include "duckdb/optimizer/cbo/translate/join_mapping.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/execution/join_projection.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/join/physical_asof_join.hpp"
#include "duckdb/execution/operator/join/physical_blockwise_nl_join.hpp"
#include "duckdb/execution/operator/join/physical_piecewise_merge_join.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/execution/operator/join/physical_positional_join.hpp"
#include "duckdb/execution/operator/scan/physical_positional_scan.hpp"
#include "duckdb/execution/operator/join/physical_iejoin.hpp"
#include "duckdb/execution/operator/join/physical_nested_loop_join.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct PreparedBinaryJoin final : TypedPhysicalBinding<PreparedBinaryJoin> {
	PreparedJoinOutput output;
	unique_ptr<Expression> condition;
};

template <class IMPL>
class ProjectedJoin final : public NativeExecutionMapping {
	static constexpr bool blockwise = std::is_same<IMPL, duckdb::PhysicalBlockwiseNLJoin>::value;

public:
	void Seal(ClientContext &, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		auto &prepared = binding.Prepare<PreparedBinaryJoin>();
		auto &local = *binding.local_operator;
		auto &left = NativeBinding(*node.children.at(0)).local_operator->types;
		auto &right = NativeBinding(*node.children.at(1)).local_operator->types;
		if constexpr (blockwise) {
			if (local.type == LogicalOperatorType::LOGICAL_ANY_JOIN) {
				auto &any = local.Cast<LogicalAnyJoin>();
				prepared.condition = std::move(any.condition);
				prepared.output = PreparedJoinOutput::Prepare(any, left, right, true, true);
				return;
			}
			prepared.condition = BindBlockwisePredicate(local.Cast<LogicalComparisonJoin>(), left.size());
		}
		auto &join = local.Cast<LogicalComparisonJoin>();
		bool expand_left =
		    !std::is_same<IMPL, duckdb::PhysicalNestedLoopJoin>::value || join.join_type != JoinType::MARK;
		prepared.output = PreparedJoinOutput::Prepare(join, left, right, expand_left,
		                                              !std::is_same<IMPL, duckdb::PhysicalAsOfJoin>::value);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &prepared = binding.Execution<PreparedBinaryJoin>();
		auto &local = *binding.local_operator;
		auto &left = inputs.at(0).get();
		auto &right = inputs.at(1).get();
		auto &output = prepared.output;
		if constexpr (blockwise) {
			auto &join = local.Cast<LogicalJoin>();
			output.Begin(join);
			auto &result = generator.Make<duckdb::PhysicalBlockwiseNLJoin>(
			    join, left, right, std::move(prepared.condition), join.join_type, join.estimated_cardinality);
			return output.Finish(generator, join, result);
		} else {
			auto &join = local.Cast<LogicalComparisonJoin>();
			output.Begin(join);
			if constexpr (std::is_same<IMPL, duckdb::PhysicalAsOfJoin>::value) {
				auto &result =
				    generator.Make<duckdb::PhysicalAsOfJoin>(join, left, right, vector<column_t>(), vector<column_t>());
				return output.Finish(generator, join, result);
			} else {
				auto &result =
				    generator.Make<IMPL>(context, join, left, right, std::move(join.conditions), join.join_type,
				                         join.estimated_cardinality, std::move(join.filter_pushdown));
				return output.Finish(generator, join, result);
			}
		}
	}
};

template <class IMPL>
class BinaryEmitter final : public NativeExecutionMapping {
public:
	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return IMPL::Build(context, generator, binding, inputs.at(0).get(), inputs.at(1).get());
	}
};
struct CrossProductEmitter {
	static duckdb::PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator,
	                                       NativePlanBinding &binding, duckdb::PhysicalOperator &left,
	                                       duckdb::PhysicalOperator &right) {
		auto &local = *binding.local_operator;
		return BuildNativeCrossProduct(generator, local.Cast<LogicalCrossProduct>(), left, right);
	}
};
struct IEEmitter {
	static duckdb::PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator,
	                                       NativePlanBinding &binding, duckdb::PhysicalOperator &left,
	                                       duckdb::PhysicalOperator &right) {
		auto &local = *binding.local_operator;
		if (!generator.recursive_cte_tables.empty()) {
			throw InternalException("Selected IEJoin cannot run inside a recursive CTE");
		}
		auto &join = local.Cast<LogicalComparisonJoin>();
		return generator.Make<duckdb::PhysicalIEJoin>(context, join, left, right, std::move(join.conditions),
		                                              join.join_type, join.estimated_cardinality,
		                                              std::move(join.filter_pushdown));
	}
};
struct AsOfExecution final : TypedPhysicalBinding<AsOfExecution> {
	AsOfExecution(const NativeAsOfLoopPlan &plan, LogicalComparisonJoin &op, const vector<LogicalType> &probe,
	              const vector<LogicalType> &build)
	    : fixed(plan, op, probe, build) {
	}
	PreparedAsOfLoop fixed;
};
class AsOfLoopEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &, PhysicalExpression &node, LogicalOperator &logical) const override {
		if (logical.children.size() != 2 || !logical.children[0]) {
			throw InternalException("Missing ASOF probe input");
		}
		ValidateAsOfLoopPlan(SelectedProgram<NativeAsOfLoopPlan>(node, "Missing ASOF loop plan"),
		                     logical.Cast<LogicalComparisonJoin>(), logical.children[0]->types.size());
	}
	void Seal(ClientContext &, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		binding.Prepare<AsOfExecution>(*binding.Require<NativeAsOfLoopPlan>(),
		                               binding.local_operator->Cast<LogicalComparisonJoin>(),
		                               NativeBinding(*node.children.at(0)).local_operator->types,
		                               NativeBinding(*node.children.at(1)).local_operator->types);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return binding.Execution<AsOfExecution>().fixed.Build(
		    context, generator, inputs.at(0).get(), inputs.at(1).get(), binding.local_operator->estimated_cardinality);
	}
};
struct PositionalScanEmitter {
	static duckdb::PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator,
	                                       NativePlanBinding &binding, duckdb::PhysicalOperator &left,
	                                       duckdb::PhysicalOperator &right) {
		auto &local = *binding.local_operator;
		if (!duckdb::PhysicalPositionalScan::IsSupportedInput(left) ||
		    !duckdb::PhysicalPositionalScan::IsSupportedInput(right)) {
			throw InternalException("Selected positional scan lost its direct inputs");
		}
		return generator.Make<duckdb::PhysicalPositionalScan>(local.types, left, right);
	}
};
struct PositionalJoinEmitter {
	static duckdb::PhysicalOperator &Build(ClientContext &context, PhysicalPlanGenerator &generator,
	                                       NativePlanBinding &binding, duckdb::PhysicalOperator &left,
	                                       duckdb::PhysicalOperator &right) {
		auto &local = *binding.local_operator;
		return generator.Make<duckdb::PhysicalPositionalJoin>(local.types, left, right, local.estimated_cardinality);
	}
};
struct ProbeExecution final : TypedPhysicalBinding<ProbeExecution> {
	PreparedRecursiveProbe plan;
};
class RecursiveKeyEmitter final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &, PhysicalExpression &node, LogicalOperator &) const override {
		SelectedProgram<RecursiveKeyMatch>(node, "Missing recursive probe key layout");
	}
	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &binding = NativeBinding(node);
		const auto &match = *binding.Require<RecursiveKeyMatch>();
		auto &fixed = binding.Prepare<ProbeExecution>();
		fixed.plan = PreparedRecursiveProbe::BindSelected(
		    context, binding.local_operator->Cast<LogicalComparisonJoin>(),
		    NativeBinding(*node.children.at(0)).local_operator->types,
		    NativeBinding(*node.children.at(1)).local_operator->types, match.distinct_idx, match.residuals);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &, PhysicalPlanGenerator &generator, PhysicalBinding &state,
	                                    const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		return binding.Execution<ProbeExecution>().plan.Build(
		    generator, binding.local_operator->Cast<LogicalComparisonJoin>(), inputs.at(0).get(), inputs.at(1).get());
	}
};
} // namespace
const ExecutionMapping &NestedLoopMapping() {
	static const NoDestructor<ProjectedJoin<duckdb::PhysicalNestedLoopJoin>> mapping;
	return *mapping;
}
const ExecutionMapping &CrossProductMapping() {
	static const NoDestructor<BinaryEmitter<CrossProductEmitter>> mapping;
	return *mapping;
}
const ExecutionMapping &BlockwiseMapping() {
	static const NoDestructor<ProjectedJoin<duckdb::PhysicalBlockwiseNLJoin>> mapping;
	return *mapping;
}
const ExecutionMapping &PiecewiseMapping() {
	static const NoDestructor<ProjectedJoin<duckdb::PhysicalPiecewiseMergeJoin>> mapping;
	return *mapping;
}
const ExecutionMapping &IEMapping() {
	static const NoDestructor<BinaryEmitter<IEEmitter>> mapping;
	return *mapping;
}
const ExecutionMapping &AsOfMapping() {
	static const NoDestructor<ProjectedJoin<duckdb::PhysicalAsOfJoin>> mapping;
	return *mapping;
}
const ExecutionMapping &AsOfLoopMapping() {
	static const NoDestructor<AsOfLoopEmitter> mapping;
	return *mapping;
}
const ExecutionMapping &PositionalScanMapping() {
	static const NoDestructor<BinaryEmitter<PositionalScanEmitter>> mapping;
	return *mapping;
}
const ExecutionMapping &PositionalJoinMapping() {
	static const NoDestructor<BinaryEmitter<PositionalJoinEmitter>> mapping;
	return *mapping;
}
const ExecutionMapping &RecursiveKeyMapping() {
	static const NoDestructor<RecursiveKeyEmitter> mapping;
	return *mapping;
}
} // namespace cbo
} // namespace duckdb
