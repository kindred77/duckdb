#include "duckdb/optimizer/cbo/cost/pipeline_cost.hpp"
#include "../metadata/source_statistics.hpp"
#include "column_data_cost.hpp"
#include "duckdb/execution/operator/projection/physical_tableinout_function.hpp"
#include "duckdb/optimizer/cbo/operators/family_parameters.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_expression_get.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
namespace duckdb {
namespace cbo {
namespace {
class TableInputQuote final : public CostProgram {
public:
	explicit TableInputQuote(idx_t nodes) : nodes(nodes) {
	}
	double ExpressionWork(const CostInput &cost) const override {
		return MinValue(std::numeric_limits<double>::max(), double(nodes) * cost.inputs.at(0).local_rows);
	}

private:
	const idx_t nodes;
};
class TableInputRequest final : public RequestCostTask {
public:
	bool Quote(const RequestCostInputs &inputs, CostInput &cost,
	           shared_ptr<const FamilyParameters> &parameters) override {
		const auto &snapshot = inputs.memo.GetOperatorSnapshot(inputs.expression);
		auto &get = snapshot.GetOperator().Cast<LogicalGet>();
		if (!plan) {
			if (!builder) {
				builder =
				    make_uniq<NativeTableInputBuilder>(snapshot.GetChildOutputTypes().at(0), get.input_table_types);
			}
			plan = builder->Resume(inputs.context, [&]() { inputs.work.Step(); });
			builder.reset();
		}
		parameters = FreezeParameters(plan);
		pricing = make_shared_ptr<const TableInputQuote>(inputs.scalar.node_count + plan->expression_work);
		cost.extra_cpu_work = pricing->ExpressionWork(cost);
		return true;
	}
	shared_ptr<const CostProgram> Bind() const override {
		return pricing;
	}

private:
	unique_ptr<NativeTableInputBuilder> builder;
	shared_ptr<const NativeTableInOutInputPlan> plan;
	shared_ptr<const CostProgram> pricing;
};
class ValuesRequest final : public RequestCostTask {
public:
	bool Quote(const RequestCostInputs &inputs, CostInput &cost, shared_ptr<const FamilyParameters> &) override {
		if (cost.operation == CostOperation::FOLDED_VALUES) {
			collection.Prepare(inputs.metadata, inputs.expression, 0, nullptr, inputs.work);
			cost.column_data_block = std::move(collection.block);
			return true;
		}
		const auto &memo = inputs.memo;
		auto child = memo.GetChildGroups(inputs.expression).at(0);
		if (memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(child)).GetOperator().type !=
		    LogicalOperatorType::LOGICAL_DUMMY_SCAN) {
			cost.fixed_memory_bytes *= double(
			    MinValue(inputs.environment.resources.max_threads, inputs.environment.topology.workers_per_host));
		} else if (inputs.scalar.node_count && inputs.scalar.fixed_literals_only) {
			// The two chunk payloads are fixed. Allow masks and one constant buffer per column.
			const auto &values = memo.GetOperatorSnapshot(inputs.expression).GetOperator().Cast<LogicalExpressionGet>();
			const auto masks = 2 * ValidityMask::ValidityMaskSize() + ValidityMask::ValidityMaskSize(1);
			cost.projection_memory_bytes = double(values.expr_types.size()) * masks + cost.output.width_bytes;
			cost.memory_check_deferred = false;
		}
		return true;
	}

private:
	ColumnDataProgress collection;
};
class PivotRequest final : public RequestCostTask {
public:
	bool Quote(const RequestCostInputs &inputs, CostInput &cost, shared_ptr<const FamilyParameters> &) override {
		const auto &op = inputs.memo.GetOperatorSnapshot(inputs.expression).GetOperator();
		const auto &environment = inputs.environment;
		auto &work = inputs.work;
		const auto &info = op.Cast<LogicalPivot>().bound_pivot;

		const auto workers = MinValue(inputs.sources.native_threads, MinValue(environment.resources.max_threads,
		                                                                      environment.topology.workers_per_host));
		auto checkpoint = [&]() {
			work.budget.CheckInterrupt();
		};
		double bytes = 0;
		for (idx_t i = 0; i < info.pivot_values.size(); i++) {
			checkpoint();
			const auto &type = info.types[info.group_count + i];
			auto width = NativeStatisticsView::EstimateTypeWidth(type, cost.variable_state, checkpoint);
			bytes = NativeCandidateAdd(bytes, double(info.pivot_values[i].size() + sizeof(idx_t) + sizeof(string)) +
			                                      double(workers) * (width * double(STANDARD_VECTOR_SIZE) +
			                                                         double(ValidityMask::STANDARD_MASK_SIZE)));
		}
		cost.fixed_memory_bytes = bytes;

		return true;
	}
};
template <class TASK>
class InputPricing final : public CostProgram {
public:
	explicit InputPricing(idx_t nodes) : nodes(nodes) {
	}
	unique_ptr<RequestCostTask> StartRequest() const override {
		return make_uniq<TASK>();
	}
	double ExpressionWork(const CostInput &cost) const override {
		if constexpr (std::is_same<TASK, TableInputRequest>::value) {
			return cost.extra_cpu_work;
		}
		return MinValue(std::numeric_limits<double>::max(), double(nodes) * cost.inputs.at(0).local_rows);
	}

private:
	const idx_t nodes;
};
} // namespace
shared_ptr<const CostProgram> TableInputCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const InputPricing<TableInputRequest>>(scalar.node_count);
}
shared_ptr<const CostProgram> ValuesCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const InputPricing<ValuesRequest>>(scalar.node_count);
}
shared_ptr<const CostProgram> PivotCost(const NativeScalarProperties &scalar) {
	return make_shared_ptr<const InputPricing<PivotRequest>>(scalar.node_count);
}
} // namespace cbo
} // namespace duckdb
