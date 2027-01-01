#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/runtime_filter_cast.hpp"
#include "duckdb/function/cast/cast_function_set.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/common/types/decimal.hpp"
#include "duckdb/execution/base_aggregate_hashtable.hpp"

#include "duckdb/function/aggregate/distributive_function_utils.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/function/scalar/operator_functions.hpp"
#include "duckdb/function/aggregate/distributive_functions.hpp"
#include "duckdb/optimizer/matcher/expression_matcher.hpp"
#include "duckdb/optimizer/aggregate_rewrite.hpp"
#include "duckdb/function/builtin_function_lookup.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/grouping_sets_optimizer.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_case_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression_nullability.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

namespace duckdb {

struct AggregateCallbackProgress {
	idx_t nodes = 0;
	idx_t expression = 0;
};

static void RewriteAggregateCallbacks(Optimizer &optimizer, unique_ptr<LogicalOperator> &op,
                                      const std::function<void()> &checkpoint,
                                      optional_ptr<AggregateCallbackProgress> progress = nullptr, idx_t depth = 0) {
	if (checkpoint && (!progress || depth == progress->nodes)) {
		checkpoint();
		if (progress) {
			progress->nodes++;
		}
	}
	if (op->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		auto &aggregate_op = op->Cast<LogicalAggregate>();
		idx_t start = 0;
		auto &next = progress ? progress->expression : start;
		for (; next < aggregate_op.expressions.size(); next++) {
			auto &expr = aggregate_op.expressions[next];
			if (checkpoint) {
				checkpoint();
			}
			auto &aggregate = expr->Cast<BoundAggregateExpression>();
			AggregateRewriteInput input(optimizer, aggregate_op, aggregate);
			auto rewrite = TryDirectAggregateRewrite(input);
			if (!rewrite) {
				continue;
			}
			expr = std::move(rewrite);
		}
	}
	for (auto &child : op->children) {
		RewriteAggregateCallbacks(optimizer, child, checkpoint, progress, depth + 1);
	}
}

struct AggregateComparison {
	bool started = false;
	bool charged = false;
	void Advance() {
		next++;
		charged = false;
	}

	idx_t next = 0;
	optional<bool> can_share_count;
};

class AggregateRewriteRule {
public:
	explicit AggregateRewriteRule(Optimizer &optimizer_p) : optimizer(optimizer_p) {
	}
	virtual ~AggregateRewriteRule() = default;

public:
	virtual bool ShouldSkip(const LogicalAggregate &aggr) const = 0;
	virtual bool ShouldRewrite(const LogicalAggregate &aggr, Expression &expr, AggregateComparison &comparison) {
		return true;
	}
	virtual unique_ptr<Expression> Rewrite(unique_ptr<Expression> &expr, vector<reference<Expression>> &bindings,
	                                       vector<unique_ptr<Expression>> &additional_expressions) = 0;
	virtual unique_ptr<Expression>
	CreateProjectionExpression(const BoundAggregateExpression &aggregate, unique_ptr<Expression> aggr_ref,
	                           vector<unique_ptr<Expression>> additional_expressions) = 0;

public:
	void Checkpoint(AggregateComparison &comparison) const {
		if (checkpoint && !comparison.charged) {
			checkpoint();
			comparison.charged = true;
		}
	}
	bool OptimizerDisabled(OptimizerType type) const {
		return disabled ? disabled(type) : optimizer.OptimizerDisabled(type);
	}

public:
	Optimizer &optimizer;
	unique_ptr<ExpressionMatcher> matcher;
	std::function<void()> checkpoint;
	std::function<bool(OptimizerType)> disabled;
};

//! The planned rewrite of one aggregate
struct AnalyzedAggregateRewrite {
	virtual ~AnalyzedAggregateRewrite() = default;

	//! The aggregate that replaces the original aggregate
	unique_ptr<Expression> aggregate;
	//! The helper aggregates of the rewrite. A helper that equals an aggregate of the operator re-uses that aggregate
	vector<unique_ptr<Expression>> helpers;

	//! Whether a projection computes the result of the original aggregate: without one, the rewritten aggregate is
	//! the result
	virtual bool HasProjection() const = 0;
	//! The result of the original aggregate, computed from the rewritten aggregate and the helpers (in the order of
	//! `helpers`)
	virtual unique_ptr<Expression> CreateProjectionExpression(Optimizer &optimizer,
	                                                          unique_ptr<Expression> aggregate_ref,
	                                                          vector<unique_ptr<Expression>> helper_refs) const = 0;
};

static unique_ptr<SetTypesMatcher> GetSmallIntegerTypesMatcher() {
	vector<LogicalType> types {LogicalTypeId::TINYINT,  LogicalTypeId::SMALLINT, LogicalTypeId::INTEGER,
	                           LogicalTypeId::BIGINT,   LogicalTypeId::UTINYINT, LogicalTypeId::USMALLINT,
	                           LogicalTypeId::UINTEGER, LogicalTypeId::UBIGINT};
	return make_uniq<SetTypesMatcher>(std::move(types));
}

//! AVG(x) -> SUM(x) / COUNT(x)
class AvgRewriteRule : public AggregateRewriteRule {
public:
	AvgRewriteRule(Optimizer &optimizer, LogicalOperator &root, NotNullExpressionAnalyzer::InputProof input_proof)
	    : AggregateRewriteRule(optimizer), nullability(optimizer.context, root, std::move(input_proof)) {
		auto op = make_uniq<AggregateExpressionMatcher>();
		op->function = make_uniq<SpecificFunctionMatcher>("avg");
		op->type = make_uniq<NumericTypeMatcher>();
		op->policy = SetMatcher::Policy::ORDERED;
		auto child_matcher = make_uniq<StableExpressionMatcher>();
		child_matcher->type = make_uniq<NumericTypeMatcher>();
		op->matchers.push_back(std::move(child_matcher));
		matcher = std::move(op);

		auto count = make_uniq<AggregateExpressionMatcher>();
		count->function = make_uniq<ManyFunctionMatcher>(identifier_set_t {"count", "count_star"});
		count->policy = SetMatcher::Policy::SOME;
		count_matcher = std::move(count);
	}

public:
	bool ShouldSkip(const LogicalAggregate &aggr) const override {
		return !aggr.grouping_functions.empty();
	}

	bool ShouldRewrite(const LogicalAggregate &aggr, Expression &expr, AggregateComparison &comparison) override {
		auto &child_type = expr.Cast<BoundAggregateExpression>().GetChildren()[0]->GetReturnType();
		if (child_type.id() == LogicalTypeId::DECIMAL && Decimal::IsWide(DecimalType::GetWidth(child_type))) {
			// the wide avg divides its exact sum before the result becomes a DOUBLE, SUM / COUNT would overflow it
			return false;
		}
		// A new DECIMAL(38) SUM can overflow at finalize even when the average fits.
		const bool require_existing_sum =
		    child_type.id() == LogicalTypeId::DECIMAL && child_type.InternalType() == PhysicalType::INT128;
		if (aggr.groups.empty() && !require_existing_sum) {
			return true;
		}
		if (OptimizerDisabled(OptimizerType::COMMON_AGGREGATE)) {
			return false;
		}
		auto &child = *expr.Cast<BoundAggregateExpression>().GetChildren()[0];
		FunctionBinder binder(optimizer.context);
		vector<unique_ptr<Expression>> sum_args;
		sum_args.push_back(child.Copy());
		auto sum = binder.BindAggregateFunction(
		    GetBuiltinAggregateFunction(optimizer.context, "sum", {child.GetReturnType()}), std::move(sum_args));
		if (require_existing_sum) {
			for (; comparison.next < aggr.expressions.size(); comparison.Advance()) {
				auto &other = aggr.expressions[comparison.next];
				Checkpoint(comparison);
				if (sum->Equals(*other)) {
					return true;
				}
			}
			return false;
		}
		vector<unique_ptr<Expression>> count_args;
		count_args.push_back(child.Copy());
		auto count = binder.BindAggregateFunction(
		    GetBuiltinAggregateFunction(optimizer.context, "count", {child.GetReturnType()}), std::move(count_args));

		D_ASSERT(aggr.children.size() == 1);
		auto is_not_null = [&](const Expression &input) {
			if (input.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
				return !input.Cast<BoundConstantExpression>().GetValue().IsNull();
			}
			return nullability.IsNotNull(*aggr.children[0], input);
		};
		if (!comparison.can_share_count) {
			comparison.can_share_count =
			    !OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION) && is_not_null(child);
		}
		for (; comparison.next < aggr.expressions.size(); comparison.Advance()) {
			auto &other = aggr.expressions[comparison.next];
			Checkpoint(comparison);
			// Identical AVGs already share their native state.
			if (expr.Equals(*other)) {
				continue;
			}
			if (sum->Equals(*other) || count->Equals(*other)) {
				return true;
			}
			if (!*comparison.can_share_count || other->IsVolatile()) {
				continue;
			}
			vector<reference<Expression>> bindings;
			if (!count_matcher->Match(*other, bindings) && !matcher->Match(*other, bindings)) {
				continue;
			}
			auto &children = other->Cast<BoundAggregateExpression>().GetChildren();
			if (children.empty() || (children.size() == 1 && is_not_null(*children[0]))) {
				return true;
			}
		}
		return false;
	}

