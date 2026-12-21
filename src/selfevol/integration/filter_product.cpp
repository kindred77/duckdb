#include "duckdb/selfevol/lowering/projection_lowering.hpp"
#include "duckdb/execution/operator/filter/physical_filter.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include <algorithm>
#include <chrono>
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/common/operator/comparison_operators.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"

namespace duckdb {
namespace selfevol {
CountDispatch::CountDispatch(const Expression &predicate) {
	auto binding = FilterBinding::Lower(predicate);
	if (!binding || !binding->IsSmallIntSet() || binding->Columns().size() != 1 || binding->Constants().empty()) {
		throw InternalException("Invalid membership count");
	}
	keys = binding->Constants();
	column = binding->Columns()[0];
}
idx_t CountDispatch::Execute(DataChunk &input, ExpressionExecutor &native, SelectionVector &scratch,
                             const CountKernel &kernel) {
	auto n = input.size();
	auto base = [&]() {
		return native.SelectExpression(input, scratch);
	};
	if (!n || n > STANDARD_VECTOR_SIZE || column >= input.ColumnCount()) {
		return base();
	}
	auto &v = input.data[column];
	idx_t layout;
	bool nullable;
	switch (v.GetVectorType()) {
	case VectorType::FLAT_VECTOR:
		layout = 0;
		nullable = !FlatVector::Validity(v).CannotHaveNull();
		break;
	case VectorType::DICTIONARY_VECTOR: {
		auto &child = DictionaryVector::Child(v);
		if (child.GetVectorType() != VectorType::FLAT_VECTOR) {
			return base();
		}
		layout = child.size() <= 32 ? 1 : 2;
		nullable = !FlatVector::Validity(child).CannotHaveNull();
		break;
	}
	case VectorType::CONSTANT_VECTOR:
		layout = 3;
		nullable = ConstantVector::IsNull(v);
		break;
	default:
		return base();
	}
	std::optional<idx_t> selected;
	if (rows) {
		selected = hits * n / rows;
	}
	auto generic = [&]() -> idx_t {
		auto values = v.Values<int16_t>();
		auto matches = [&](idx_t j) {
			auto entry = values[j];
			return entry.IsValid() && std::find(keys.begin(), keys.end(), int32_t(entry.GetValue())) != keys.end();
		};
		if (layout == 3) {
			return matches(0) ? n : 0;
		}
		idx_t count = 0;
		for (idx_t j = 0; j < n; j++) {
			count += matches(j);
		}
		return count;
	};
	auto run = [&](idx_t arm) -> std::optional<idx_t> {
		if (arm == 0) {
			return base();
		}
		if (arm == 1) {
			return generic();
		}
		return kernel.TryCount(input, selected);
	};
	auto key = layout * 8 + idx_t(nullable) * 4 + idx_t(n < 256) * 2 + idx_t(selected && *selected > n / 2);
	auto &cost = costs[key];
	// Retrain on a bounded interval. Reversed pairs keep the reference off the timed candidate path.
	auto step = cost.visits++ % 1024;
	if (step < 2) {
		if (!step) {
			cost.nanos = {};
		}
		std::array<std::optional<idx_t>, 3> results;
		for (idx_t j = 0; j < 3; j++) {
			auto arm = step ? 2 - j : j;
			auto start = std::chrono::steady_clock::now();
			results[arm] = run(arm);
			auto ns =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
			if (!results[arm]) {
				cost.nanos[arm] = UINT64_MAX;
			} else if (cost.nanos[arm] != UINT64_MAX) {
				cost.nanos[arm] += ns;
			}
		}
		if (results[0] != results[1] || (results[2] && results[0] != results[2])) {
			throw InternalException("Membership count differential failed");
		}
		cost.best = 0;
		for (idx_t j = 1; j < 3; j++) {
			if (cost.nanos[j] < cost.nanos[cost.best]) {
				cost.best = j;
			}
		}
		samples++;
		hits = *results[0];
	} else {
		auto result = run(cost.best);
		if (!result) {
			cost.best = 0;
			hits = base();
		} else {
			hits = *result;
		}
		calls[cost.best]++;
	}
	rows = n;
	return hits;
}
namespace {
class ConstantFilterState final : public OperatorState {
public:
	ConstantFilterState(ClientContext &context, Expression &predicate) : native(context, predicate) {
	}
	ExpressionExecutor native;
	SelectionVector scratch {STANDARD_VECTOR_SIZE};
	idx_t last_rows = 0, last_hits = 0;
};

class ConstantFilter final : public PhysicalOperator {
public:
	ConstantFilter(PhysicalPlan &plan, LogicalProjection &op, PhysicalFilter &filter)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, op.types, op.estimated_cardinality),
	      value(op.expressions[0]->Cast<BoundConstantExpression>().GetValue()), predicate(filter.expression->Copy()),
	      kernel(std::move(filter.kernel)) {
	}
	string GetName() const override {
		return "FUSED_CONSTANT_FILTER";
	}
	bool ParallelOperator() const override {
		return !kernel;
	}
	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &context) const override {
		return make_uniq<ConstantFilterState>(context.client, *predicate);
	}
	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &state) const override {
		auto &local = state.Cast<ConstantFilterState>();
		std::optional<idx_t> selected;
		if (local.last_rows && input.size() <= STANDARD_VECTOR_SIZE) {
			selected = local.last_hits * input.size() / local.last_rows;
		}
		auto result = kernel ? kernel->TryCount(input, selected) : std::nullopt;
		auto count = result ? *result : local.native.SelectExpression(input, local.scratch);
		if (count > input.size() || count > chunk.GetCapacity()) {
			throw InternalException("Invalid constant projection cardinality");
		}
		local.last_rows = input.size();
		local.last_hits = count;
		chunk.data[0].Reference(value, count_t(count));
		chunk.CheckCardinality(count);
		return OperatorResultType::NEED_MORE_INPUT;
	}

private:
	Value value;
	unique_ptr<Expression> predicate;
	unique_ptr<FilterKernel> kernel;
};

