#include "duckdb/execution/window_planner.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/execution/operator/aggregate/physical_streaming_window.hpp"
#include "duckdb/execution/operator/aggregate/physical_window.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/window_function.hpp"
#include "duckdb/optimizer/apply_functional_dependencies.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression_binder/base_select_binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "duckdb/main/settings.hpp"

namespace duckdb {

namespace {

using ucc_set_t = vector<column_binding_set_t>;
using bindings_t = vector<ColumnBinding>;

// §4.2: Ranking functions require UCC partitions
bool IsRankingFunction(BoundWindowExpression &wexpr) {
	//	Aggregates are not ranking
	if (wexpr.AggregateFunction()) {
		return false;
	}

	return wexpr.WindowFunction()->IsRanking();
}

bool HasDegenerateFrameCase1(ClientContext &client, BoundWindowExpression &wexpr) {
	if (IsRankingFunction(wexpr)) {
		return false;
	}

	const auto start_boundary = wexpr.WindowStart();
	const auto end_boundary = wexpr.WindowEnd();
	if (start_boundary == WindowBoundary::CURRENT_ROW_ROWS && end_boundary == WindowBoundary::CURRENT_ROW_ROWS) {
		return true;
	}

	if (start_boundary != WindowBoundary::EXPR_PRECEDING_ROWS && end_boundary != WindowBoundary::EXPR_FOLLOWING_ROWS) {
		return false;
	}

	auto &start_expr = wexpr.StartExpr();
	if (!start_expr || !start_expr->IsFoldable()) {
		return false;
	}
	const auto start_val = ExpressionExecutor::EvaluateScalar(client, *start_expr);
	if (start_val.IsNull() || start_val.GetValue<int64_t>()) {
		return false;
	}

	auto &end_expr = wexpr.EndExpr();
	if (!end_expr || !end_expr->IsFoldable()) {
		return false;
	}
	const auto end_val = ExpressionExecutor::EvaluateScalar(client, *end_expr);
	if (end_val.IsNull() || end_val.GetValue<int64_t>()) {
		return false;
	}

	return true;
}

bool HasDegenerateFrameCase2(BoundWindowExpression &wexpr) {
	if (IsRankingFunction(wexpr)) {
		return false;
	}

	switch (wexpr.WindowStart()) {
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::CURRENT_ROW_GROUPS:
		break;
	default:
		return false;
	}
	switch (wexpr.WindowEnd()) {
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::CURRENT_ROW_GROUPS:
		break;
	default:
		return false;
	}
	return wexpr.WindowExclude() == WindowExcludeMode::TIES;
}

ColumnBinding GetColumnBinding(const Expression &expr, const bindings_t &bindings) {
	switch (expr.GetExpressionType()) {
	case ExpressionType::BOUND_COLUMN_REF:
		return expr.Cast<BoundColumnRefExpression>().Binding();
	case ExpressionType::BOUND_REF: {
		//	Hoisted keys are not child columns
		const auto index = expr.Cast<BoundReferenceExpression>().Index();
		if (index < bindings.size()) {
			return bindings.at(index);
		}
		break;
	}
	default:
		break;
	}

	//	Return invalid binding, which will not be in the UCCs
	return ColumnBinding();
}

bool HasDegenerateFrameCase3(ClientContext &client, BoundWindowExpression &wexpr, const ucc_set_t &uccs,
                             const bindings_t &bindings) {
	if (IsRankingFunction(wexpr)) {
		return false;
	}

	switch (wexpr.WindowStart()) {
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::CURRENT_ROW_GROUPS:
		break;
	default:
		return false;
	}
	switch (wexpr.WindowEnd()) {
	case WindowBoundary::CURRENT_ROW_RANGE:
	case WindowBoundary::CURRENT_ROW_GROUPS:
		break;
	default:
		return false;
	}

	auto &order_bys = wexpr.OrderBy();
	if (order_bys.empty()) {
		return false;
	}

	for (const auto &ucc : uccs) {
		client.FastInterruptCheck();
		auto fds = ucc;
		for (const auto &order : order_bys) {
			client.FastInterruptCheck();
			fds.erase(GetColumnBinding(*order.expression, bindings));
		}
		if (fds.empty()) {
			return true;
		}
	}

	return false;
}

bool HasDegenerateFrameCase4(ClientContext &client, BoundWindowExpression &wexpr, const ucc_set_t &uccs,
                             const bindings_t &bindings) {
	auto &partition_bys = wexpr.Partitions();
	if (partition_bys.empty()) {
		return false;
	}

	for (const auto &ucc : uccs) {
		client.FastInterruptCheck();
		auto fds = ucc;
		for (const auto &expr : partition_bys) {
			client.FastInterruptCheck();
			fds.erase(GetColumnBinding(*expr, bindings));
		}
		if (fds.empty()) {
			return true;
		}
	}

	return false;
}

bool HasDegenerateFrame(ClientContext &client, BoundWindowExpression &wexpr, const ucc_set_t &uccs,
                        const bindings_t &bindings) {
	//	From https://www.vldb.org/pvldb/vol19/p3525-lindner.pdf §4 Frame Analysis
	const bool case_iv = HasDegenerateFrameCase4(client, wexpr, uccs, bindings);
	const bool case_i_iv = case_iv || HasDegenerateFrameCase1(client, wexpr) || HasDegenerateFrameCase2(wexpr) ||
	                       HasDegenerateFrameCase3(client, wexpr, uccs, bindings);
	if (!case_i_iv) {
		return false;
	}

	//	Aggregates are simple
	if (wexpr.AggregateFunction()) {
		return true;
	}

	//	For window functions, we need to check their bounds needs
	const BoundWindowFunction wfunc(*wexpr.WindowFunction());
	if (!wfunc.HasBoundsCallback()) {
		return false;
	}

	WindowBoundsSet bounds;
	wfunc.GetBoundsCallback()(bounds, wexpr);

	//	Partition-only functions can only use case iv
	const auto part_bounds = bounds.count(WindowBounds::PARTITION_BEGIN) + bounds.count(WindowBounds::PARTITION_END);
	if (part_bounds == bounds.size()) {
		return case_iv;
	}

	//	Everything else can use cases i-iv
	return case_i_iv;
}

bool HoistVolatileKey(unique_ptr<Expression> &key, const idx_t input_width, vector<unique_ptr<Expression>> &hoisted) {
	if (!key->IsVolatile()) {
		return false;
	}
	auto ref = make_uniq<BoundReferenceExpression>(key->GetReturnType(), input_width + hoisted.size());
	hoisted.emplace_back(std::move(key));
	key = std::move(ref);
	return true;
}

// The binder can widen ORDER BY after binding the two endpoints with different arithmetic types.
unique_ptr<Expression> &RangeOrderOperand(unique_ptr<Expression> &order, const vector<WindowRangeCast> &casts) {
	if (casts.empty() || !WindowRangeCast::Match(*order, casts)) {
		return order;
	}
	reference<unique_ptr<Expression>> operand(order);
	for (idx_t i = 0; i < casts.size(); i++) {
		operand = BoundCastExpression::ChildMutable(operand.get()->Cast<BoundFunctionExpression>());
	}
	return operand.get();
}

bool ReplaceKey(unique_ptr<Expression> &expr, const Expression &key, const Expression &ref) {
	if (SharedExpressionEquality {}(*expr, key)) {
		expr = ref.Copy();
		return true;
	}
	// BindRangeExpression puts the key on the left. The offset may contain an identical volatile call.
	if (expr->GetExpressionClass() != ExpressionClass::BOUND_FUNCTION) {
		return false;
	}
	auto &children = expr->Cast<BoundFunctionExpression>().GetChildrenMutable();
	return !children.empty() && ReplaceKey(children[0], key, ref);
}

//	RANGE boundaries are bound as offsets from a copy of the ordering key
void ReplaceRangeKey(const WindowBoundary boundary, unique_ptr<Expression> &expr, const Expression &key,
                     const Expression &ref) {
	switch (boundary) {
	case WindowBoundary::EXPR_PRECEDING_RANGE:
	case WindowBoundary::EXPR_FOLLOWING_RANGE:
		break;
	default:
		return;
	}
	if (!ReplaceKey(expr, key, ref)) {
		throw InternalException("Window RANGE boundary does not reference its volatile ordering key");
	}
}

}; // namespace

NativeWindowPlan NativeWindowPlan::Copy() const {
	NativeWindowPlan result;
	result.child_types = child_types;
	result.input_types = input_types;
	result.output_types = output_types;
	result.partition_limit = partition_limit;
	for (auto &expression : hoisted) {
		result.hoisted.push_back(expression->Copy());
	}
	for (auto &group : groups) {
		NativeWindowGroup copy;
		copy.mode = group.mode;
		copy.partition_columns = group.partition_columns;
		copy.types = group.types;
		for (auto &expression : group.expressions) {
			copy.expressions.push_back(expression->Copy());
		}
		result.groups.push_back(std::move(copy));
	}
	for (auto &expression : projection) {
		result.projection.push_back(expression->Copy());
	}
	return result;
}

NativeWindowPlan CreateNativeWindowPlan(ClientContext &context, LogicalWindow &op,
                                        const vector<column_binding_set_t> &uccs, const vector<ColumnBinding> &bindings,
                                        bool single_source, const NativeWindowPartitionCheck &partition_check) {
	return NativeWindowPlanner(context, op, bindings.size()).Plan(uccs, bindings, single_source, partition_check);
}

NativeWindowPlanner::NativeWindowPlanner(ClientContext &context_p, LogicalWindow &op_p, idx_t input_width)
    : context(context_p), op(op_p) {
	context.InterruptCheck();
	if (op.types.size() < op.expressions.size() || op.types.size() - op.expressions.size() != input_width) {
		throw InternalException("Native Window input binding layout mismatch");
	}
	// Slice types
	auto types = op.types;
	types.resize(input_width);

	result.child_types = types;
	result.output_types = op.types;
	result.partition_limit = op.partition_limit;
	//	Evaluate volatile keys exactly once per row by projecting them below the window operators
	vector<unique_ptr<Expression>> hoisted;
	for (auto &expr : op.expressions) {
		context.FastInterruptCheck();
		auto &wexpr = expr->Cast<BoundWindowExpression>();
		for (auto &partition : wexpr.PartitionsMutable()) {
			context.FastInterruptCheck();
			HoistVolatileKey(partition, input_width, hoisted);
		}
		for (auto &order : wexpr.OrderByMutable()) {
			context.FastInterruptCheck();
			auto &operand = RangeOrderOperand(order.expression, wexpr.SQLRangeOrderCasts());
			if (!HoistVolatileKey(operand, input_width, hoisted)) {
				continue;
			}
			const auto &key = *hoisted.back();
			ReplaceRangeKey(wexpr.WindowStart(), wexpr.StartExprMutable(), key, *operand);
			ReplaceRangeKey(wexpr.WindowEnd(), wexpr.EndExprMutable(), key, *operand);
		}
		for (auto &order : wexpr.ArgOrdersMutable()) {
			context.FastInterruptCheck();
			HoistVolatileKey(order.expression, input_width, hoisted);
		}
	}
	for (auto &key : hoisted) {
		context.FastInterruptCheck();
		types.emplace_back(key->GetReturnType());
	}
	result.hoisted = std::move(hoisted);
	result.input_types = std::move(types);
}

NativeWindowPlan NativeWindowPlanner::Plan(const vector<column_binding_set_t> &uccs,
                                           const vector<ColumnBinding> &bindings, bool single_source,
                                           const NativeWindowPartitionCheck &partition_check,
                                           const std::function<void()> &checkpoint) {
	context.InterruptCheck();
	const auto input_width = bindings.size();
	if (input_width != result.child_types.size()) {
		throw InternalException("Native Window input binding layout mismatch");
	}
	const auto &input_types = result.input_types;
	auto can_partition = [&](const vector<unique_ptr<Expression>> &partitions) {
		if (partitions.empty() || !partition_check) {
			return false;
		}
		for (auto &expression : partitions) {
			context.FastInterruptCheck();
			if (expression->GetExpressionType() != ExpressionType::BOUND_REF ||
			    expression->Cast<BoundReferenceExpression>().Index() >= input_width) {
				return false;
			}
		}
		return true;
	};
	const bool can_stream = Settings::Get<EnableOptimizerSetting>(context) && single_source;
	while (partitioned_columns.size() < op.expressions.size()) {
		context.FastInterruptCheck();
		const auto expr_idx = partitioned_columns.size();
		auto &wexpr = op.expressions[expr_idx]->Cast<BoundWindowExpression>();
		optional<NativeWindowMode> mode = NativeWindowMode::BLOCKING;
		if (!checking_partition) {
			if (HasDegenerateFrame(context, wexpr, uccs, bindings)) {
				mode.reset();
			} else if (can_stream && PhysicalStreamingWindow::IsStreamingFunction(context, wexpr)) {
				mode = NativeWindowMode::STREAMING;
				has_streaming = true;
			} else if (can_partition(wexpr.Partitions())) {
				checking_partition = true;
			}
		}
		vector<column_t> columns;
		if (checking_partition) {
			const auto supported = partition_check(wexpr.Partitions(), columns);
			context.InterruptCheck();
			if (supported) {
				mode = NativeWindowMode::PARTITIONED;
				if (!widest.IsValid() || columns.size() > partitioned_columns[widest.GetIndex()].size()) {
					widest = expr_idx;
				}
			}
			checking_partition = false;
		}
		modes.push_back(mode);
		partitioned_columns.emplace_back(std::move(columns));
		Checkpoint(checkpoint);
	}
	GroupWindows(checkpoint);
	while (next_input < input_width) {
		auto i = next_input++;
		result.projection[i] = make_uniq<BoundReferenceExpression>(op.types[i], i);
		Checkpoint(checkpoint);
	}
	if (next_frame < degenerate_frames.size()) {
		FunctionBinder binder(context);
		while (next_frame < degenerate_frames.size()) {
			auto idx = degenerate_frames[next_frame++];
			auto &wexpr = op.expressions[idx]->Cast<BoundWindowExpression>();
			result.projection[input_width + idx] = binder.BindScalarWindowFunction(wexpr, input_types);
			Checkpoint(checkpoint);
		}
	}
	context.InterruptCheck();
	return std::move(result);
}

void NativeWindowPlanner::GroupWindows(const std::function<void()> &checkpoint) {
	const auto input_width = result.child_types.size();
	if (result.projection.empty()) {
		result.projection.resize(op.types.size());
	}
	// Preserve expression order when a streaming or wider source displaces a partitioned window.
	while (next_mode < modes.size()) {
		auto idx = next_mode++;
		auto mode = modes[idx];
		if (!mode) {
			degenerate_frames.push_back(idx);
		} else if (*mode == NativeWindowMode::STREAMING ||
		           (*mode == NativeWindowMode::PARTITIONED && !has_streaming &&
		            partitioned_columns[idx] == partitioned_columns[widest.GetIndex()])) {
			special_windows.push_back(idx);
		} else {
			blocking_windows.push_back(idx);
		}
		Checkpoint(checkpoint);
	}
	while (!blocking_windows.empty() || !special_windows.empty()) {
		context.InterruptCheck();
		const bool blocking = special_windows.empty();
		auto &remaining = blocking ? blocking_windows : special_windows;
		const auto &input_types = result.groups.empty() ? result.input_types : result.groups.back().types;
		const auto output_pos = input_types.size();
		while (next_expression < remaining.size()) {
			const auto idx = remaining[next_expression];
			if (matching.empty()) {
				over_idx = idx;
				matching.push_back(idx);
			} else {
				MatchWindow(idx, output_pos, checkpoint);
			}
			next_expression++;
			Checkpoint(checkpoint);
		}
		if (!pending_group) {
			pending_group.emplace();
			pending_group->types = input_types;
			if (!blocking) {
				pending_group->mode = has_streaming ? NativeWindowMode::STREAMING : NativeWindowMode::PARTITIONED;
				if (!has_streaming) {
					pending_group->partition_columns = std::move(partitioned_columns[matching.front()]);
				}
			}
		}
		auto &group = *pending_group;
		while (group.expressions.size() < matching.size()) {
			auto idx = matching[group.expressions.size()];
			auto slot = input_width + idx;
			result.projection[slot] = make_uniq<BoundReferenceExpression>(op.types[slot], group.types.size());
			group.expressions.emplace_back(std::move(op.expressions[idx]));
			group.types.emplace_back(op.types[slot]);
			Checkpoint(checkpoint);
		}
		result.groups.emplace_back(std::move(group));
		pending_group.reset();
		remaining.swap(unprocessed);
		unprocessed.clear();
		matching.clear();
		next_expression = 0;
	}
}

void NativeWindowPlanner::MatchWindow(idx_t idx, idx_t output_pos, const std::function<void()> &checkpoint) {
	auto &window = op.expressions[idx]->Cast<BoundWindowExpression>();
	const auto &over = op.expressions[over_idx]->Cast<BoundWindowExpression>();
	if (!next_match.IsValid()) {
		if (!over.PartitionsAreEquivalent(window)) {
			unprocessed.push_back(idx);
			return;
		}
		// Volatile expressions always need their own output slot.
		next_match = window.IsVolatile() ? matching.size() : 0;
	}
	while (next_match.GetIndex() < matching.size()) {
		auto i = next_match.GetIndex();
		auto &other = op.expressions[matching[i]]->Cast<BoundWindowExpression>();
		if (window.Equals(other)) {
			auto slot = result.child_types.size() + idx;
			result.projection[slot] = make_uniq<BoundReferenceExpression>(op.types[slot], output_pos + i);
			next_match = optional_idx();
			return;
		}
		next_match = i + 1;
		Checkpoint(checkpoint);
	}
	next_match = optional_idx();
	const auto prefix = over.GetSharedOrders(window);
	if (prefix != MinValue<idx_t>(over.OrderBy().size(), window.OrderBy().size())) {
		unprocessed.emplace_back(idx);
		return;
	}
	matching.emplace_back(idx);
	if (prefix < window.OrderBy().size()) {
		over_idx = idx;
	}
}

void NativeWindowPlanner::Checkpoint(const std::function<void()> &checkpoint) const {
	if (checkpoint) {
		checkpoint();
	} else {
		context.FastInterruptCheck();
	}
}

PhysicalOperator &BuildNativeWindowPlan(ClientContext &context, PhysicalPlanGenerator &generator,
                                        PhysicalOperator &child, NativeWindowPlan recipe, idx_t estimated_cardinality) {
	if (child.GetTypes().size() != recipe.child_types.size() ||
	    recipe.projection.size() != recipe.output_types.size()) {
		throw InternalException("Native Window recipe layout mismatch");
	}
	for (idx_t i = 0; i < recipe.child_types.size(); i++) {
		context.FastInterruptCheck();
		if (!child.GetTypes()[i].EqualsIncludingCollation(recipe.child_types[i])) {
			throw InternalException("Native Window recipe input type mismatch");
		}
	}
	reference<PhysicalOperator> plan(child);
	if (!recipe.hoisted.empty()) {
		vector<unique_ptr<Expression>> select_list;
		for (idx_t i = 0; i < recipe.child_types.size(); i++) {
			context.FastInterruptCheck();
			select_list.push_back(make_uniq<BoundReferenceExpression>(recipe.child_types[i], i));
		}
		for (auto &key : recipe.hoisted) {
			context.FastInterruptCheck();
			select_list.push_back(std::move(key));
		}
		auto &projection =
		    generator.Make<PhysicalProjection>(recipe.input_types, std::move(select_list), estimated_cardinality);
		projection.children.push_back(plan);
		plan = projection;
	}
	auto &input = plan.get();
	const bool has_streaming =
	    std::any_of(recipe.groups.begin(), recipe.groups.end(),
	                [](const NativeWindowGroup &group) { return group.mode == NativeWindowMode::STREAMING; });
	if (has_streaming && (!Settings::Get<EnableOptimizerSetting>(context) || input.GetSources().size() != 1)) {
		throw InternalException("Selected native Window streaming source proof is no longer legal");
	}
	for (auto &group : recipe.groups) {
		context.InterruptCheck();
		if (group.expressions.empty()) {
			throw InternalException("Empty native Window recipe group");
		}
		if (group.mode == NativeWindowMode::PARTITIONED) {
			vector<column_t> columns;
			auto &expression = group.expressions[0]->Cast<BoundWindowExpression>();
			const auto supported =
			    PhysicalPlanGenerator::HasSingleValuePartitions(context, expression.Partitions(), input, columns);
			context.InterruptCheck();
			if (!supported || columns != group.partition_columns) {
				throw InternalException("Selected native Window partition proof is no longer legal");
			}
			auto &window = generator.Make<PhysicalWindow>(context, group.types, std::move(group.expressions),
			                                              estimated_cardinality, std::move(group.partition_columns),
			                                              recipe.partition_limit);
			window.children.push_back(plan);
			plan = window;
		} else if (group.mode == NativeWindowMode::STREAMING) {
			auto &window = generator.Make<PhysicalStreamingWindow>(group.types, std::move(group.expressions),
			                                                       estimated_cardinality, recipe.partition_limit);
			window.children.push_back(plan);
			plan = window;
		} else if (group.mode == NativeWindowMode::BLOCKING) {
			auto &window = generator.Make<PhysicalWindow>(context, group.types, std::move(group.expressions),
			                                              estimated_cardinality, recipe.partition_limit);
			window.children.push_back(plan);
			plan = window;
		} else {
			throw InternalException("Invalid native Window recipe mode");
		}
	}
	auto &projection =
	    generator.Make<PhysicalProjection>(recipe.output_types, std::move(recipe.projection), estimated_cardinality);
	projection.children.push_back(plan);
	return projection;
}

PhysicalOperator &PhysicalPlanGenerator::CreatePlan(LogicalWindow &op) {
	D_ASSERT(op.children.size() == 1);
	auto &child = *op.children[0];
	const auto uccs = ApplyFunctionalDependencies::GetUniqueColumnCombinations(child);
	const auto bindings = child.GetColumnBindings();
	op.estimated_cardinality = op.EstimateCardinality(context);
	auto &plan = CreatePlanRecursive(child);
	op.estimated_cardinality = op.EstimateCardinality(context);
	const bool single_source = Settings::Get<EnableOptimizerSetting>(context) && plan.GetSources().size() == 1;
	auto recipe =
	    CreateNativeWindowPlan(context, op, uccs, bindings, single_source,
	                           [&](const vector<unique_ptr<Expression>> &partitions, vector<column_t> &columns) {
		                           return HasSingleValuePartitions(context, partitions, plan, columns);
	                           });
	return BuildNativeWindowPlan(context, *this, plan, std::move(recipe), op.estimated_cardinality);
}

} // namespace duckdb