	unique_ptr<Expression> Rewrite(unique_ptr<Expression> &expr, vector<reference<Expression>> &bindings,
	                               vector<unique_ptr<Expression>> &additional_expressions) override {
		FunctionBinder function_binder(optimizer.context);

		// Move the child out of AVG(x)
		auto avg_child = std::move(bindings[0].get().Cast<BoundAggregateExpression>().GetChildrenMutable()[0]);

		// Replace AVG(x) with SUM(x)
		auto sum_fun = GetBuiltinAggregateFunction(optimizer.context, "sum", {avg_child->GetReturnType()});
		vector<unique_ptr<Expression>> args;
		args.push_back(std::move(avg_child));
		auto count_arg = args.back()->Copy();
		expr = function_binder.BindAggregateFunction(sum_fun, std::move(args));

		return count_arg;
	}

	unique_ptr<Expression> CreateProjectionExpression(const BoundAggregateExpression &aggregate,
	                                                  unique_ptr<Expression> aggr_ref,
	                                                  vector<unique_ptr<Expression>> additional_expressions) override {
		// SMALLINT averages use a narrower accumulator even though SUM also returns HUGEINT.
		const auto &type = aggregate.GetChildren()[0]->GetReturnType();
		const auto input_type = type.id();
		if (input_type == LogicalTypeId::DECIMAL) {
			auto small = make_uniq<BoundConstantExpression>(Value::BOOLEAN(type.InternalType() == PhysicalType::INT16));
			return optimizer.BindScalarFunction(InternalDecimalAvgFinalizeFun::Name, std::move(aggr_ref),
			                                    std::move(additional_expressions[0]), std::move(small));
		}
		if (input_type == LogicalTypeId::INTEGER || input_type == LogicalTypeId::BIGINT ||
		    input_type == LogicalTypeId::HUGEINT) {
			return optimizer.BindScalarFunction(InternalIntegerAvgFinalizeFun::Name, std::move(aggr_ref),
			                                    std::move(additional_expressions[0]));
		}
		return optimizer.BindScalarFunction("/", std::move(aggr_ref), std::move(additional_expressions[0]));
	}

private:
	NotNullExpressionAnalyzer nullability;
	unique_ptr<ExpressionMatcher> count_matcher;
};

//! SUM(x + C) -> SUM(x) + C * COUNT(x)
//! SUM(x - C) -> SUM(x) - C * COUNT(x)
//! SUM(C - x) -> C * COUNT(x) - SUM(x)
class SumRewriteRule : public AggregateRewriteRule {
public:
	explicit SumRewriteRule(Optimizer &optimizer) : AggregateRewriteRule(optimizer) {
		// Match SUM(x + C), SUM(C + x), SUM(x - C) or SUM(C - x) on integer types
		auto op = make_uniq<AggregateExpressionMatcher>();
		op->function = make_uniq<SpecificFunctionMatcher>("sum");
		op->policy = SetMatcher::Policy::UNORDERED;

		auto arithmetic = make_uniq<FunctionExpressionMatcher>();
		arithmetic->function = make_uniq<ManyFunctionMatcher>(identifier_set_t {"+", "-"});
		arithmetic->type = make_uniq<IntegerTypeMatcher>();
		auto child_constant_matcher = make_uniq<ConstantExpressionMatcher>();
		auto child_expression_matcher = make_uniq<StableExpressionMatcher>();
		child_constant_matcher->type = GetSmallIntegerTypesMatcher();
		child_expression_matcher->type = GetSmallIntegerTypesMatcher();
		arithmetic->matchers.push_back(std::move(child_constant_matcher));
		arithmetic->matchers.push_back(std::move(child_expression_matcher));
		arithmetic->policy = SetMatcher::Policy::SOME;
		op->matchers.push_back(std::move(arithmetic));

		matcher = std::move(op);
	}

public:
	bool ShouldSkip(const LogicalAggregate &aggr) const override {
		return !aggr.grouping_functions.empty();
	}

	bool ShouldRewrite(const LogicalAggregate &aggr, Expression &expr, AggregateComparison &comparison) override {
		auto &arithmetic = GetArithmetic(expr);
		// unsigned subtraction commonly underflows and throws, and the rewrite would hide that error
		if (arithmetic.Function().GetName() == "-" && !arithmetic.GetReturnType().IsSigned()) {
			return false;
		}
		if (aggr.groups.empty()) {
			return true;
		}
		if (OptimizerDisabled(OptimizerType::COMMON_AGGREGATE)) {
			return false;
		}
		// the added COUNT(x) is extra per-group state, so only rewrite if SUM(x) or COUNT(x) is shared
		auto &argument = *arithmetic.GetChildren()[1 - GetConstantIndex(arithmetic)];
		for (; comparison.next < aggr.expressions.size(); comparison.Advance()) {
			auto &other = aggr.expressions[comparison.next];
			Checkpoint(comparison);
			if (expr.Equals(*other)) {
				continue;
			}
			if (ComputesSumOrCount(*other, argument)) {
				return true;
			}
		}
		return false;
	}

	unique_ptr<Expression> Rewrite(unique_ptr<Expression> &, vector<reference<Expression>> &bindings,
	                               vector<unique_ptr<Expression>> &additional_expressions) override {
		auto &sum = bindings[0].get().Cast<BoundAggregateExpression>();
		auto &arithmetic = bindings[1].get().Cast<BoundFunctionExpression>();
		const auto const_idx = GetConstantIndex(arithmetic);
		const bool is_subtract = arithmetic.Function().GetName() == "-";
		const bool sum_is_left = !is_subtract || const_idx == 1;
		auto const_expr = std::move(arithmetic.GetChildrenMutable()[const_idx]);
		auto main_expr = std::move(arithmetic.GetChildrenMutable()[1 - const_idx]);

		// Turn SUM(x +/- C) into SUM(x) - this destroys the arithmetic expression
		sum.GetChildrenMutable()[0] = main_expr->Copy();

		additional_expressions.push_back(std::move(const_expr));
		additional_expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(is_subtract)));
		additional_expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(sum_is_left)));
		return main_expr;
	}

	unique_ptr<Expression> CreateProjectionExpression(const BoundAggregateExpression &aggregate,
	                                                  unique_ptr<Expression> aggr_ref,
	                                                  vector<unique_ptr<Expression>> additional_expressions) override {
		const auto &aggr_type = aggregate.GetReturnType();
		// additional_expressions: the const, whether it is a subtraction, whether SUM(x) is the left operand,
		// the COUNT(x) ref
		auto cast_const =
		    BoundCastExpression::AddCastToType(optimizer.context, std::move(additional_expressions[0]), aggr_type);
		auto is_subtract = additional_expressions[1]->Cast<BoundConstantExpression>().GetValue().GetValue<bool>();
		auto sum_is_left = additional_expressions[2]->Cast<BoundConstantExpression>().GetValue().GetValue<bool>();
		auto cast_count =
		    BoundCastExpression::AddCastToType(optimizer.context, std::move(additional_expressions[3]), aggr_type);
		auto multiply = optimizer.BindScalarFunction("*", std::move(cast_count), std::move(cast_const));
		const Identifier function_name = is_subtract ? "-" : "+";
		if (sum_is_left) {
			return optimizer.BindScalarFunction(function_name, std::move(aggr_ref), std::move(multiply));
		}
		return optimizer.BindScalarFunction(function_name, std::move(multiply), std::move(aggr_ref));
	}