class ProductSelectionState final : public OperatorState {
public:
	SelectionVector selected {STANDARD_VECTOR_SIZE};
};

class FilterProduct final : public PhysicalOperator {
public:
	FilterProduct(PhysicalPlan &plan, const vector<LogicalType> &types_p, idx_t estimate,
	              unique_ptr<ProjectionPlan> binding, vector<int64_t> keys, FusionMode mode, bool reduce_p = false,
	              bool maximum_p = false)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, types_p, estimate), binding(std::move(binding)),
	      keys(std::move(keys)), fused(mode == FusionMode::FUSED), reduce(reduce_p), maximum(maximum_p) {
	}

	string GetName() const override {
		if (reduce) {
			return maximum ? "FUSED_PRODUCT_MAX" : "FUSED_PRODUCT_MIN";
		}
		return fused ? "FUSED_PRODUCT" : "SPLIT_PRODUCT";
	}

	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &) const override {
		return make_uniq<ProductSelectionState>();
	}

	void InitializeOutputChunk(Allocator &allocator, DataChunk &chunk) const override {
		vector<bool> initialize(types.size(), false);
		initialize[binding->output] = true;
		chunk.Initialize(allocator, types, initialize);
	}

	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &state) const override {
		auto &selected = state.Cast<ProductSelectionState>().selected;
		if (input.size() > selected.Capacity() || input.size() > chunk.GetCapacity()) {
			throw InternalException("Filter product input exceeds batch capacity");
		}
		auto left = input.data[binding->slots[0]].Values<int64_t>();
		auto right = input.data[binding->slots[1]].Values<double>();
		auto &out = chunk.data[binding->output];
		idx_t count = 0;
		if (reduce) {
			std::optional<double> extreme;
			for (auto item : left) {
				if (!item.IsValid() || std::find(keys.begin(), keys.end(), item.GetValue()) == keys.end()) {
					continue;
				}
				auto factor = right[item.GetIndex()];
				if (!factor.IsValid()) {
					continue;
				}
				auto product = static_cast<double>(item.GetValue()) * factor.GetValue();
				if (!extreme || (maximum ? GreaterThan::Operation<double>(product, *extreme)
				                         : LessThan::Operation<double>(product, *extreme))) {
					extreme = product;
				}
			}
			{
				auto writer = FlatVector::Writer<double>(out, 1);
				if (extreme) {
					writer.WriteValue(*extreme);
				} else {
					writer.WriteNull();
				}
			}
			chunk.CheckCardinality(1);
			return OperatorResultType::NEED_MORE_INPUT;
		}
		auto writer = FlatVector::Writer<double>(out, input.size());
		auto emit = [&](idx_t row, int64_t value) {
			auto factor = right[row];
			if (factor.IsValid()) {
				writer.WriteValue(static_cast<double>(value) * factor.GetValue());
			} else {
				writer.WriteNull();
			}
		};
		for (auto entry : left) {
			if (!entry.IsValid() || std::find(keys.begin(), keys.end(), entry.GetValue()) == keys.end()) {
				continue;
			}
			selected.set_index(count++, entry.GetIndex());
			if (fused) {
				emit(entry.GetIndex(), entry.GetValue());
			}
		}
		if (!fused) {
			for (idx_t i = 0; i < count; i++) {
				auto row = selected.get_index(i);
				emit(row, left[row].GetValue());
			}
		}
		writer.Truncate();
		// Truncate closes the writer but does not shrink its preallocated vector.
		FlatVector::SetSize(out, count);
		for (auto &ref : binding->references) {
			chunk.data[ref.first].Slice(input.data[ref.second], selected, count);
		}
		chunk.CheckCardinality(count);
		return OperatorResultType::NEED_MORE_INPUT;
	}

