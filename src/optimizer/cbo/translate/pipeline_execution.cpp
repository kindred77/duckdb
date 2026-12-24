#include "duckdb/optimizer/cbo/translate/access_mapping.hpp"
#include "duckdb/common/no_destructor.hpp"
#include "duckdb/common/enums/debug_vector_verification.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/execution/native_plan_helpers.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/execution/operator/helper/physical_verify_vector.hpp"
#include "duckdb/execution/operator/helper/physical_secure_view.hpp"
#include "duckdb/execution/operator/projection/physical_pivot.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/planner/operator/list.hpp"
#include "binding_validation.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"

namespace duckdb {
namespace cbo {
namespace {
struct TableInput final : TypedPhysicalBinding<TableInput> {
	idx_t cardinality = 0;
	DebugVectorVerification verification = DebugVectorVerification::NONE;
};
class TableInputMapping final : public NativeExecutionMapping {
public:
	bool RequiresInputLayout() const override {
		return true;
	}
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &get = logical.Cast<LogicalGet>();
		SelectedProgram<NativeTableInOutInputPlan>(node, "Missing frozen native table-in-out input projection")
		    .Validate(get.children[0]->types, get.input_table_types);
		preflight.independent_inputs.emplace_back(*get.children[0]);
	}

	void Seal(ClientContext &context, PhysicalExpression &node) const override {
		auto &fixed = NativeBinding(node).Prepare<TableInput>();
		fixed.cardinality = NativeBinding(*node.children.at(0)).local_operator->estimated_cardinality;
		fixed.verification = NativeRootVerification(context);
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &binding = state.Get<NativePlanBinding>();
		auto &fixed = binding.Execution<TableInput>();
		auto &get = binding.local_operator->Cast<LogicalGet>();
		auto &input = inputs.at(0).get();
		input.estimated_cardinality = fixed.cardinality;
		auto &root = fixed.verification == DebugVectorVerification::NONE
		                 ? input
		                 : generator.Make<PhysicalVerifyVector>(input, fixed.verification);
		return BuildNativeTableInOut(context, generator, get, root, get.GetColumnIds(),
		                             binding.Require<NativeTableInOutInputPlan>());
	}
};
template <class OP>
class PipelineMapping final : public NativeExecutionMapping {
public:
	void ValidateLocal(BindingValidation &preflight, PhysicalExpression &node,
	                   LogicalOperator &logical) const override {
		auto &binding = NativeBinding(node);
		auto &context = preflight.context;
		if constexpr (std::is_same<OP, PhysicalPivot>::value) {
			NativeOperatorSnapshot::ValidateSupportedOperator(logical);
		}
		if (logical.type == LogicalOperatorType::LOGICAL_EXPRESSION_GET) {
			auto &values = logical.Cast<LogicalExpressionGet>();
			if (values.expressions.empty()) {
				throw InternalException("Native VALUES requires a nonempty row list");
			}
			for (auto &row : values.expressions) {
				if (row.size() != values.expr_types.size()) {
					throw InternalException("Native VALUES row has a different width");
				}
				for (idx_t i = 0; i < row.size(); i++) {
					context.InterruptCheck();
					if (!row[i]->GetReturnType().EqualsIncludingCollation(values.expr_types[i])) {
						throw InternalException("Native VALUES expression has an incompatible type");
					}
				}
			}
			if (binding.implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN &&
			    (NativeBinding(*node.children[0]).implementation != NativePhysicalImplementation::DUMMY_SCAN ||
			     !values.IsFoldable())) {
				throw InternalException("Native folded VALUES requires foldable rows and a dummy input");
			}
		}
		if (logical.type == LogicalOperatorType::LOGICAL_CHUNK_GET) {
			NativeOperatorSnapshot::ValidateSupportedOperator(logical);
		}
		if (logical.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			if (binding.parameters) {
				throw InternalException("Unexpected frozen program on a native CTE consumer");
			}
			preflight.CheckGraph(ValidateCTEScopes);
			return;
		}
		NativeExecutionMapping::ValidateLocal(preflight, node, logical);
	}

	void Seal(ClientContext &, PhysicalExpression &) const override {
	}
	duckdb::PhysicalOperator &Translate(ClientContext &context, PhysicalPlanGenerator &generator,
	                                    PhysicalBinding &state, const Inputs &inputs) const override {
		auto &local = *state.Get<NativePlanBinding>().local_operator;
		if constexpr (std::is_same<OP, PhysicalColumnScan>::value) {
			auto &op = local.Cast<LogicalColumnDataGet>();
			return generator.Make<duckdb::PhysicalColumnDataScan>(op.types, PhysicalOperatorType::COLUMN_DATA_SCAN,
			                                                      op.estimated_cardinality, std::move(op.collection),
			                                                      op.GetColumnIds());
		} else if constexpr (std::is_same<OP, PhysicalCTEReference>::value) {
			auto &ref = local.Cast<LogicalCTERef>();
			if (!generator.materialized_ctes.count(ref.cte_index) &&
			    !generator.recursive_cte_tables.count(ref.cte_index)) {
				throw InternalException("Selected native CTE consumer lost its producer");
			}
			return generator.BindCTEReference(ref);
		} else if constexpr (std::is_same<OP, PhysicalRuntimeValues>::value ||
		                     std::is_same<OP, PhysicalFoldedValues>::value) {
			return generator.BuildValues(local.Cast<LogicalExpressionGet>(), inputs.at(0).get(),
			                             std::is_same<OP, PhysicalFoldedValues>::value);
		} else if constexpr (std::is_same<OP, PhysicalSecureView>::value) {
			auto &view = local.Cast<LogicalSecureView>();
			return generator.Make<duckdb::PhysicalSecureView>(inputs.at(0).get(), view.view_name, view.pushed_filters,
			                                                  view.estimated_cardinality);
		} else if constexpr (std::is_same<OP, PhysicalPivot>::value) {
			return generator.Make<duckdb::PhysicalPivot>(local.types, inputs.at(0).get(),
			                                             std::move(local.Cast<LogicalPivot>().bound_pivot));
		} else {
			static_assert(std::is_same<OP, PhysicalUnnest>::value);
			return BuildNativeUnnest(generator, local.Cast<LogicalUnnest>(), inputs.at(0).get());
		}
	}
};
} // namespace
const ExecutionMapping &ColumnScanMapping() {
	static const NoDestructor<PipelineMapping<PhysicalColumnScan>> mapping;
	return *mapping;
}
const ExecutionMapping &CTEReferenceMapping() {
	static const NoDestructor<PipelineMapping<PhysicalCTEReference>> mapping;
	return *mapping;
}
const ExecutionMapping &TableInOutMapping() {
	static const NoDestructor<TableInputMapping> mapping;
	return *mapping;
}
const ExecutionMapping &RuntimeValuesMapping() {
	static const NoDestructor<PipelineMapping<PhysicalRuntimeValues>> mapping;
	return *mapping;
}
const ExecutionMapping &FoldedValuesMapping() {
	static const NoDestructor<PipelineMapping<PhysicalFoldedValues>> mapping;
	return *mapping;
}
const ExecutionMapping &UnnestMapping() {
	static const NoDestructor<PipelineMapping<PhysicalUnnest>> mapping;
	return *mapping;
}
const ExecutionMapping &PivotMapping() {
	static const NoDestructor<PipelineMapping<PhysicalPivot>> mapping;
	return *mapping;
}
const ExecutionMapping &SecureViewMapping() {
	static const NoDestructor<PipelineMapping<PhysicalSecureView>> mapping;
	return *mapping;
}
} // namespace cbo
} // namespace duckdb