private:
	static idx_t GetConstantIndex(const BoundFunctionExpression &arithmetic) {
		return arithmetic.GetChildren()[0]->GetExpressionType() == ExpressionType::VALUE_CONSTANT ? 0 : 1;
	}

	BoundFunctionExpression &GetArithmetic(Expression &expr) {
		vector<reference<Expression>> bindings;
		if (!matcher->Match(expr, bindings)) {
			throw InternalException("SumRewriteRule: expression does not match SUM(x +/- C)");
		}
		return bindings[1].get().Cast<BoundFunctionExpression>();
	}

	//! Whether expr is SUM(argument), COUNT(argument) or SUM(argument +/- C)
	bool ComputesSumOrCount(Expression &expr, const Expression &argument) {
		vector<reference<Expression>> bindings;
		if (matcher->Match(expr, bindings)) {
			auto &arithmetic = bindings[1].get().Cast<BoundFunctionExpression>();
			return arithmetic.GetChildren()[1 - GetConstantIndex(arithmetic)]->Equals(argument);
		}
		auto &aggregate = expr.Cast<BoundAggregateExpression>();
		if (aggregate.GetFilter() || aggregate.GetOrderBys() ||
		    aggregate.GetAggregateType() != AggregateType::NON_DISTINCT) {
			return false;
		}
		const auto &name = aggregate.Function().GetName();
		auto &children = aggregate.GetChildren();
		return (name == "sum" || name == "count") && children.size() == 1 && children[0]->Equals(argument);
	}
};

//! list(expr ORDER BY expr <sense> <nulls>) => list_sort(list(expr), <sense>, <nulls>)
class BindingMatcher : public ExpressionMatcher {
public:
	explicit BindingMatcher(idx_t binding_idx) : ExpressionMatcher(ExpressionClass::INVALID), binding_idx(binding_idx) {
	}

	bool Match(Expression &expr, vector<reference<Expression>> &bindings) override {
		if (!expr.Equals(bindings[binding_idx])) {
			return false;
		}
		bindings.push_back(expr);
		return true;
	}

	const idx_t binding_idx;
};

class OrderedAggregateMatcher : public ExpressionMatcher {
public:
	OrderedAggregateMatcher() : ExpressionMatcher(ExpressionClass::BOUND_AGGREGATE) {
	}

	bool Match(Expression &expr_p, vector<reference<Expression>> &bindings) override {
		if (!ExpressionMatcher::Match(expr_p, bindings)) {
			return false;
		}
		auto &expr = expr_p.Cast<BoundAggregateExpression>();
		// don't rewrite state-export aggregates - list(x ORDER BY x) EXPORT_STATE would become
		// list_sort(list(x) EXPORT_STATE, ...), which cannot bind list_sort on the AGGREGATE_STATE result
		if (expr.StateExportMode() == AggregateStateExportMode::STATE_EXPORT) {
			return false;
		}
		if (!FunctionMatcher::Match(function, expr.Function().GetName())) {
			return false;
		}
		if (!SetMatcher::Match(matchers, expr.GetChildrenMutable(), bindings, policy)) {
			return false;
		}
		if (!expr.GetOrderBys() && !order_bys.empty()) {
			return false;
		}
		if (order_bys.size() != expr.GetOrderBys()->orders.size()) {
			return false;
		}
		for (idx_t i = 0; i < order_bys.size(); ++i) {
			if (!order_bys[i]->Match(*expr.GetOrderBys()->orders[i].expression, bindings)) {
				return false;
			}
		}
		return true;
	}

	//! The matchers for the child expressions
	vector<unique_ptr<ExpressionMatcher>> matchers;
	//! The function name to match
	unique_ptr<FunctionMatcher> function;
	//! The set matcher matching policy to use
	SetMatcher::Policy policy;
	//! The matchers for the order by expressions
	vector<unique_ptr<ExpressionMatcher>> order_bys;
};

class ListRewriteRule : public AggregateRewriteRule {
public:
	explicit ListRewriteRule(Optimizer &optimizer) : AggregateRewriteRule(optimizer) {
		auto op = make_uniq<OrderedAggregateMatcher>();
		op->function = make_uniq<SpecificFunctionMatcher>("list");
		op->policy = SetMatcher::Policy::ORDERED;
		op->matchers.push_back(make_uniq<StableExpressionMatcher>());
		op->order_bys.emplace_back(make_uniq<BindingMatcher>(idx_t(1)));

		matcher = std::move(op);
	}

	bool ShouldSkip(const LogicalAggregate &aggr) const override {
		return false;
	}

	unique_ptr<Expression> Rewrite(unique_ptr<Expression> &expr, vector<reference<Expression>> &bindings,
	                               vector<unique_ptr<Expression>> &additional_expressions) override;

	unique_ptr<Expression> CreateProjectionExpression(const BoundAggregateExpression &, unique_ptr<Expression> aggr_ref,
	                                                  vector<unique_ptr<Expression>> addnl) override {
		return optimizer.BindScalarFunction("list_sort", std::move(aggr_ref), std::move(addnl[0]), std::move(addnl[1]));
	}
};

unique_ptr<Expression> ListRewriteRule::Rewrite(unique_ptr<Expression> &expr, vector<reference<Expression>> &bindings,
                                                vector<unique_ptr<Expression>> &additional_expressions) {
	auto &aggr = bindings[0].get().Cast<BoundAggregateExpression>();

	auto &order_bys = aggr.GetOrderBysMutable();
	auto &order_by = order_bys->orders[0];

	auto sense = make_uniq<BoundConstantExpression>(EnumUtil::ToChars(order_by.type));
	auto nulls = make_uniq<BoundConstantExpression>(EnumUtil::ToChars(order_by.null_order));

	additional_expressions.emplace_back(std::move(sense));
	additional_expressions.emplace_back(std::move(nulls));

	order_bys.reset();

	return nullptr;
}

//! f(CASE WHEN c THEN x END) -> f(x) FILTER (WHERE c), so that the state is only updated for the matching rows and
//! aggregates that share a condition evaluate it once per chunk. The rewritten forms are the kinds below.
//!
//! Where the aggregate returns a row for an empty input (no groups, or a grouping set without columns), the ELSE 0
//! forms are wrapped in CASE WHEN count(*) > 0 THEN ... END: the sum over no rows is NULL.
//!
//! The CASE only evaluates x for the matching rows, whereas the FILTER form evaluates it for every row. Hence x must
//! not be able to throw and must not be volatile.
enum class CaseToFilterKind : uint8_t {
	//! f(CASE WHEN c THEN x END) -> f(x) FILTER (WHERE c)
	//! for sum / count / avg / min / max / bool_and / bool_or: both are NULL (0 for count) without a matching row.
	//! A DISTINCT stays on the aggregate: the distinct values of the CASE are the distinct x of the matching rows and
	//! a NULL, which these aggregates ignore. An existing FILTER (WHERE p) becomes FILTER (WHERE p AND c)
	FILTERED_AGGREGATE,
	//! count(CASE WHEN c THEN k END) -> count(*) FILTER (WHERE c)
	//! for a non-NULL constant k. Not under DISTINCT: count(DISTINCT CASE WHEN c THEN k END) is 0 or 1, and is
	//! rewritten as a FILTERED_AGGREGATE to count(DISTINCT k) FILTER (WHERE c)
	FILTERED_COUNT_STAR,
	//! sum(CASE WHEN c THEN x ELSE 0 END) -> coalesce(sum(x) FILTER (WHERE c), 0)
	//! if x is provably not NULL
	COALESCED_SUM,
	//! sum(CASE WHEN c THEN x ELSE 0 END) -> CASE WHEN count(*) > count(*) FILTER (WHERE c)
	//!                                            THEN coalesce(sum(x) FILTER (WHERE c), 0)
	//!                                            ELSE sum(x) FILTER (WHERE c) END
	//! if x is nullable: a group in which every row matches and every x is NULL is NULL (a sum over NULLs), any other
	//! group without a non-NULL matching x holds a row that contributed the ELSE 0
	NULLABLE_SUM,
	//! sum(CASE WHEN c THEN k ELSE 0 END) -> count(*) FILTER (WHERE c) * k
	//! for an integer constant k
	SCALED_COUNT
};

//! The rewrite of one conditional aggregate: its kind, and what the projection above the aggregate needs
struct CaseToFilterRewrite : public AnalyzedAggregateRewrite {
	CaseToFilterRewrite(CaseToFilterKind kind_p, LogicalType result_type_p)
	    : kind(kind_p), result_type(std::move(result_type_p)) {
	}

	CaseToFilterKind kind;
	//! The type of the original aggregate
	LogicalType result_type;
	//! The constant of the projection, typed as the sum: the 0 of coalesce(.., 0) or the factor k of the count
	Value constant;
	//! The helper count(*) FILTER (WHERE c) of NULLABLE_SUM: the number of matching rows
	optional_idx matching_count;
	//! The helper count(*): the number of rows, for NULLABLE_SUM and for the other ELSE 0 kinds if the aggregate
	//! returns a row for an empty input
	optional_idx row_count;

	static bool HasProjection(CaseToFilterKind kind) {
		return kind != CaseToFilterKind::FILTERED_AGGREGATE && kind != CaseToFilterKind::FILTERED_COUNT_STAR;
	}
	bool HasProjection() const override {
		return HasProjection(kind);
	}