private:
	unique_ptr<ProjectionPlan> binding;
	vector<int64_t> keys;
	bool fused;
	bool reduce;
	bool maximum;
};
} // namespace

optional_ptr<PhysicalFilter> ProjectionExperiment::ScanCount(ClientContext &context, PhysicalOperator &plan,
                                                             const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1 || Fusion(context) != FusionMode::SCAN_COUNT || plan.children.size() != 1) {
		return nullptr;
	}
	auto &agg = aggregates.front()->Cast<BoundAggregateExpression>();
	auto &fn = agg.Function();
	auto &args = agg.GetChildrenMutable();
	if (agg.GetFilter() || agg.IsDistinct() || agg.GetOrderBys() || agg.BindInfo() || args.size() > 1 ||
	    agg.GetReturnType() != LogicalType::BIGINT) {
		return nullptr;
	}
	const bool nullable = !args.empty();
	idx_t column = 0;
	reference<PhysicalOperator> current(plan);
	if (nullable) {
		if (args.front()->GetExpressionClass() != ExpressionClass::BOUND_REF ||
		    args.front()->GetReturnType() != LogicalType::BIGINT) {
			return nullptr;
		}
		column = args.front()->Cast<BoundReferenceExpression>().Index();
		// Only eliminate pass-through projections. Keep conversions and their error semantics below the filter.
		while (current.get().type == PhysicalOperatorType::PROJECTION) {
			auto &proj = current.get().Cast<PhysicalProjection>();
			if (proj.children.size() != 1 || column >= proj.select_list.size()) {
				return nullptr;
			}
			for (auto &expr : proj.select_list) {
				if (expr->GetExpressionClass() != ExpressionClass::BOUND_REF) {
					return nullptr;
				}
			}
			column = proj.select_list[column]->Cast<BoundReferenceExpression>().Index();
			current = proj.children[0];
		}
	}
	const bool projected = !nullable && plan.type == PhysicalOperatorType::PROJECTION;
	auto &candidate = projected ? plan.children[0].get() : current.get();
	if (candidate.type != PhysicalOperatorType::FILTER || candidate.children.size() != 1) {
		return nullptr;
	}
	auto &filter = candidate.Cast<PhysicalFilter>();
	auto &source = filter.children[0].get();
	if (projected) {
		auto &exprs = plan.Cast<PhysicalProjection>().select_list;
		if (source.type != PhysicalOperatorType::TABLE_SCAN || exprs.size() != 1 ||
		    exprs.front()->GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return nullptr;
		}
	} else {
		const bool converted = source.type == PhysicalOperatorType::PROJECTION && source.children.size() == 1 &&
		                       source.children[0].get().type == PhysicalOperatorType::HASH_JOIN;
		if ((!converted && source.type != PhysicalOperatorType::HASH_JOIN) || filter.kernel) {
			return nullptr;
		}
		if (nullable && (column >= source.types.size() || source.types[column] != LogicalType::BIGINT)) {
			return nullptr;
		}
	}
	auto builtin = nullable ? GetBuiltinAggregateFunction(context, "count", {LogicalType::BIGINT})
	                        : GetBuiltinAggregateFunction(context, "count_star", {});
	if (fn.GetDefinition() != builtin ||
	    fn.GetStateClusterUpdateCallback() != builtin->GetStateClusterUpdateCallback() ||
	    fn.GetStateUpdateCallback() != builtin->GetStateUpdateCallback() ||
	    fn.GetStateCombineCallback() != builtin->GetStateCombineCallback() ||
	    fn.GetStateFinalizeCallback() != builtin->GetStateFinalizeCallback()) {
		return nullptr;
	}
	auto binding = FilterBinding::Lower(*filter.expression);
	if (projected && (!binding || !(filter.kernel ? binding->IsSmallIntSet() : binding->IsBigIntSet()))) {
		return nullptr;
	}
	if (nullable) {
		args.front() = args.front()->Cast<BoundReferenceExpression>().WithIndex(column);
	}
	return filter;
}
optional_ptr<PhysicalOperator> ProjectionExperiment::TryFuse(ClientContext &context, PhysicalPlanGenerator &generator,
                                                             LogicalProjection &op, PhysicalOperator &child) {
	if (child.type == PhysicalOperatorType::FILTER) {
		auto mode = ProjectionExperiment::Fusion(context);
		auto &filter = child.Cast<PhysicalFilter>();
		if (mode == FusionMode::FUSED && op.expressions.size() == 1 &&
		    op.expressions.front()->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			auto predicate = FilterBinding::Lower(*filter.expression);
			if ((filter.kernel && predicate && predicate->IsSmallIntSet()) ||
			    (!filter.kernel && predicate && predicate->IsBigIntSet())) {
				auto &result = generator.Make<ConstantFilter>(op, filter);
				result.children.push_back(filter.children[0]);
				return result;
			}
		}
		if (mode != FusionMode::OFF && !filter.kernel) {
			auto predicate = FilterBinding::Lower(*filter.expression);
			auto product = ProjectionLowering::Describe(context, op.expressions);
			if (predicate && predicate->IsBigIntSet() && product && product->kind == ProjectionKind::PRODUCT &&
			    predicate->Columns().front() == product->slots.front()) {
				auto &result = generator.Make<FilterProduct>(op.types, op.estimated_cardinality, std::move(product),
				                                             predicate->BigIntKeys(), mode);
				result.children.push_back(filter.children[0]);
				return result;
			}
		}
	}
	return nullptr;
}
optional_ptr<PhysicalOperator>
ProjectionExperiment::TryFuseReduction(ClientContext &context, PhysicalPlanGenerator &generator, PhysicalOperator &plan,
                                       const vector<unique_ptr<Expression>> &aggregates) {
	if (aggregates.size() != 1 || plan.children.size() != 1 ||
	    plan.children[0].get().type != PhysicalOperatorType::FILTER || Fusion(context) != FusionMode::FUSED) {
		return nullptr;
	}
	auto &agg = aggregates[0]->Cast<BoundAggregateExpression>();
	auto &args = agg.GetChildren();
	auto &fn = agg.Function();
	if (agg.IsDistinct() || agg.GetFilter() || agg.BindInfo() || agg.GetOrderBys() ||
	    (fn.GetName() != "min" && fn.GetName() != "max") || agg.GetReturnType() != LogicalType::DOUBLE ||
	    args.size() != 1 || args[0]->GetReturnType() != LogicalType::DOUBLE ||
	    args[0]->GetExpressionClass() != ExpressionClass::BOUND_REF ||
	    args[0]->Cast<BoundReferenceExpression>().Index() != 0) {
		return nullptr;
	}
	auto builtin = GetBuiltinAggregateFunction(context, fn.GetName(), {LogicalType::DOUBLE});
	if (fn.GetDefinition() != builtin) {
		return nullptr;
	}
	vector<unique_ptr<Expression>> children;
	children.push_back(args[0]->Copy());
	auto canonical = FunctionBinder(context).BindAggregateFunction(builtin, std::move(children));
	auto &expected = canonical->Function();
	if (fn.GetStateUpdateCallback() != expected.GetStateUpdateCallback() ||
	    fn.GetStateClusterUpdateCallback() != expected.GetStateClusterUpdateCallback() ||
	    fn.GetStateCombineCallback() != expected.GetStateCombineCallback() ||
	    fn.GetStateFinalizeCallback() != expected.GetStateFinalizeCallback()) {
		return nullptr;
	}
	auto &projection = plan.Cast<PhysicalProjection>();
	auto &filter = plan.children[0].get().Cast<PhysicalFilter>();
	if (filter.kernel || projection.select_list.size() != 1) {
		return nullptr;
	}
	auto product = ProjectionLowering::Describe(context, projection.select_list);
	auto predicate = FilterBinding::Lower(*filter.expression);
	if (!product || product->kind != ProjectionKind::PRODUCT || !predicate || !predicate->IsBigIntSet() ||
	    predicate->Columns().front() != product->slots.front()) {
		return nullptr;
	}
	auto &result =
	    generator.Make<FilterProduct>(plan.types, plan.estimated_cardinality, std::move(product),
	                                  predicate->BigIntKeys(), FusionMode::FUSED, true, fn.GetName() == "max");
	result.children.push_back(filter.children[0]);
	return result;
}
} // namespace selfevol
} // namespace duckdb