	unique_ptr<Expression> CreateProjectionExpression(Optimizer &optimizer, unique_ptr<Expression> aggregate_ref,
	                                                  vector<unique_ptr<Expression>> helper_refs) const override {
		unique_ptr<Expression> result;
		switch (kind) {
		case CaseToFilterKind::COALESCED_SUM:
		case CaseToFilterKind::NULLABLE_SUM: {
			// coalesce(sum(x) FILTER (WHERE c), 0)
			auto coalesce = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE, result_type);
			coalesce->GetChildrenMutable().push_back(aggregate_ref->Copy());
			coalesce->GetChildrenMutable().push_back(make_uniq<BoundConstantExpression>(constant));
			if (kind == CaseToFilterKind::NULLABLE_SUM) {
				// only a group with a row that did not match holds the ELSE 0: without one the sum is the result
				auto has_else_rows = BoundComparisonExpression::Create(
				    ExpressionType::COMPARE_GREATERTHAN, std::move(helper_refs[row_count.GetIndex()]),
				    std::move(helper_refs[matching_count.GetIndex()]));
				return make_uniq<BoundCaseExpression>(std::move(has_else_rows), std::move(coalesce),
				                                      std::move(aggregate_ref));
			}
			result = std::move(coalesce);
			break;
		}
		case CaseToFilterKind::SCALED_COUNT:
			// count(*) FILTER (WHERE c) * k
			result = BoundCastExpression::AddCastToType(optimizer.context, std::move(aggregate_ref), result_type);
			if (constant != Value::Numeric(result_type, 1)) {
				result =
				    optimizer.BindScalarFunction("*", std::move(result), make_uniq<BoundConstantExpression>(constant));
				result = BoundCastExpression::AddCastToType(optimizer.context, std::move(result), result_type);
			}
			break;
		default:
			throw InternalException("CaseToFilterRewrite: the filtered aggregate is the result");
		}
		if (!row_count.IsValid()) {
			return result;
		}
		// the sum over an empty input is NULL
		auto has_rows = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
		                                                  std::move(helper_refs[row_count.GetIndex()]),
		                                                  make_uniq<BoundConstantExpression>(Value::BIGINT(0)));
		return make_uniq<BoundCaseExpression>(std::move(has_rows), std::move(result),
		                                      make_uniq<BoundConstantExpression>(Value(result_type)));
	}
};

static bool IsSafeFilterCast(const Expression &expr) {
	if (!BoundCastExpression::IsCast(expr)) {
		return false;
	}
	auto &cast = expr.Cast<BoundFunctionExpression>();
	if (!BoundCastExpression::HasValidBindData(cast) || BoundCastExpression::IsTryCast(cast)) {
		return false;
	}
	auto &child = BoundCastExpression::Child(cast);
	auto &bound = BoundCastExpression::GetBoundCast(cast);
	if (child.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT ||
	    RuntimeFilterCastUtil::RuntimeFilterCastCanFail(child.GetReturnType(), cast.GetReturnType()) ||
	    cast.IsVolatile() || bound.IsFallible() || bound.GetCastData() || bound.HasInitLocalState()) {
		return false;
	}
	// A shared statistics callback alone does not identify the function that will evaluate the literal.
	CastFunctionSet defaults;
	auto input = GetCastFunctionInput::Default();
	return bound.Equals(defaults.GetCastFunction(child.GetReturnType(), cast.GetReturnType(), input));
}

bool AggregateFunctionRewriter::CanPropagateFilter(const Expression &predicate, const std::function<void()> &checkpoint,
                                                   const std::function<bool(const BoundColumnRefExpression &)> &bind) {
	// Do not invoke arbitrary functions again when folding projected predicates.
	vector<reference<const Expression>> pending {predicate};
	while (!pending.empty()) {
		checkpoint();
		auto &expr = pending.back().get();
		pending.pop_back();
		if (bind && expr.GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF &&
		    !bind(expr.Cast<BoundColumnRefExpression>())) {
			return false;
		}
		auto type = expr.GetExpressionType();
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_CONJUNCTION &&
		    expr.GetExpressionClass() != ExpressionClass::BOUND_REF &&
		    expr.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF &&
		    expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT && type != ExpressionType::OPERATOR_IS_NULL &&
		    type != ExpressionType::OPERATOR_IS_NOT_NULL && !BoundComparisonExpression::IsComparison(expr) &&
		    !IsSafeFilterCast(expr)) {
			return false;
		}
		ExpressionIterator::EnumerateChildren(expr, [&](const Expression &child) { pending.emplace_back(child); });
	}
	return true;
}

class CaseToFilterRule {
public:
	CaseToFilterRule(Optimizer &optimizer_p, LogicalOperator &root, bool use_statistics_p, bool preserve_distinct_p)
	    : optimizer(optimizer_p), nullability(optimizer_p.context, root),
	      use_statistics(use_statistics_p && !optimizer_p.OptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION)),
	      preserve_distinct(preserve_distinct_p) {
	}

private:
	//! The parts of f(CASE WHEN c THEN x [ELSE 0] END), an aggregate that passed the preconditions of the rule
	struct ConditionalAggregate {
		optional_ptr<const BoundAggregateExpression> aggregate;
		//! c
		optional_ptr<const Expression> condition;
		//! x
		optional_ptr<const Expression> value;
		//! p of an existing FILTER (WHERE p)
		optional_ptr<const Expression> filter;
		//! Whether the CASE has an ELSE 0 (under sum) instead of an ELSE NULL
		bool else_zero = false;

		const string &FunctionName() const {
			return aggregate->Function().GetName().GetIdentifierName();
		}
	};

private:
	static bool IsRewritableFunction(const string &name) {
		static constexpr const char *FUNCTIONS[] = {"sum", "count", "avg", "min", "max", "bool_and", "bool_or"};
		for (auto &function_name : FUNCTIONS) {
			if (name == function_name) {
				return true;
			}
		}
		return false;
	}

	static bool IsNonNullConstant(const Expression &expr) {
		return expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
		       !expr.Cast<BoundConstantExpression>().GetValue().IsNull();
	}

	static bool IsZero(const Value &value) {
		if (value.IsNull() || !value.type().IsNumeric()) {
			return false;
		}
		return value == Value::Numeric(value.type(), 0);
	}

	//! Whether the expression is an aggregate over a single-branch CASE that passes the preconditions of the rule
	static bool MatchConditionalAggregate(const Expression &expr, ConditionalAggregate &result) {
		if (expr.GetExpressionClass() != ExpressionClass::BOUND_AGGREGATE) {
			return false;
		}
		auto &aggr = expr.Cast<BoundAggregateExpression>();
		if (aggr.StateExportMode() == AggregateStateExportMode::STATE_EXPORT || aggr.GetOrderBys() ||
		    aggr.GetChildren().size() != 1) {
			return false;
		}
		if (aggr.GetFilter()) {
			// the rewritten aggregate has the filter `p AND c`, which evaluates p or c for a part of the rows only
			auto &filter = *aggr.GetFilter();
			if (filter.IsVolatile() || !filter.IsConsistent() || filter.CanThrow() || filter.HasSubquery()) {
				return false;
			}
		}
		auto &name = aggr.Function().GetName().GetIdentifierName();
		if (!IsRewritableFunction(name)) {
			return false;
		}
		auto &child = *aggr.GetChildren()[0];
		if (child.GetExpressionClass() != ExpressionClass::BOUND_CASE) {
			return false;
		}
		auto &case_expr = child.Cast<BoundCaseExpression>();
		if (case_expr.Operand() || case_expr.CaseChecks().size() != 1) {
			return false;
		}
		auto &when_expr = *case_expr.CaseChecks()[0].when_expr;
		auto &then_expr = *case_expr.CaseChecks()[0].then_expr;
		auto &else_expr = case_expr.Else();
		if (when_expr.IsVolatile() || !when_expr.IsConsistent() || when_expr.HasSubquery() || when_expr.IsAggregate() ||
		    when_expr.IsWindow()) {
			return false;
		}
		// the CASE evaluates the THEN branch for the matching rows only, the FILTER form for every row
		if (then_expr.CanThrow() || then_expr.IsVolatile() || then_expr.HasSubquery()) {
			return false;
		}
		// min / max over strings or nested types update their state faster from the vector of the CASE than from a
		// slice of the argument
		if ((name == "min" || name == "max") && !TypeIsConstantSize(then_expr.GetReturnType().InternalType())) {
			return false;
		}
		const auto is_sum = name == "sum";
		// the sum of the distinct values adds them in the order of the hash table that holds them, which is another
		// order once the values of the rows that do not match are no longer part of it
		if ((is_sum || name == "avg") && aggr.IsDistinct() && then_expr.GetReturnType().IsFloating()) {
			return false;
		}
		// sum and avg add value * count for a constant input vector instead of adding the value count times, which
		// is another floating point number. A constant THEN branch is such a vector in every chunk: the filtered sum
		// would never be the sum of the CASE form, so that it keeps its CASE. A column is not covered by this: it
		// only is a constant vector where the scan or a join hands one out (a constant or RLE segment, the one-row
		// side of a cross join), and there every sum over it adds the product - with a user-written FILTER, too
		if ((is_sum || name == "avg") && then_expr.GetReturnType().IsFloating() &&
		    then_expr.GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
		// the binder casts the branches to the type of the CASE, so that f(x) binds like f(CASE ...)
		if (then_expr.GetReturnType() != child.GetReturnType()) {
			return false;
		}
		if (else_expr.GetExpressionClass() != ExpressionClass::BOUND_CONSTANT) {
			return false;
		}
		auto &else_value = else_expr.Cast<BoundConstantExpression>().GetValue();
		if (!else_value.IsNull()) {
			// the ELSE 0 forms count the rows of the group: these counts are not those of the rows that pass an
			// existing filter, and the 0 is one of the distinct values
			if (!is_sum || !IsZero(else_value) || aggr.GetFilter() || aggr.IsDistinct()) {
				return false;
			}
		}
		result.aggregate = aggr;
		result.condition = when_expr;
		result.value = then_expr;
		result.filter = aggr.GetFilter().get();
		result.else_zero = !else_value.IsNull();
		return true;
	}

	//! Whether the function returns a value whenever its arguments are values. The default NULL handling only states
	//! that a NULL argument gives NULL, not the converse (struct_extract of a NULL field, list_extract past the end)
	static bool PreservesNotNull(const BoundFunctionExpression &function) {
		if (function.Function().GetNullHandling() != FunctionNullHandling::DEFAULT_NULL_HANDLING) {
			return false;
		}
		auto &name = function.Function().GetName().GetIdentifierName();
		return function.IsOperator() && (name == "+" || name == "-" || name == "*");
	}

	//! Whether the expression is provably not NULL at the output of the operator
	bool IsNotNull(LogicalOperator &input, const Expression &expr) {
		switch (expr.GetExpressionClass()) {
		case ExpressionClass::BOUND_CONSTANT:
			return IsNonNullConstant(expr);
		case ExpressionClass::BOUND_COLUMN_REF:
			return use_statistics && nullability.IsNotNull(input, expr);
		case ExpressionClass::BOUND_FUNCTION: {
			auto &function = expr.Cast<BoundFunctionExpression>();
			if (BoundCastExpression::IsCast(expr)) {
				// a cast between numeric types returns a value or throws
				auto &source = BoundCastExpression::Child(function);
				return !BoundCastExpression::IsTryCast(function) && source.GetReturnType().IsNumeric() &&
				       expr.GetReturnType().IsNumeric() && IsNotNull(input, source);
			}
			if (!PreservesNotNull(function) || function.GetChildren().empty()) {
				return false;
			}
			for (auto &child : function.GetChildren()) {
				if (!IsNotNull(input, *child)) {
					return false;
				}
			}
			return true;
		}
		default:
			return false;
		}
	}

	//! These rewrites need no input nullability proof or auxiliary state for nonempty grouping keys.
	static optional<CaseToFilterKind> GetIndependentKind(const ConditionalAggregate &input) {
		auto &value = *input.value;
		if (!input.else_zero) {
			if (input.FunctionName() == "count" && IsNonNullConstant(value) && !input.aggregate->IsDistinct()) {
				return CaseToFilterKind::FILTERED_COUNT_STAR;
			}
			return CaseToFilterKind::FILTERED_AGGREGATE;
		}
		// k * count(*) is only the exact sum for an integer k
		const auto sum_type = input.aggregate->GetReturnType().id();
		if (IsNonNullConstant(value) && value.GetReturnType().IsIntegral() &&
		    (sum_type == LogicalTypeId::HUGEINT || sum_type == LogicalTypeId::UHUGEINT)) {
			return CaseToFilterKind::SCALED_COUNT;
		}
		return nullopt;
	}

	// Only ordinary updates that survive CASE conversion can keep a companion on the clustered path.
	static bool NeedsClusteredCompanion(const LogicalAggregate &aggr, optional_ptr<idx_t> clustered = nullptr) {
		idx_t guaranteed = 0;
		bool sensitive = false;
		for (auto &expr : aggr.expressions) {
			auto &state = expr->Cast<BoundAggregateExpression>();
			ConditionalAggregate input;
			if (state.GetFilter() || state.IsDistinct() || !state.Function().HasStateClusterUpdateCallback()) {
				continue;
			}
			if (clustered) {
				++*clustered;
			}
			if (MatchConditionalAggregate(state, input)) {
				continue;
			}
			// Only some grouping sets may eliminate the sort and expose the direct update.
			if (!state.GetOrderBys()) {
				guaranteed++;
			}
			sensitive |= state.Function().GetOrderDependent() == AggregateOrderDependent::ORDER_DEPENDENT;
		}
		return sensitive && !BaseAggregateHashTable::CanCluster(guaranteed);
	}

	optional<bool> needs_clustered_companion;
	idx_t cascade_updates = 0;
	bool defer_empty_count = false;

	CaseToFilterKind GetKind(LogicalAggregate &aggr, const ConditionalAggregate &input) {
		auto kind = GetIndependentKind(input);
		if (kind) {
			return *kind;
		}
		auto &value = *input.value;
		if (!IsNotNull(*aggr.children[0], value)) {
			return CaseToFilterKind::NULLABLE_SUM;
		}
		if (input.aggregate->DeferredCaseNeedsRowCount().value_or(false)) {
			if (!needs_clustered_companion) {
				needs_clustered_companion = NeedsClusteredCompanion(aggr);
			}
			if (*needs_clustered_companion) {
				return CaseToFilterKind::NULLABLE_SUM;
			}
		}
		return CaseToFilterKind::COALESCED_SUM;
	}

	//! Binds count(*), with an optional filter
	unique_ptr<Expression> BindCountStar(unique_ptr<Expression> filter) const {
		FunctionBinder function_binder(optimizer.context);
		auto count_fun = GetBuiltinAggregateFunction(optimizer.context, CountFun::Name, {});
		return function_binder.BindAggregateFunction(count_fun, {}, std::move(filter), AggregateType::NON_DISTINCT);
	}

	//! The filter of the rewritten aggregate: c, or `p AND c` for an aggregate with a FILTER (WHERE p). A row passes
	//! it if p and c are both true, which are the rows that the CASE aggregate reads a value for
	static unique_ptr<Expression> GetFilter(const ConditionalAggregate &input) {
		if (!input.filter) {
			return input.condition->Copy();
		}
		return make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND, input.filter->Copy(),
		                                             input.condition->Copy());
	}

	//! Binds the filtered aggregate that replaces the conditional aggregate, or returns nullptr if it cannot replace it
	unique_ptr<Expression> BindFiltered(const ConditionalAggregate &input, CaseToFilterKind kind) const {
		auto &aggr = *input.aggregate;
		unique_ptr<Expression> result;
		if (kind == CaseToFilterKind::FILTERED_COUNT_STAR || kind == CaseToFilterKind::SCALED_COUNT) {
			result = BindCountStar(GetFilter(input));
			if (result->GetReturnType() != LogicalType::BIGINT) {
				return nullptr;
			}
		} else {
			auto function = TryGetBuiltinAggregateFunction(optimizer.context, aggr.Function().GetName(),
			                                               {input.value->GetReturnType()});
			if (!function) {
				return nullptr;
			}
			FunctionBinder function_binder(optimizer.context);
			vector<unique_ptr<Expression>> children;
			children.push_back(input.value->Copy());
			result = function_binder.BindAggregateFunction(function, std::move(children), GetFilter(input),
			                                               aggr.GetAggregateType());
			if (result->GetReturnType() != aggr.GetReturnType()) {
				return nullptr;
			}
		}
		result->SetAlias(aggr.GetAlias());
		return result;
	}

	//! Whether the aggregate returns a row for an empty input
	static bool HasEmptyGroupingSet(const LogicalAggregate &aggr) {
		if (aggr.groups.empty()) {
			return true;
		}
		for (auto &grouping_set : aggr.grouping_sets) {
			if (grouping_set.empty()) {
				return true;
			}
		}
		return false;
	}

	// A cascade exports the original CASE states. Count updates whose filters disappear
	// before deciding whether converting another CASE can remove the last companion.
	void CheckFilteredUpdates(LogicalAggregate &aggr) {
		if (BaseAggregateHashTable::CanCluster(cascade_updates) || !use_statistics ||
		    aggr.children.front()->type != LogicalOperatorType::LOGICAL_GET) {
			return;
		}
		auto &scan = aggr.children.front()->Cast<LogicalGet>();
		if (scan.table_filters.ColumnFilterCount() || !scan.GetTable()) {
			return;
		}
		column_binding_map_t<unique_ptr<BaseStatistics>> columns;
		auto bind = [&](const BoundColumnRefExpression &ref) {
			const auto key = ref.Binding();
			if (ref.Depth() || key.table_index != scan.table_index ||
			    key.column_index.GetIndex() >= scan.GetColumnIds().size()) {
				return false;
			}
			if (!columns.count(key)) {
				auto stats =
				    StatisticsPropagator::GetColumnStatistics(optimizer.context, scan, scan.GetColumnIndex(key));
				if (!stats || !stats->GetType().EqualsIncludingCollation(ref.GetReturnType())) {
					return false;
				}
				columns.emplace(key, std::move(stats));
			}
			return true;
		};
		auto always_true = [&](unique_ptr<Expression> predicate) {
			StatisticsPropagator propagator(optimizer.context, checkpoint);
			propagator.PropagateExpressionStatistics(predicate, std::move(columns));
			columns = propagator.GetStatisticsMap();
			return IsNonNullConstant(*predicate) &&
			       BooleanValue::Get(predicate->Cast<BoundConstantExpression>().GetValue());
		};
		vector<idx_t> conjunctions;
		idx_t available = cascade_updates;
		unordered_set<idx_t> removable;
		for (idx_t i = 0; i < aggr.expressions.size(); i++) {
			checkpoint();
			auto &state = aggr.expressions[i]->Cast<BoundAggregateExpression>();
			if (state.IsDistinct() || state.GetOrderBys()) {
				return;
			}
			auto &filter = state.GetFilter();
			if (!state.Function().HasStateClusterUpdateCallback() || !filter) {
				continue;
			}
			if (!AggregateFunctionRewriter::CanPropagateFilter(*filter, checkpoint, bind)) {
				return;
			}
			if (!always_true(filter->Copy())) {
				continue;
			}
			available++;
			if (filter->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION) {
				conjunctions.push_back(i);
			}
			ConditionalAggregate input;
			if (MatchConditionalAggregate(state, input)) {
				if (!AggregateFunctionRewriter::CanPropagateFilter(*input.condition, checkpoint, bind)) {
					return;
				}
				if (!always_true(input.condition->Copy())) {
					removable.insert(i);
				}
			}
		}
		if (!BaseAggregateHashTable::CanCluster(available)) {
			return;
		}
		idx_t shared = 0;
		if (!conjunctions.empty() && !optimizer.OptimizerDisabled(OptimizerType::COMMON_SUBEXPRESSIONS)) {
			shared = CommonSubExpressionOptimizer::CountSharedConjunctionFilters(
			    aggr, conjunctions, {},
			    [&](unique_ptr<Expression> predicate) { return !always_true(std::move(predicate)); }, optional_idx(),
			    checkpoint);
		}
		// A shared operand can keep a filter live even when its unprojected copy folds away.
		const bool clustered = BaseAggregateHashTable::CanCluster(available - shared);
		for (auto &expr : aggr.expressions) {
			checkpoint();
			auto &state = expr->Cast<BoundAggregateExpression>();
			auto &function = state.FunctionMutable();
			if (state.GetFilter() || !function.HasStateClusterUpdateCallback() ||
			    function.GetOrderDependent() != AggregateOrderDependent::ORDER_DEPENDENT) {
				continue;
			}
			if (clustered) {
				function.GetProperties().SetProperty(AggregateFunctionRewriter::REQUIRES_CLUSTERED_UPDATE,
				                                     Value::BOOLEAN(true));
			} else if (function.HasStateUpdateCallback()) {
				function.SetStateClusterUpdateCallback(nullptr);
			}
		}
		if (clustered) {
			cascade_updates = available;
			filtered_updates = std::move(removable);
		}
	}

	unordered_set<idx_t> filtered_updates;

public:
	bool BeginAggregate(LogicalAggregate &aggr) {
		needs_clustered_companion.reset();
		filtered_updates.clear();
		cascade_updates = 0;
		defer_empty_count = false;
		if (!defer || !defer(aggr)) {
			if (before_grouping_sets && aggr.grouping_sets.size() > 1 && !aggr.groups.empty()) {
				idx_t clustered = 0;
				if (NeedsClusteredCompanion(aggr, clustered)) {
					const auto rewrite = GroupingSetsOptimizer::Classify(aggr);
					if (rewrite == GroupingSetsOptimizer::Rewrite::CASCADE) {
						// Exported states keep CASE inputs.
						cascade_updates = clustered;
						CheckFilteredUpdates(aggr);
					} else if (rewrite == GroupingSetsOptimizer::Rewrite::EXPAND) {
						defer_empty_count = HasEmptyGroupingSet(aggr);
					}
				}
			}
			return true;
		}
		// Record the input decision before key substitution or aggregate splitting changes the available evidence.
		const bool direct_empty =
		    aggr.grouping_sets.size() > 1 &&
		    (!before_grouping_sets || !GroupingSetsOptimizer::CanExpandGroupingSets(aggr.grouping_sets.size())) &&
		    HasEmptyGroupingSet(aggr);
		for (auto &expr : aggr.expressions) {
			ConditionalAggregate input;
			if (MatchConditionalAggregate(*expr, input)) {
				const auto kind = GetKind(aggr, input);
				expr->Cast<BoundAggregateExpression>().SetDeferredCaseNeedsRowCount(
				    kind == CaseToFilterKind::NULLABLE_SUM ||
				    (direct_empty && CaseToFilterRewrite::HasProjection(kind)));
			}
		}
		return false;
	}

	static bool AnalyzeUpdate(const Expression &original, const BoundAggregateExpression &prepared,
	                          optional_ptr<unique_ptr<Expression>> sharing_input) {
		auto &args = prepared.GetChildren();
		if (!args.empty() && (args.size() != 1 || args.front()->GetExpressionClass() != ExpressionClass::BOUND_CASE)) {
			return false;
		}
		// Match before statistics can specialize the function, but use the propagated predicate.
		ConditionalAggregate input;
		if (!MatchConditionalAggregate(original, input) ||
		    input.aggregate->DeferredCaseNeedsRowCount().value_or(true)) {
			return false;
		}
		// COUNT can lose its argument only after proving that the CASE with ELSE NULL always matches.
		if (args.empty()) {
			if (input.FunctionName() != "count" || prepared.Function().GetName() != CountStarFun::Name) {
				return false;
			}
		} else {
			auto &checks = args.front()->Cast<BoundCaseExpression>().CaseChecks();
			if (checks.size() != 1) {
				return false;
			}
			auto &condition = *checks.front().when_expr;
			if (!IsNonNullConstant(condition) ||
			    !BooleanValue::Get(condition.Cast<BoundConstantExpression>().GetValue())) {
				return true;
			}
		}
		if (sharing_input &&
		    (input.filter || input.condition->GetExpressionType() == ExpressionType::CONJUNCTION_AND)) {
			*sharing_input = original.Copy();
			auto &copy = (*sharing_input)->Cast<BoundAggregateExpression>();
			copy.GetFilterMutable() = GetFilter(input);
			copy.GetChildrenMutable()[0] = input.value->Copy();
		}
		return false;
	}

	bool changed = false;
	bool (*defer)(const LogicalAggregate &) = nullptr;
	bool before_grouping_sets = false;
	std::function<void()> checkpoint;

	unique_ptr<AnalyzedAggregateRewrite> Analyze(LogicalAggregate &aggr, idx_t aggr_idx) {
		auto &expr = *aggr.expressions[aggr_idx];
		ConditionalAggregate input;
		if (!MatchConditionalAggregate(expr, input) || (preserve_distinct && input.aggregate->IsDistinct())) {
			return nullptr;
		}
		const auto kind = GetKind(aggr, input);
		auto result = make_uniq<CaseToFilterRewrite>(kind, expr.GetReturnType());
		// A count needed only for the empty set must not enable clustered updates in other branches.
		if (defer_empty_count && result->HasProjection() && kind != CaseToFilterKind::NULLABLE_SUM) {
			expr.Cast<BoundAggregateExpression>().SetDeferredCaseNeedsRowCount(false);
			return nullptr;
		}
		if (result->HasProjection()) {
			const auto constant = kind == CaseToFilterKind::SCALED_COUNT
			                          ? input.value->Cast<BoundConstantExpression>().GetValue()
			                          : Value::INTEGER(0);
			auto typed_constant = constant.DefaultTryCastAs(result->result_type);
			if (!typed_constant) {
				return nullptr;
			}
			result->constant = std::move(*typed_constant);
		}
		result->aggregate = BindFiltered(input, kind);
		if (!result->aggregate) {
			return nullptr;
		}
		if (kind == CaseToFilterKind::NULLABLE_SUM) {
			// count(*) > count(*) FILTER (WHERE c): a row of the group took the ELSE 0
			result->matching_count = optional_idx(result->helpers.size());
			result->helpers.push_back(BindCountStar(input.condition->Copy()));
		}
		if (kind == CaseToFilterKind::NULLABLE_SUM || (result->HasProjection() && HasEmptyGroupingSet(aggr))) {
			// count(*) > 0: the aggregate has seen a row
			result->row_count = optional_idx(result->helpers.size());
			result->helpers.push_back(BindCountStar(nullptr));
		}
		if (BaseAggregateHashTable::CanCluster(cascade_updates) &&
		    (!input.filter || filtered_updates.count(aggr_idx)) &&
		    input.aggregate->Function().HasStateClusterUpdateCallback()) {
			if (result->row_count.IsValid()) {
				// The unfiltered helper remains available for all subsequent conversions.
				cascade_updates = 0;
			} else if (!BaseAggregateHashTable::CanCluster(cascade_updates - 1)) {
				return nullptr;
			} else {
				cascade_updates--;
			}
		}
		changed = true;
		return std::move(result);
	}

private:
	Optimizer &optimizer;
	NotNullExpressionAnalyzer nullability;
	//! Whether a column may be proven NOT NULL: the proof reads the statistics of the scanned tables, which the
	//! optimizer does not use for a plan with a data-modifying CTE (the rows change while the query runs)
	const bool use_statistics;
	const bool preserve_distinct;
};

//! Internal LogicalOperatorVisitor that does the actual rewriting
class AggregateFunctionRewriterInternal : public LogicalOperatorVisitor {
public:
	AggregateFunctionRewriterInternal(Optimizer &optimizer, AggregateRewriteRule &rule,
	                                  const std::function<void()> &checkpoint = {})
	    : optimizer(optimizer), rule(rule), checkpoint(checkpoint) {
	}
	AggregateFunctionRewriterInternal(Optimizer &optimizer, CaseToFilterRule &analyzer)
	    : optimizer(optimizer), analyzer(analyzer) {
	}

private:
	AggregateFunctionRewriterInternal(Optimizer &optimizer, optional_ptr<AggregateRewriteRule> rule,
	                                  optional_ptr<CaseToFilterRule> analyzer, const std::function<void()> &checkpoint)
	    : optimizer(optimizer), rule(rule), analyzer(analyzer), checkpoint(checkpoint) {
	}

	struct RewriteInfo {
		idx_t count_idx;
		vector<unique_ptr<Expression>> additional_expressions;
		//! The rewrite that an analyzer has planned, and the indexes of its helper aggregates
		unique_ptr<AnalyzedAggregateRewrite> analyzed;
		vector<idx_t> helper_indexes;
	};

public:
	struct RewriteProgress {
		idx_t count = 0;
		idx_t next = 0;
		AggregateComparison comparison;
		unordered_map<idx_t, RewriteInfo> rewrites;
		bool needs_projection = false;
		optional<TableIndex> projection;
		vector<unique_ptr<Expression>> outputs;
	};
	// The unary visitor creates a new binding scope at each projection, including projections it inserts.
	struct Frame {
		bool entered = false;
		bool rewritten = false;
		unique_ptr<RewriteProgress> rewrite;
		unique_ptr<Frame> child;
		column_binding_map_t<ColumnBinding> bindings;
	};

	void Optimize(unique_ptr<LogicalOperator> &op, optional_ptr<Frame> frame = nullptr) {
		if (!frame || !frame->entered) {
			Checkpoint();
			if (frame) {
				frame->entered = true;
			}
		}
		if (op->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY && (!frame || !frame->rewritten)) {
			if (frame && !frame->rewrite) {
				frame->rewrite = make_uniq<RewriteProgress>();
			}
			RewriteProgress local;
			RewriteAggregates(op, frame ? *frame->rewrite : local);
			if (frame) {
				frame->rewrite.reset();
				frame->rewritten = true;
			}
		}
		current = frame;
		VisitOperator(*op);
	}

	void VisitOperator(LogicalOperator &op) override {
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_UNION:
		case LogicalOperatorType::LOGICAL_EXCEPT:
		case LogicalOperatorType::LOGICAL_INTERSECT:
		case LogicalOperatorType::LOGICAL_MATERIALIZED_CTE:
		case LogicalOperatorType::LOGICAL_PROJECTION: {
			AggregateFunctionRewriterInternal rewriter(optimizer, rule, analyzer, checkpoint);
			rewriter.current = current;
			if (current) {
				rewriter.scope = &current->bindings;
			}
			rewriter.StandardVisitOperator(op);
			return;
		}
		default:
			break;
		}
		StandardVisitOperator(op);
	}

private:
	void Checkpoint() const {
		if (checkpoint) {
			checkpoint();
		}
	}

	void StandardVisitOperator(LogicalOperator &op) {
		auto frame = current;
		if (frame && op.children.size() > 1) {
			throw InternalException("Aggregate rewrite requires a unary fragment");
		}
		for (auto &child : op.children) {
			if (!frame || !frame->child) {
				Checkpoint();
				if (frame) {
					frame->child = make_uniq<Frame>();
				}
			}
			Optimize(child, frame ? frame->child.get() : nullptr);
			current = frame;
		}
		if (!Bindings().empty()) {
			VisitOperatorExpressions(op);
		}
	}

	unique_ptr<Expression> VisitReplace(BoundColumnRefExpression &expr, unique_ptr<Expression> *) override {
		const auto entry = Bindings().find(expr.Binding());
		if (entry != Bindings().end()) {
			return expr.WithBinding(entry->second);
		}
		return nullptr;
	}

	//! Replaces the aggregate by the rewrite that the analyzer returns for it (if any) and adds the helper aggregates
	bool RewriteAnalyzed(LogicalAggregate &aggr, idx_t aggr_idx, RewriteInfo &rewrite_info) {
		rewrite_info.analyzed = analyzer->Analyze(aggr, aggr_idx);
		if (!rewrite_info.analyzed) {
			return false;
		}
		auto &analyzed = *rewrite_info.analyzed;
		aggr.expressions[aggr_idx] = std::move(analyzed.aggregate);
		for (auto &helper : analyzed.helpers) {
			Checkpoint();
			idx_t helper_idx;
			for (helper_idx = 0; helper_idx < aggr.expressions.size(); helper_idx++) {
				Checkpoint();
				if (aggr.expressions[helper_idx]->Equals(*helper)) {
					break;
				}
			}
			if (helper_idx == aggr.expressions.size()) {
				aggr.expressions.push_back(std::move(helper));
			}
			rewrite_info.helper_indexes.push_back(helper_idx);
		}
		return true;
	}

	void RewriteAggregates(unique_ptr<LogicalOperator> &op, RewriteProgress &state) {
		auto &aggr = op->Cast<LogicalAggregate>();
		if ((rule && rule->ShouldSkip(aggr)) || (analyzer && !analyzer->BeginAggregate(aggr))) {
			return;
		}
		if (!state.next) {
			state.count = aggr.expressions.size();
		}
		const auto aggr_count = state.count;
		auto &rewrites = state.rewrites;
		auto &needs_projection = state.needs_projection;
		for (auto &i = state.next; i < aggr_count; ++i, state.comparison = AggregateComparison()) {
			if (!state.comparison.started) {
				Checkpoint();
				state.comparison.started = true;
			}
			RewriteInfo rewrite_info;
			if (analyzer) {
				if (RewriteAnalyzed(aggr, i, rewrite_info)) {
					needs_projection = needs_projection || rewrite_info.analyzed->HasProjection();
					rewrites.emplace(i, std::move(rewrite_info));
				}
				continue;
			}
			auto &expr = aggr.expressions[i];
			vector<reference<Expression>> bindings;
			if (!rule->matcher->Match(*expr, bindings)) {
				continue;
			}
			const auto rewrite = rule->ShouldRewrite(aggr, *expr, state.comparison);
			if (!rewrite) {
				continue;
			}

			auto count_arg = rule->Rewrite(expr, bindings, rewrite_info.additional_expressions);

			// Add COUNT([x]) to the aggregate list - the count set holds both the unary count and count_star
			FunctionBinder function_binder(optimizer.context);
			vector<unique_ptr<Expression>> count_args;
			vector<LogicalType> count_arg_types;
			if (count_arg) {
				count_arg_types.push_back(count_arg->GetReturnType());
				count_args.push_back(std::move(count_arg));
			}
			auto count_fun = GetBuiltinAggregateFunction(optimizer.context, CountFun::Name, count_arg_types);
			auto count_aggr = function_binder.BindAggregateFunction(count_fun, std::move(count_args), nullptr,
			                                                        AggregateType::NON_DISTINCT);

			rewrite_info.count_idx = aggr.expressions.size();
			rewrites.emplace(i, std::move(rewrite_info));
			aggr.expressions.push_back(std::move(count_aggr));
			needs_projection = true;
		}

		if (!needs_projection) {
			// nothing was rewritten, or every rewritten aggregate is the result as it is
			return;
		}

		// Push a projection that re-computes the original result expressions
		if (!state.projection) {
			state.projection = optimizer.binder.GenerateTableIndex();
		}
		auto proj_index = *state.projection;
		const auto group_count = aggr.groups.size();
		auto &projection_expressions = state.outputs;

		// Pass group bindings through and register them in the aggregate_map
		for (idx_t group_idx = projection_expressions.size(); group_idx < group_count; group_idx++) {
			Checkpoint();
			ColumnBinding aggregate_binding(aggr.group_index, ProjectionIndex(group_idx));
			Bindings()[aggregate_binding] = ColumnBinding(proj_index, ProjectionIndex(group_idx));
			auto group_ref =
			    make_uniq<BoundColumnRefExpression>(aggr.groups[group_idx]->GetReturnType(), aggregate_binding);
			projection_expressions.push_back(std::move(group_ref));
		}

		for (idx_t i = projection_expressions.size() - group_count; i < aggr_count; i++) {
			Checkpoint();
			ColumnBinding aggregate_binding(aggr.aggregate_index, ProjectionIndex(i));
			Bindings()[aggregate_binding] = ColumnBinding(proj_index, ProjectionIndex(group_count + i));
			auto &aggr_type = aggr.expressions[i]->GetReturnType();
			auto aggr_ref = make_uniq<BoundColumnRefExpression>(aggr_type, aggregate_binding);

			const auto rewrite_entry = rewrites.find(i);
			if (rewrite_entry == rewrites.end()) {
				// Not rewritten — pass through as-is
				projection_expressions.push_back(std::move(aggr_ref));
				continue;
			}

			auto &rewrite_info = rewrite_entry->second;
			if (rewrite_info.analyzed) {
				if (!rewrite_info.analyzed->HasProjection()) {
					// The rewritten aggregate is the result
					projection_expressions.push_back(std::move(aggr_ref));
					continue;
				}
				vector<unique_ptr<Expression>> helper_refs;
				for (auto &helper_idx : rewrite_info.helper_indexes) {
					Checkpoint();
					ColumnBinding helper_binding(aggr.aggregate_index, ProjectionIndex(helper_idx));
					helper_refs.push_back(make_uniq<BoundColumnRefExpression>(
					    aggr.expressions[helper_idx]->GetReturnType(), helper_binding));
				}
				projection_expressions.push_back(rewrite_info.analyzed->CreateProjectionExpression(
				    optimizer, std::move(aggr_ref), std::move(helper_refs)));
				continue;
			}
			ColumnBinding count_binding(aggr.aggregate_index, ProjectionIndex(rewrite_info.count_idx));
			auto count_ref = make_uniq<BoundColumnRefExpression>(
			    aggr.expressions[rewrite_info.count_idx]->GetReturnType(), count_binding);

			rewrite_info.additional_expressions.push_back(std::move(count_ref));
			auto final_result =
			    rule->CreateProjectionExpression(aggr.expressions[i]->Cast<BoundAggregateExpression>(),
			                                     std::move(aggr_ref), std::move(rewrite_info.additional_expressions));
			projection_expressions.push_back(std::move(final_result));
		}

		// Pass grouping-function bindings through after the original aggregates. Any helper aggregates added by the
		// rewrite remain private to this projection.
		for (idx_t grouping_idx = projection_expressions.size() - group_count - aggr_count;
		     grouping_idx < aggr.grouping_functions.size(); grouping_idx++) {
			Checkpoint();
			ColumnBinding grouping_binding(aggr.groupings_index, ProjectionIndex(grouping_idx));
			Bindings()[grouping_binding] =
			    ColumnBinding(proj_index, ProjectionIndex(group_count + aggr_count + grouping_idx));
			projection_expressions.push_back(
			    make_uniq<BoundColumnRefExpression>(LogicalType::BIGINT, grouping_binding));
		}

		auto proj = make_uniq<LogicalProjection>(proj_index, std::move(projection_expressions));
		if (op->has_estimated_cardinality) {
			proj->SetEstimatedCardinality(op->estimated_cardinality);
		}
		proj->children.push_back(std::move(op));
		op = std::move(proj);
	}

private:
	Optimizer &optimizer;
	//! The rewrites are either those of a rule or those that an analyzer plans
	optional_ptr<AggregateRewriteRule> rule;
	optional_ptr<CaseToFilterRule> analyzer;
	std::function<void()> checkpoint;
	column_binding_map_t<ColumnBinding> &Bindings() {
		return scope ? *scope : aggregate_map;
	}
	column_binding_map_t<ColumnBinding> aggregate_map;
	optional_ptr<Frame> current;
	optional_ptr<column_binding_map_t<ColumnBinding>> scope;
};

AggregateFunctionRewriter::AggregateFunctionRewriter(Optimizer &optimizer) : optimizer(optimizer) {
}

AggregateFunctionRewriter::~AggregateFunctionRewriter() {
}

struct AggregateFunctionRewriter::UnaryProgress::State {
	AggregateCallbackProgress callbacks;
	idx_t pass = 0;
	unique_ptr<AggregateFunctionRewriterInternal::Frame> root;
};

void AggregateFunctionRewriter::Optimize(unique_ptr<LogicalOperator> &op, const std::function<void()> &checkpoint,
                                         const std::function<bool(OptimizerType)> &disabled,
                                         NotNullExpressionAnalyzer::InputProof input_proof,
                                         optional_ptr<UnaryProgress> progress) {
	if (progress && !progress->state) {
		progress->state = make_shared_ptr<UnaryProgress::State>();
	}
	optional_ptr<UnaryProgress::State> state = progress ? progress->state.get() : nullptr;
	if (!state || (!state->pass && !state->root)) {
		RewriteAggregateCallbacks(optimizer, op, checkpoint, state ? &state->callbacks : nullptr);
	}
	vector<unique_ptr<AggregateRewriteRule>> rules;
	rules.push_back(make_uniq<AvgRewriteRule>(optimizer, *op, std::move(input_proof)));
	rules.push_back(make_uniq<SumRewriteRule>(optimizer));
	rules.push_back(make_uniq<ListRewriteRule>(optimizer));
	// Run each rule as an independent pass so that transformations by an earlier rule affect later rules
	for (idx_t i = state ? state->pass : 0; i < rules.size(); i++) {
		auto &rule = rules[i];
		rule->checkpoint = checkpoint;
		rule->disabled = disabled;
		AggregateFunctionRewriterInternal rewriter(optimizer, *rule, checkpoint);
		if (state && !state->root) {
			state->root = make_uniq<AggregateFunctionRewriterInternal::Frame>();
		}
		rewriter.Optimize(op, state ? state->root.get() : nullptr);
		if (state) {
			state->root.reset();
			state->pass++;
		}
	}
}

bool AggregateFunctionRewriter::AnalyzeCaseUpdate(const Expression &original, const BoundAggregateExpression &prepared,
                                                  optional_ptr<unique_ptr<Expression>> sharing_input) {
	return CaseToFilterRule::AnalyzeUpdate(original, prepared, sharing_input);
}

bool AggregateFunctionRewriter::RewriteCaseToFilter(unique_ptr<LogicalOperator> &op, bool use_statistics,
                                                    bool preserve_distinct, bool (*defer)(const LogicalAggregate &),
                                                    bool before_grouping_sets,
                                                    const std::function<void()> &checkpoint) {
	CaseToFilterRule rule(optimizer, *op, use_statistics, preserve_distinct);
	rule.defer = defer;
	rule.checkpoint = checkpoint ? checkpoint : [&]() {
		optimizer.context.InterruptCheck();
	};
	rule.before_grouping_sets = before_grouping_sets && !optimizer.OptimizerDisabled(OptimizerType::GROUPING_SETS);
	AggregateFunctionRewriterInternal rewriter(optimizer, rule);
	rewriter.Optimize(op);
	return rule.changed;
}

} // namespace duckdb
