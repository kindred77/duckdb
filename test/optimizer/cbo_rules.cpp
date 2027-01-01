#include "cbo_test_helpers.hpp"
#include "cbo_test_operator.hpp"
#include "catch.hpp"
#include "test_exception_matcher.hpp"
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cbo/search/memo_expression_handle.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/optimizer/common_aggregate_optimizer.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/optimizer/cbo/operators/physical_multi.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/operators/native_implementation.hpp"
#include "duckdb/optimizer/cbo/xforms/exploration_publication.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/optimizer/cbo/base/native_filter_properties.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_expression.hpp"
#include "duckdb/planner/expression/bound_parameter_data.hpp"
#include "duckdb/planner/expression/shared_expression_equality.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/remove_redundant_order.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/parsed_data/sample_options.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/optimizer/cbo/metadata/statistics_provider.hpp"
#include "duckdb/optimizer/partitioned_execution.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"

#include <type_traits>

using namespace duckdb;

static_assert(!std::is_copy_constructible<NativeRuleRegistry>::value &&
                  !std::is_copy_assignable<NativeRuleRegistry>::value,
              "A registry referenced by active search must not be replaced through copying");
static_assert(!std::is_move_constructible<NativeRuleRegistry>::value &&
                  !std::is_move_assignable<NativeRuleRegistry>::value,
              "Moving a frozen registry must not invalidate active rule references");

namespace {
unique_ptr<LogicalOperator> RuleConstant(idx_t table, int32_t value) {
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
	auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
	result->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	result->ResolveOperatorTypes();
	return std::move(result);
}

unique_ptr<NativeOperatorSnapshot> RuleConstantSnapshot(idx_t table, int32_t value) {
	return NativeOperatorSnapshot::CaptureOperator(RuleConstant(table, value)).snapshot;
}

struct RuleBindData : public TableFunctionData {
	explicit RuleBindData(shared_ptr<idx_t> copies_p) : copies(std::move(copies_p)) {
	}
	shared_ptr<idx_t> copies;
	unique_ptr<FunctionData> Copy() const override {
		(*copies)++;
		return make_uniq<RuleBindData>(copies);
	}
	bool Equals(const FunctionData &other) const override {
		return copies == other.Cast<RuleBindData>().copies;
	}
};

struct PartitionReadObservation {
	bool armed = false;
	vector<column_t> columns;
	idx_t partition_calls = 0;
};

struct PartitionReadBindData : public TableFunctionData {
	explicit PartitionReadBindData(shared_ptr<PartitionReadObservation> observation_p)
	    : observation(std::move(observation_p)) {
	}
	shared_ptr<PartitionReadObservation> observation;
	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<PartitionReadBindData>(observation);
	}
	bool Equals(const FunctionData &other) const override {
		return observation == other.Cast<PartitionReadBindData>().observation;
	}
};

struct HistoryCopyGuardData : public FunctionData {
	explicit HistoryCopyGuardData(shared_ptr<std::function<void()>> observe_p) : observe(std::move(observe_p)) {
	}
	shared_ptr<std::function<void()>> observe;
	unique_ptr<FunctionData> Copy() const override {
		if (*observe) {
			(*observe)();
		}
		return make_uniq<HistoryCopyGuardData>(observe);
	}
	bool Equals(const FunctionData &other) const override {
		return observe == other.Cast<HistoryCopyGuardData>().observe;
	}
};

unique_ptr<LogicalOperator> RuleScan(idx_t table, shared_ptr<idx_t> copies) {
	TableFunction function("rule_scan", vector<LogicalType> {}, nullptr);
	auto get = make_uniq<LogicalGet>(TableIndex(table), BoundTableFunction(function),
	                                 cow_ptr<FunctionData>(make_uniq<RuleBindData>(std::move(copies))),
	                                 vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"v"});
	get->AddColumnId(0);
	get->ResolveOperatorTypes();
	return std::move(get);
}

NativeRuleDefinition RegistryConstantRule(string name, idx_t table = 2) {
	NativeRuleDefinition rule;
	rule.name = std::move(name);
	rule.option = OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		auto &op = context.memo.GetOperatorSnapshot(binding.expression).GetOperator();
		return op.expressions.size() == 1 &&
		       op.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT &&
		       op.expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42);
	};
	rule.generate = [table](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		emit.EmitCandidate(RuleConstantSnapshot(table, 42), context.memo.GetChildGroups(binding.expression));
	};
	return rule;
}
} // namespace

TEST_CASE("CBO binding patterns distinguish original inputs from reusable boundaries", "[cbo][cbo_binding_origin]") {
	const bool layout = GENERATE(false, true);
	const bool opaque = !layout && GENERATE(false, true);
	CAPTURE(layout, opaque);
	DuckDB db(nullptr);
	Connection con(db);
	SearchBudget budget(*con.context, 100000);
	auto copies = make_shared_ptr<idx_t>(0);
	auto aggregate = [](idx_t table, unique_ptr<LogicalOperator> child) {
		auto op =
		    make_uniq<LogicalAggregate>(TableIndex(table), TableIndex(table + 1), vector<unique_ptr<Expression>> {});
		op->groups.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		op->children.push_back(std::move(child));
		op->ResolveOperatorTypes();
		return unique_ptr<LogicalOperator>(std::move(op));
	};
	auto boundary = [&](idx_t table) {
		return opaque ? aggregate(table, RuleScan(1, copies)) : RuleScan(table, copies);
	};
	auto project = [&](idx_t table) {
		auto op = RuleConstant(table, 42);
		op->children[0] = boundary(2);
		op->ResolveOperatorTypes();
		return op;
	};
	auto join = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	join->children.push_back(layout ? boundary(2) : project(4));
	join->children.push_back(RuleScan(5, copies));
	join->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(layout ? aggregate(6, std::move(join)) : std::move(join));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto child = [&](GroupExpressionId id) {
		return memo.GetRepresentativeExpressionId(memo.GetChildGroups(id).front());
	};
	auto left = child(head);
	auto input = child(left);
	auto add = [&](GroupExpressionId source, unique_ptr<LogicalOperator> op) {
		auto group = memo.GetExpressionGroup(source);
		ExpressionOrigin origin {RuleId(0), source};
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(op)).snapshot;
		if (snapshot->GetOperator().type == LogicalOperatorType::LOGICAL_GET) {
			NativeCandidatePlan candidate;
			candidate.AddScanExpression(std::move(snapshot), source);
			REQUIRE(memo.InsertEquivalentPlan(group, std::move(candidate), {}, {}, {}, origin));
		} else {
			memo.InsertEquivalentExpression(group, std::move(snapshot), memo.GetChildGroups(source), {}, origin);
		}
		REQUIRE(memo.GetLogicalGroupExpressions(group).size() == 2);
	};
	add(input, opaque ? boundary(8) : memo.GetOperatorSnapshot(input).CopyOperatorWithoutChildren());
	if (!layout) {
		add(left, project(10));
	}
	NativeRuleRegistry registry;
	RegisterNativeJoinRules(registry);
	RegisterNativeAggregateRules(registry);
	auto count = [&](const string &name, GroupExpressionId root_expression) {
		idx_t matches = 0;
		for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
			if (registry.GetRuleName(RuleId(i)) != name) {
				continue;
			}
			auto &pattern = registry.GetExplorationRule(RuleId(i)).pattern;
			auto result = NativeRuleAdapter::EnumerateBindings(
			    memo, root_expression, pattern, budget, [&](const MemoBinding &binding) {
				    if (root_expression == head) {
					    CHECK(binding.children.front().expression == left);
				    }
				    if (!layout) {
					    CHECK(binding.children.front().children.front().expression.IsValid() == !opaque);
				    }
				    matches++;
				    return true;
			    });
			REQUIRE(result == MemoMatchResult::COMPLETED);
		}
		return matches;
	};
	auto other = make_uniq<LogicalComparisonJoin>(JoinType::INNER);
	other->children.push_back(layout ? boundary(2) : project(4));
	other->children.push_back(RuleScan(5, copies));
	other->ResolveOperatorTypes();
	unique_ptr<LogicalOperator> derived = layout ? aggregate(12, std::move(other)) : std::move(other);
	if (!layout) {
		derived->Cast<LogicalComparisonJoin>().conditions.emplace_back(
		    make_uniq<BoundConstantExpression>(Value::INTEGER(1)),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(1)), ExpressionType::COMPARE_EQUAL);
	}
	add(head, std::move(derived));
	auto generated = memo.GetLogicalGroupExpressions(root).back();
	REQUIRE(memo.GetExpressionOrigin(generated));
	CHECK(count(layout ? "grouped_join_layout" : "lift_left_projection", generated) == 0);
	if (layout) {
		CHECK(count("native_join_graph_alternatives", left) == 2);
		CHECK(count("grouped_join_layout", head) == 1);
	} else {
		CHECK(count("lift_left_projection", head) == 2);
	}
}

TEST_CASE("CBO transform statistics follow promise and release private references on every exit",
          "[cbo][cbo_transform_statistics]") {
	enum class Exit : uint8_t { NORMAL, REJECT, NO_DEMAND, ERROR, LIMIT, PAUSE, CANCEL };
	const auto mode =
	    GENERATE(Exit::NORMAL, Exit::REJECT, Exit::NO_DEMAND, Exit::ERROR, Exit::LIMIT, Exit::PAUSE, Exit::CANCEL);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto shared = statistics.GetGroupStatisticsSnapshot(root);
	const auto references = shared.use_count();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("read_group");
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.prepare_group_statistics = mode != Exit::NO_DEMAND;
	if (mode == Exit::LIMIT) {
		rule.binding_limit = 1;
	}
	idx_t checks = 0;
	rule.promise = [&](GroupExpressionId, NativeRuleContext &context) {
		CHECK_FALSE(context.PreparedStatistics());
		CHECK(shared.use_count() == references);
		return mode != Exit::REJECT;
	};
	rule.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		++checks;
		if (mode == Exit::NO_DEMAND) {
			CHECK_FALSE(context.PreparedStatistics());
		} else {
			REQUIRE(context.PreparedStatistics());
			CHECK(context.PreparedStatistics().get() == shared.get());
			CHECK(shared.use_count() == references + 1);
		}
		if (mode == Exit::PAUSE && checks == 1) {
			while (context.budget.TryConsumeWork(SearchWork::MATCH)) {
			}
		}
		if (mode == Exit::CANCEL) {
			con.Interrupt();
			context.budget.CheckInterrupt();
		}
		if (mode == Exit::ERROR) {
			throw InvalidInputException("Test transform error");
		}
		return false;
	};
	auto id = registry.RegisterRule(std::move(rule));
	NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, statistics);
	if (mode == Exit::PAUSE) {
		SearchBudget::WorkScope scope(budget, 1000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::BUDGET_EXHAUSTED);
		CHECK(shared.use_count() == references);
	}
	if (mode == Exit::CANCEL) {
		REQUIRE_THROWS_WITH(search.ApplyRule(expression, id), Catch::Contains("Interrupted!"));
		con.context->ClearInterrupt();
	} else if (mode == Exit::ERROR) {
		REQUIRE_THROWS_WITH(search.ApplyRule(expression, id), Catch::Contains("Test transform error"));
	} else {
		auto result = search.ApplyRule(expression, id);
		CHECK(result == (mode == Exit::LIMIT ? NativeRuleResult::BINDING_LIMIT : NativeRuleResult::COMPLETED));
	}
	CHECK(checks == (mode == Exit::REJECT ? 0 : mode == Exit::PAUSE ? 2 : 1));
	CHECK(shared.use_count() == references);
	CHECK(statistics.GetGroupStatisticsSnapshot(root) == shared);
	con.Rollback();
}

TEST_CASE("CBO approves exploration separately and freezes its stage and generation",
          "[cbo][cbo_transform_publication]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection isolated(db);
	using Snapshot = cbo::PublicationSnapshot;
	using Approval = cbo::ExplorationPublication;
	auto calls = make_shared_ptr<idx_t>(0);
	auto rule = RegistryConstantRule("fold", 3);
	rule.stages = set<idx_t> {7};
	auto rejected = make_shared_ptr<idx_t>(0);
	rule.compatible = [rejected](optional<cbo::TransformId> source) {
		if (source) {
			++*rejected;
			return false;
		}
		return true;
	};
	rule.promise = [](GroupExpressionId expression, NativeRuleContext &context) {
		REQUIRE_FALSE(context.memo.GetExpressionOrigin(expression));
		return true;
	};
	auto generate = rule.generate;
	rule.generate = [calls, generate](const MemoBinding &binding, NativeRuleContext &context,
	                                  NativeCandidateEmitter &sink) {
		++*calls;
		generate(binding, context, sink);
	};
	Approval entry {"example", 1, 17, rule};
	auto approve = [](const Approval &candidate) {
		return candidate.provider == "example" && candidate.evidence == 17;
	};
	Approval::Replace(*con.context, {entry}, approve);
	auto first = Snapshot::Capture(*con.context);
	REQUIRE(first);
	REQUIRE_FALSE(Snapshot::Capture(*isolated.context));
	auto bad = entry;
	bad.evidence = 18;
	REQUIRE_THROWS(Approval::Replace(*con.context, {bad}, approve));
	REQUIRE_THROWS(Approval::Replace(*con.context, {entry, entry}, approve));
	bad = entry;
	bad.rule.id = cbo::TransformId::GET_TO_SCAN;
	REQUIRE_THROWS(Approval::Replace(*con.context, {bad}, approve));
	Snapshot::Replace(*con.context, {});
	auto current = Snapshot::Capture(*con.context);
	REQUIRE(current);
	Approval::Replace(*con.context, {}, approve);
	REQUIRE_FALSE(Snapshot::Capture(*con.context));

	NativeRuleRegistry registry;
	first->Register(registry);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(registry.GetRuleCount() == 1);
	auto &jobs = search.GetMemoSearch();
	for (idx_t stage : {idx_t(6), idx_t(7)}) {
		jobs.Prepare(stage);
		SearchScheduler scheduler(budget);
		jobs.ScheduleExploration(scheduler, root);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		REQUIRE((*calls > 0) == (stage == 7));
		REQUIRE((*rejected > 0) == (stage == 7));
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == (stage == 7 ? 2 : 1));
	}
}

TEST_CASE("Recursive projection patterns observe newly published terminals", "[cbo][cbo_rules][cbo_pattern_terminal]") {
	const auto type = GENERATE(LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY,
	                           LogicalOperatorType::LOGICAL_ORDER_BY, LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	const bool join = type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
	const bool aggregate = type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root_plan = RuleConstant(7, 42);
	root_plan->children[0] = RuleConstant(6, 42);
	root_plan->children[0]->children[0] = RuleConstant(5, 42);
	root_plan->ResolveOperatorTypes();
	auto root = memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(root_plan)));
	auto target = memo.GetChildGroups(root).front();
	auto input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(target)).front();
	auto right = join ? memo.InsertLogicalPlan(RuleConstant(11, 43)) : GroupId();
	auto candidate = [&]() {
		unique_ptr<LogicalOperator> terminal;
		if (join) {
			terminal = make_uniq<LogicalComparisonJoin>(JoinType::SEMI);
		} else if (aggregate) {
			auto op = make_uniq<LogicalAggregate>(TableIndex(8), TableIndex(9), vector<unique_ptr<Expression>> {});
			op->groups.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
			terminal = std::move(op);
		} else {
			vector<BoundOrderByNode> orders;
			orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
			                    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER,
			                                                        ColumnBinding(TableIndex(5), ProjectionIndex(0))));
			terminal = make_uniq<LogicalOrder>(std::move(orders));
		}
		terminal->children.push_back(RuleConstant(5, 42));
		vector<NativeCandidateInput> inputs {NativeCandidateInput::ExistingGroup(input)};
		if (join) {
			terminal->children.push_back(RuleConstant(11, 43));
			inputs.push_back(NativeCandidateInput::ExistingGroup(right));
		}
		terminal->ResolveOperatorTypes();
		auto parent = RuleConstant(10, 42);
		parent->children[0] = std::move(terminal);
		parent->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(parent));
		NativeCandidatePlan result;
		auto first = result.AddExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0])).snapshot, std::move(inputs));
		result.AddExpression(std::move(captured.snapshot), {NativeCandidateInput::NewExpression(first)});
		return result;
	};
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("observe_terminal");
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {join ? MemoPattern::CreateProjectedJoinPattern(
	                {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()})
	     : aggregate ? MemoPattern::CreateAggregateOutputPattern()
	                 : MemoPattern::CreateProjectionOrderPattern()});
	idx_t calls = 0;
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		calls++;
	};
	auto repeated = rule;
	repeated.name = "optional_terminal";
	repeated.pattern = MemoPattern::CreateVariadicPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateProjectionOrderPattern(), MemoPattern::CreateGroupPattern()}, 0, 1);
	auto optional_rule = registry.RegisterRule(std::move(repeated));
	auto id = registry.RegisterRule(std::move(rule));
	registry.Freeze();
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto check_empty = [&]() {
		auto before = budget.GetConsumedWork(SearchWork::MATCH);
		REQUIRE(search.ApplyRule(root, id) == NativeRuleResult::COMPLETED);
		CHECK(budget.GetConsumedWork(SearchWork::MATCH) == before);
		REQUIRE(calls == 0);
	};
	REQUIRE(search.ApplyRule(root, optional_rule) == NativeRuleResult::COMPLETED);
	REQUIRE(calls == 1);
	calls = 0;
	check_empty();
	idx_t permits = 0;
	REQUIRE_FALSE(memo.InsertEquivalentPlan(target, candidate(), {}, [&]() { return ++permits == 1; }));
	REQUIRE(permits == 2);
	check_empty();
	REQUIRE(memo.InsertEquivalentPlan(target, candidate()));
	REQUIRE(search.ApplyRule(root, id) == NativeRuleResult::COMPLETED);
	REQUIRE(calls == 1);
}

TEST_CASE("CBO rolls back an indirect cycle and publishes the next candidate", "[cbo][cbo_rules][cbo_optional_cycle]") {
	const bool whole_plan = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto parent = RuleConstant(2, 42);
	parent->children[0] = RuleConstant(1, 42);
	parent->ResolveOperatorTypes();
	auto ancestor = memo.InsertLogicalPlan(std::move(parent));
	auto target = memo.GetChildGroups(memo.GetRepresentativeExpressionId(ancestor))[0];
	auto source = memo.GetRepresentativeExpressionId(target);
	auto revision = memo.GetRevision();
	auto version = memo.GetVersion();
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("cycle_then_original");
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &emit) {
		auto cyclic = RuleConstant(3, 42);
		cyclic->children[0] = RuleConstant(2, 42);
		cyclic->ResolveOperatorTypes();
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(cyclic)).snapshot;
		if (whole_plan) {
			NativeCandidatePlan plan;
			plan.AddExpression(std::move(snapshot), {NativeCandidateInput::ExistingGroup(ancestor)});
			REQUIRE(emit.EmitPlanCandidate(std::move(plan)));
		} else {
			REQUIRE(emit.EmitCandidate(std::move(snapshot), {ancestor}));
		}
		REQUIRE(emit.EmitCandidate(RuleConstantSnapshot(1, 42), memo.GetChildGroups(source)));
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(source, id) == NativeRuleResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	CHECK(search.GetCandidateRecords()[0].insertion.expression == source);
	CHECK(memo.GetRevision() == revision);
	CHECK(memo.GetVersion() == version);
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	CHECK(memo.ResolveGroup(target) != memo.ResolveGroup(ancestor));
}

TEST_CASE("CBO filter conversion sharing preserves output aliases and evaluation domains",
          "[cbo][cbo_filter_reuse_boundary]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE words(g INTEGER, s VARCHAR);"
	                          "INSERT INTO words VALUES (1,'Ab'),(1,'Ab'),(2,'CD'),(3,NULL);"
	                          "CREATE TABLE copies(k INTEGER); INSERT INTO copies VALUES (1),(1),(4)"));
	con.BeginTransaction();
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	vector<RuleId> conversions;
	for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
		if (StringUtil::StartsWith(registry.GetRuleName(RuleId(i)), "filter_conversion_")) {
			conversions.emplace_back(i);
		}
	}
	REQUIRE(conversions.size() == 2);
	auto check = [&](const string &sql, LogicalOperatorType boundary, bool eligible, bool correlated = false) {
		CAPTURE(sql);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		planner.plan->ResolveOperatorTypes();
		Optimizer optimizer(*planner.binder, *con.context);
		SearchBudget budget(*con.context, 10000);
		planner.plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		NativeRuleSearch search(optimizer, memo, budget, registry);
		bool found = false;
		auto initial = memo.GetExpressionCount();
		for (idx_t i = 0; i < initial; i++) {
			GroupExpressionId id(i);
			const auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type == boundary) {
				found |= !correlated || (op.Cast<LogicalComparisonJoin>().join_type == JoinType::MARK &&
				                         !op.Cast<LogicalComparisonJoin>().mark_types.empty());
			}
			for (auto rule : conversions) {
				REQUIRE(search.ApplyRule(id, rule) == NativeRuleResult::COMPLETED);
			}
		}
		REQUIRE(found);
		auto &records = search.GetCandidateRecords();
		REQUIRE(records.size() == idx_t(eligible));
		if (records.empty()) {
			CHECK(memo.GetExpressionCount() == initial);
			return;
		}
		auto source = memo.GetRepresentativeExpressionId(root);
		auto &original = memo.GetOperatorSnapshot(source).GetOperator();
		REQUIRE(original.expressions.at(0)->GetAlias() == Identifier("folded"));
		auto plan = memo.ExtractLogicalPlan(records.front().insertion.expression, *planner.binder, budget);
		CHECK(plan->expressions.at(0)->GetAlias() == Identifier("folded"));
		REQUIRE(plan->children.at(0)->type == LogicalOperatorType::LOGICAL_FILTER);
		auto &shared = *plan->children[0]->children.at(0);
		REQUIRE(shared.type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(shared.expressions.size() == 1);
		CHECK(shared.expressions[0]->Cast<BoundFunctionExpression>().Function().GetName() == "lower");
		CHECK_FALSE(shared.expressions[0]->CanThrow());
		CHECK(plan->expressions[0]->CanThrow() == original.expressions[0]->CanThrow());
		CHECK(plan->expressions[0]->GetReturnType() == original.expressions[0]->GetReturnType());
		auto count = memo.GetExpressionCount();
		for (auto rule : conversions) {
			REQUIRE(search.ApplyRule(source, rule) == NativeRuleResult::COMPLETED);
		}
		CHECK(memo.GetExpressionCount() == count);
	};
	using Op = LogicalOperatorType;
	const string output = "SELECT lower(s) AS folded FROM ";
	const string predicate = " WHERE right(lower(s),1)='b'";
	check(output + "words" + predicate, Op::LOGICAL_GET, true);
	check(output + "words JOIN copies ON g=k" + predicate, Op::LOGICAL_COMPARISON_JOIN, false);
	check(output + "copies LEFT JOIN words ON k=g" + predicate, Op::LOGICAL_COMPARISON_JOIN, false);
	check(output + "(SELECT s FROM words LIMIT 1) t" + predicate, Op::LOGICAL_LIMIT, false);
	check(output + "words GROUP BY s HAVING right(lower(s),1)='b'", Op::LOGICAL_AGGREGATE_AND_GROUP_BY, false);
	check("SELECT count(DISTINCT lower(s)) FROM words" + predicate, Op::LOGICAL_AGGREGATE_AND_GROUP_BY, false);
	check("WITH t AS MATERIALIZED (SELECT s FROM words) " + output + "t" + predicate, Op::LOGICAL_CTE_REF, false);
	check(output + "words WHERE lower(s) IN (SELECT lower(s) FROM words w WHERE w.g=words.g)",
	      Op::LOGICAL_COMPARISON_JOIN, false, true);
	check("SELECT CAST(lower(s) AS INTEGER) AS folded FROM words" + predicate, Op::LOGICAL_FILTER, true);
	con.Rollback();
}

static vector<vector<idx_t>> OccurrencePaths(const CommonSubExpressionAnalysis &analysis,
                                             const CommonSubExpression &expr) {
	vector<vector<idx_t>> paths;
	for (auto node : expr.occurrences) {
		paths.push_back(analysis.paths.GetPath(node));
	}
	return paths;
}

TEST_CASE("CBO shares commuted integer inputs only with matching evaluation semantics",
          "[cbo][cbo_cse_commute][cbo_sharing_e5]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE SEQUENCE term_seq; CREATE TABLE "
	                          "terms(a INTEGER,b INTEGER,c SMALLINT,d DOUBLE,s VARCHAR); "
	                          "INSERT INTO terms VALUES (2,3,4,0.5,'A'),(NULL,5,6,1.0,'B')"));
	con.BeginTransaction();
	auto bind = [&](const string &columns, Planner &planner) {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT " + columns + " FROM terms");
		planner.CreatePlan(std::move(parser.statements[0]));
	};
	auto analyze = [](LogicalOperator &op) {
		return CommonSubExpressionOptimizer::Analyze(op, op.children.at(0)->GetColumnBindings(), 64, [] {});
	};
	for (const auto &columns :
	     {"a-b,b-a", "a+c,c+a", "a+d,d+a", "(d+1)+2,d+(1+2)", "a+b,b-a", "nextval('term_seq'),a+b,b+a",
	      "try(a+b),try(b+a)", "s::INTEGER,a+b,b+a", "__internal_barrier(a),a+b,b+a"}) {
		CAPTURE(columns);
		Planner planner(*con.context);
		bind(columns, planner);
		auto result = analyze(*planner.plan);
		REQUIRE(result);
		for (const auto &entry : result->expressions) {
			// An identical implicit cast inside two different calls may still be shared.
			for (const auto &path : OccurrencePaths(*result, entry)) {
				CHECK(path.size() > 1);
			}
		}
	}
	Planner mixed(*con.context);
	bind("lower(s),length(lower(s)),a+b,b+a,a+0", mixed);
	auto combined = analyze(*mixed.plan);
	REQUIRE(combined);
	REQUIRE(combined->expressions.size() == 2);
	CHECK(OccurrencePaths(*combined, combined->expressions[1]) == vector<vector<idx_t>> {{2}, {3}});
	Planner overload(*con.context);
	bind("a+b,b+a", overload);
	for (auto &expr : overload.plan->expressions) {
		expr->Cast<BoundFunctionExpression>().FunctionMutable().SetFunctionCallback(
		    [](DataChunk &input, ExpressionState &, Vector &output) { output.Reference(input.data[0]); });
	}
	auto rejected = analyze(*overload.plan);
	REQUIRE(rejected);
	CHECK(rejected->expressions.empty());
	Planner planner(*con.context);
	bind("b+a,a+b", planner);
	auto &op = *planner.plan;
	REQUIRE_FALSE(op.expressions[0]->Equals(*op.expressions[1]));
	auto before = op.ToString();
	for (idx_t i = 0; i < 2; i++) {
		auto result = analyze(op);
		REQUIRE(result);
		REQUIRE(result->expressions.size() == 1);
		CHECK(OccurrencePaths(*result, result->expressions[0]) == vector<vector<idx_t>> {{0}, {1}});
		CHECK(op.ToString() == before);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	REQUIRE(rules.GetCandidateRecords().size() == 1);
	auto selected =
	    memo.ExtractLogicalPlan(rules.GetCandidateRecords()[0].insertion.expression, *planner.binder, budget);
	REQUIRE(selected->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(selected->children[0]->expressions.size() == 1);
	CHECK(selected->expressions.at(0)->Cast<BoundColumnRefExpression>().Binding() ==
	      selected->expressions.at(1)->Cast<BoundColumnRefExpression>().Binding());
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto overflow = selected->Copy(*con.context);
	auto execution = con.Query(make_uniq<LogicalPlanStatement>(std::move(selected)));
	REQUIRE_NO_FAIL(*execution);
	REQUIRE(execution->Collection().Count() == 2);
	for (idx_t i = 0; i < 2; i++) {
		CHECK(execution->Collection().GetValue(i, 0) == Value::INTEGER(5));
		CHECK(execution->Collection().GetValue(i, 1).IsNull());
	}
	REQUIRE_NO_FAIL(con.Query("INSERT INTO terms VALUES (2147483647,1,0,0,'C')"));
	auto failed = con.Query(make_uniq<LogicalPlanStatement>(std::move(overflow)));
	REQUIRE(failed->HasError());
	CHECK(failed->GetError().find("1 + 2147483647") != string::npos);
	con.Rollback();
}

TEST_CASE("Shared evaluation distinguishes parameter bindings inside an expression", "[cbo][cbo_sharing_e1]") {
	auto make_test = [](shared_ptr<BoundParameterData> binding) {
		auto parameter = make_uniq<BoundParameterExpression>(Identifier("p"));
		parameter->SetReturnType(LogicalType::INTEGER);
		parameter->ParameterDataMutable() = std::move(binding);
		return make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN,
		                                          std::move(parameter));
	};
	auto binding = make_shared_ptr<BoundParameterData>(Value::INTEGER(1));
	auto original = make_test(binding);
	auto copy = original->Copy();
	auto other = make_test(make_shared_ptr<BoundParameterData>(Value::INTEGER(1)));
	SharedExpressionEquality equal {nullptr};
	CHECK(equal(*original, *copy));
	REQUIRE(original->Equals(*other));
	REQUIRE(original->Hash() == other->Hash());
	CHECK_FALSE(equal(*original, *other));
	binding->SetValue(Value(LogicalType::INTEGER));
	CHECK(equal(*original, *copy));
	CHECK_FALSE(equal(*original, *other));
	Memo memo;
	auto insert = [&](unique_ptr<Expression> expr) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(std::move(expr));
		auto projection = make_uniq<LogicalProjection>(TableIndex(1), std::move(expressions));
		projection->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return memo.InsertLogicalPlan(std::move(projection));
	};
	auto group = insert(std::move(original));
	CHECK(group == insert(std::move(copy)));
	CHECK(group != insert(std::move(other)));
	auto unbound = make_test(nullptr);
	CHECK_FALSE(equal(*unbound, *unbound->Copy()));
}

TEST_CASE("Common expression extraction preserves collation identity", "[cbo][cbo_cse_collation]") {
	const bool same_collation = GENERATE(false, true);
	const bool nested = GENERATE(false, true);
	CAPTURE(same_collation, nested);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cse_text(s VARCHAR)"));
	con.BeginTransaction();
	string lhs = "upper(s) COLLATE NOCASE";
	string rhs = same_collation ? lhs : "upper(s) COLLATE NFC";
	if (nested) {
		lhs = "length(" + lhs + ")";
		rhs = "length(" + rhs + ")";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + lhs + " AS a, " + rhs + " AS b FROM cse_text");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(planner.plan->children[0]->type == LogicalOperatorType::LOGICAL_GET);
	REQUIRE(planner.plan->expressions[0]->Equals(*planner.plan->expressions[1]));
	CommonSubExpressionOptimizer optimizer(*planner.binder);
	optimizer.VisitOperator(*planner.plan);
	if (same_collation) {
		REQUIRE(planner.plan->children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION);
		CHECK(planner.plan->children[0]->expressions.size() == 1);
		const auto &left = planner.plan->expressions[0]->Cast<BoundColumnRefExpression>();
		const auto &right = planner.plan->expressions[1]->Cast<BoundColumnRefExpression>();
		CHECK(left.Binding() == right.Binding());
	} else {
		CHECK(planner.plan->children[0]->type == LogicalOperatorType::LOGICAL_GET);
	}
	con.Rollback();
}

TEST_CASE("CSE shares a checked first group comparison only when evaluated first",
          "[cbo][cbo_cse_analysis][cbo_group_first]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto check = [&](string groups, bool share) {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT count(*) FROM range(10) t(i) GROUP BY " + groups);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &aggregate = planner.plan->children[0]->Cast<LogicalAggregate>();
		auto analysis =
		    CommonSubExpressionOptimizer::Analyze(aggregate, aggregate.children[0]->GetColumnBindings(), 64, [] {});
		REQUIRE(analysis);
		CHECK(analysis->expressions.size() == idx_t(share));
	};
	const string key = "CASE WHEN abs(i)=1 THEN 1 WHEN abs(i)=2 THEN 2 ELSE 3 END";
	check(key, true);
	check("i, " + key, false);
	check("CASE WHEN i<0 THEN 0 WHEN abs(i)=1 THEN 1 WHEN abs(i)=2 THEN 2 ELSE 3 END", false);
	check("TRY(" + key + ")", false);
	con.Rollback();
}

TEST_CASE("CSE keeps guarded scalar evaluation inside its expression barrier",
          "[cbo][cbo_cse_identity][cbo_cse_analysis][cbo_cse_barrier]") {
	const bool shared_outside = GENERATE(false, true);
	const bool nested = GENERATE(false, true);
	CAPTURE(shared_outside, nested);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	const string guarded = nested ? "abs(__internal_barrier(sign(i)))" : "__internal_barrier(sign(i))";
	string sql = "SELECT sign(i), " + guarded + ", " + guarded;
	if (shared_outside) {
		sql += ", sign(i)";
	}
	parser.ParseQuery(sql + " FROM range(-1, 2) t(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &op = *planner.plan;
	REQUIRE(op.type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto bindings = op.children[0]->GetColumnBindings();
	auto analysis = CommonSubExpressionOptimizer::Analyze(op, bindings, 64, [] {});
	REQUIRE(analysis);
	if (shared_outside) {
		REQUIRE(analysis->expressions.size() == 1);
		const vector<vector<idx_t>> expected {{0}, {3}};
		CHECK(OccurrencePaths(*analysis, analysis->expressions[0]) == expected);
	} else {
		CHECK(analysis->expressions.empty());
	}
	auto verify = [&](LogicalOperator &plan) {
		REQUIRE(plan.expressions.size() == (shared_outside ? 4 : 3));
		for (idx_t i : {1, 2}) {
			REQUIRE(plan.expressions[i]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
			auto &outer = plan.expressions[i]->Cast<BoundFunctionExpression>();
			auto &barrier = nested ? outer.GetChildren().at(0)->Cast<BoundFunctionExpression>() : outer;
			REQUIRE(barrier.Function().GetName() == "__internal_barrier");
			auto &inner = *barrier.GetChildren().at(0);
			REQUIRE(inner.GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
			auto &sign = inner.Cast<BoundFunctionExpression>();
			CHECK(sign.Function().GetName() == "sign");
			auto input = sign.GetChildren().at(0)->Cast<BoundColumnRefExpression>().Binding();
			auto &child = *plan.children[0];
			if (shared_outside) {
				REQUIRE(input.table_index == child.Cast<LogicalProjection>().table_index);
				auto &slot = *child.expressions.at(input.column_index.GetIndex());
				CHECK(slot.Cast<BoundColumnRefExpression>().Binding() == child.children[0]->GetColumnBindings().at(0));
			} else {
				CHECK(input == child.GetColumnBindings().at(0));
			}
		}
		if (shared_outside) {
			auto &first = plan.expressions.front()->Cast<BoundColumnRefExpression>();
			auto &last = plan.expressions.back()->Cast<BoundColumnRefExpression>();
			CHECK(first.Binding() == last.Binding());
		} else {
			CHECK(plan.children[0]->type == LogicalOperatorType::LOGICAL_GET);
		}
	};
	Memo memo;
	auto root = memo.InsertLogicalPlan(op.Copy(*con.context));
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	auto &records = rules.GetCandidateRecords();
	CHECK(records.size() == (shared_outside ? 1 : 0));
	if (shared_outside) {
		REQUIRE_FALSE(records.empty());
		auto selected = memo.ExtractLogicalPlan(records[0].insertion.expression, *planner.binder, budget);
		verify(*selected);
	}
	CommonSubExpressionOptimizer native(*planner.binder);
	native.VisitOperator(op);
	verify(op);
	con.Rollback();
}

TEST_CASE("Common expression extraction matches typed conjunction children in order",
          "[cbo][cbo_cse_identity][cbo_sharing_e1]") {
	struct PredicateBindData : FunctionData {
		explicit PredicateBindData(bool nocase_p) : nocase(nocase_p) {
		}
		bool nocase;
		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<PredicateBindData>(nocase);
		}
		bool Equals(const FunctionData &other) const override {
			return nocase == other.Cast<PredicateBindData>().nocase;
		}
	};
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cse_identity(s VARCHAR); INSERT INTO cse_identity VALUES ('v')"));
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT s FROM cse_identity");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &projection = planner.plan->Cast<LogicalProjection>();
	const auto input = projection.expressions[0]->Cast<BoundColumnRefExpression>().Binding();
	ScalarFunction predicate("cse_typed_predicate", {LogicalType::VARCHAR}, LogicalType::BOOLEAN,
	                         [](DataChunk &args, ExpressionState &state, Vector &result) {
		                         const auto &expr = state.expr.Cast<BoundFunctionExpression>();
		                         const auto &type = expr.GetChildren()[0]->GetReturnType();
		                         const bool nocase = StringType::GetCollation(type) == "nocase";
		                         const bool expected = expr.BindInfo()->Cast<PredicateBindData>().nocase;
		                         result.Reference(Value::BOOLEAN(nocase == expected), count_t(args.size()));
	                         });
	auto call = [&](const char *collation, bool nocase) {
		vector<unique_ptr<Expression>> children;
		children.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR_COLLATION(collation), input));
		return make_uniq<BoundFunctionExpression>(BoundScalarFunction(predicate), std::move(children),
		                                          make_uniq<PredicateBindData>(nocase));
	};
	auto ordered = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND, call("nocase", true),
	                                                     call("nfc", false));
	auto swapped = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND, call("nocase", false),
	                                                     call("nfc", true));
	REQUIRE(ordered->Hash() == swapped->Hash());
	REQUIRE(ordered->Equals(*swapped));
	SECTION("Aggregate filters keep distinct evaluation slots") {
		Parser aggregate_parser(*con.context);
		aggregate_parser.ParseQuery(
		    "SELECT count(*) FILTER (s IS NOT NULL), sum(1) FILTER (s IS NOT NULL) FROM cse_identity");
		Planner aggregate_planner(*con.context);
		aggregate_planner.CreatePlan(std::move(aggregate_parser.statements[0]));
		auto &aggregate = aggregate_planner.plan->children[0]->Cast<LogicalAggregate>();
		REQUIRE(aggregate.children[0]->GetColumnBindings()[0] == input);
		REQUIRE(aggregate.expressions.size() == 2);
		aggregate.expressions[0]->Cast<BoundAggregateExpression>().GetFilterMutable() = std::move(ordered);
		aggregate.expressions[1]->Cast<BoundAggregateExpression>().GetFilterMutable() = std::move(swapped);
		auto analysis =
		    CommonSubExpressionOptimizer::Analyze(aggregate, aggregate.children[0]->GetColumnBindings(), 32, [] {});
		aggregate_planner.plan->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(aggregate_planner.plan)));
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(1));
		CHECK(result->Collection().GetValue(1, 0).IsNull());
		REQUIRE(analysis);
		CHECK(analysis->aggregate_slot_sources.empty());
		con.Rollback();
		return;
	}
	SECTION("Projection shares only matching calls") {
		projection.expressions.clear();
		projection.expressions.push_back(ordered->Copy());
		projection.expressions.push_back(std::move(swapped));
		projection.expressions.push_back(std::move(ordered));
		const auto output = projection.children[0]->GetColumnBindings();
		auto analysis = CommonSubExpressionOptimizer::Analyze(projection, output, 32, [] {});
		REQUIRE(analysis);
		REQUIRE(analysis->expressions.size() == 2);
		CHECK(OccurrencePaths(*analysis, analysis->expressions[0]) == vector<vector<idx_t>> {{0}, {2}});
		CHECK(OccurrencePaths(*analysis, analysis->expressions[1]) == vector<vector<idx_t>> {{0, 0}, {2, 0}});
		CommonSubExpressionOptimizer optimizer(*planner.binder);
		optimizer.VisitOperator(projection);
		CHECK(projection.expressions[1]->GetExpressionClass() == ExpressionClass::BOUND_CONJUNCTION);
		REQUIRE(projection.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
		REQUIRE(projection.expressions[2]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
		CHECK(projection.expressions[0]->Cast<BoundColumnRefExpression>().Binding() ==
		      projection.expressions[2]->Cast<BoundColumnRefExpression>().Binding());
		planner.plan->ResolveOperatorTypes();
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(planner.plan)));
		REQUIRE_NO_FAIL(*result);
		CHECK(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BOOLEAN(true));
		CHECK(result->Collection().GetValue(1, 0) == Value::BOOLEAN(false));
		CHECK(result->Collection().GetValue(2, 0) == Value::BOOLEAN(true));
		con.Rollback();
	}
}

static void RegisterCollationProbe(Connection &con) {
	ScalarFunction predicate("cse_nocase", {LogicalType::VARCHAR}, LogicalType::BOOLEAN,
	                         [](DataChunk &args, ExpressionState &state, Vector &result) {
		                         auto &expr = state.expr.Cast<BoundFunctionExpression>();
		                         auto &type = expr.GetChildren()[0]->GetReturnType();
		                         result.Reference(Value::BOOLEAN(StringType::GetCollation(type) == "nocase"),
		                                          count_t(args.size()));
	                         });
	predicate.SetCollationHandling(FunctionCollationHandling::IGNORE_COLLATIONS);
	CreateScalarFunctionInfo info(std::move(predicate));
	con.context->RegisterFunction(info);
}

TEST_CASE("Aggregate identity includes nested collations in arguments filters and order keys",
          "[cbo][cbo_sharing_e1]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterCollationProbe(con);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cse_args(i INTEGER, s VARCHAR); INSERT INTO cse_args VALUES (1,'a'),(2,'b')"));
	const string sql = R"SQL(
		SELECT bool_or(cse_nocase(s COLLATE nocase)), bool_or(cse_nocase(s COLLATE nfc)),
		       count(*) FILTER (cse_nocase(s COLLATE nocase)), count(*) FILTER (cse_nocase(s COLLATE nfc)),
		       first(i ORDER BY CASE WHEN cse_nocase(s COLLATE nocase) THEN i ELSE -i END),
		       first(i ORDER BY CASE WHEN cse_nocase(s COLLATE nfc) THEN i ELSE -i END),
		       bool_or(cse_nocase(s COLLATE nocase))
		FROM cse_args
	)SQL";
	SECTION("Binder and common aggregate elimination agree on duplicates") {
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &aggregate = planner.plan->children[0]->Cast<LogicalAggregate>();
		REQUIRE(aggregate.expressions.size() == 6);
		aggregate.expressions.push_back(aggregate.expressions[0]->Copy());
		CommonAggregateOptimizer common;
		common.VisitOperator(*planner.plan);
		CHECK(common.WasChanged());
		CHECK(aggregate.expressions.size() == 6);
		con.Rollback();
	}
	SECTION("Execution preserves each result") {
		const auto mode =
		    GENERATE("SET enable_optimizer=false", "SET debug_enable_cbo=false", "SET debug_enable_cbo=true");
		CAPTURE(mode);
		REQUIRE_NO_FAIL(con.Query(mode));
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		auto &row = result->Collection();
		CHECK(row.GetValue(0, 0) == Value::BOOLEAN(true));
		CHECK(row.GetValue(1, 0) == Value::BOOLEAN(false));
		CHECK(row.GetValue(2, 0) == Value::BIGINT(2));
		CHECK(row.GetValue(3, 0) == Value::BIGINT(0));
		CHECK(row.GetValue(4, 0) == Value::INTEGER(1));
		CHECK(row.GetValue(5, 0) == Value::INTEGER(2));
		CHECK(row.GetValue(6, 0) == Value::BOOLEAN(true));
	}
}

TEST_CASE("Window keys and evaluation slots preserve nested collations", "[cbo][cbo_sharing_e1]") {
	DuckDB db(nullptr);
	Connection con(db);
	RegisterCollationProbe(con);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE win_args(i INTEGER, s VARCHAR); INSERT INTO win_args VALUES (1,'a'),(2,'b')"));
	const auto mode = GENERATE("SET enable_optimizer=false", "SET debug_enable_cbo=false", "SET debug_enable_cbo=true");
	CAPTURE(mode);
	REQUIRE_NO_FAIL(con.Query(mode));
	auto result = con.Query(R"SQL(
		SELECT i,
		       count(*) OVER (PARTITION BY CASE WHEN cse_nocase(s COLLATE nocase) THEN 1 ELSE i END),
		       count(*) OVER (PARTITION BY CASE WHEN cse_nocase(s COLLATE nfc) THEN 1 ELSE i END),
		       row_number() OVER (ORDER BY CASE WHEN cse_nocase(s COLLATE nocase) THEN i ELSE -i END),
		       row_number() OVER (ORDER BY CASE WHEN cse_nocase(s COLLATE nfc) THEN i ELSE -i END),
		       first_value(cse_nocase(s COLLATE nocase)) OVER (ORDER BY i),
		       first_value(cse_nocase(s COLLATE nfc)) OVER (ORDER BY i),
		       last_value(cse_nocase(s COLLATE nfc)) OVER (ORDER BY i),
		       count(*) FILTER (cse_nocase(s COLLATE nocase)) OVER (ORDER BY i),
		       sum(i) FILTER (cse_nocase(s COLLATE nfc)) OVER (ORDER BY i),
		       first_value(cse_nocase(s COLLATE nocase)) OVER (ORDER BY i)
		FROM win_args ORDER BY i
	)SQL");
	REQUIRE_NO_FAIL(*result);
	auto &rows = result->Collection();
	REQUIRE(rows.Count() == 2);
	for (idx_t row = 0; row < rows.Count(); row++) {
		CAPTURE(row);
		CHECK(rows.GetValue(0, row) == Value::INTEGER(row + 1));
		CHECK(rows.GetValue(1, row) == Value::BIGINT(2));
		CHECK(rows.GetValue(2, row) == Value::BIGINT(1));
		CHECK(rows.GetValue(3, row) == Value::BIGINT(row + 1));
		CHECK(rows.GetValue(4, row) == Value::BIGINT(2 - row));
		CHECK(rows.GetValue(5, row) == Value::BOOLEAN(true));
		CHECK(rows.GetValue(6, row) == Value::BOOLEAN(false));
		CHECK(rows.GetValue(7, row) == Value::BOOLEAN(false));
		CHECK(rows.GetValue(8, row) == Value::BIGINT(row + 1));
		CHECK(rows.GetValue(9, row).IsNull());
		CHECK(rows.GetValue(10, row) == Value::BOOLEAN(true));
	}

	auto frames = con.Query(R"SQL(
		SELECT sum(i) OVER (ORDER BY i ROWS BETWEEN
		           CASE WHEN cse_nocase(s COLLATE nocase) THEN 1 ELSE 0 END PRECEDING AND CURRENT ROW),
		       sum(i) OVER (ORDER BY i ROWS BETWEEN
		           CASE WHEN cse_nocase(s COLLATE nfc) THEN 1 ELSE 0 END PRECEDING AND CURRENT ROW),
		       count(*) OVER (ORDER BY i ROWS BETWEEN
		           CASE WHEN cse_nocase(s COLLATE nfc) THEN 1 ELSE 0 END PRECEDING AND CURRENT ROW)
		FROM win_args ORDER BY i
	)SQL");
	REQUIRE_NO_FAIL(*frames);
	auto &sums = frames->Collection();
	REQUIRE(sums.Count() == 2);
	CHECK(sums.GetValue(0, 1) == Value::HUGEINT(3));
	CHECK(sums.GetValue(1, 1) == Value::HUGEINT(2));
	CHECK(sums.GetValue(2, 1) == Value::BIGINT(1));

	auto ordered = con.Query(R"SQL(
		SELECT first_value(i ORDER BY CASE WHEN cse_nocase(s COLLATE nocase) THEN i ELSE -i END) OVER w,
		       first_value(i ORDER BY CASE WHEN cse_nocase(s COLLATE nfc) THEN i ELSE -i END) OVER w
		FROM win_args
		WINDOW w AS (ORDER BY CASE WHEN cse_nocase(s COLLATE nocase) THEN i ELSE -i END
		             ROWS BETWEEN UNBOUNDED PRECEDING AND UNBOUNDED FOLLOWING)
		ORDER BY i
	)SQL");
	REQUIRE_NO_FAIL(*ordered);
	auto &first = ordered->Collection();
	REQUIRE(first.Count() == 2);
	for (idx_t row = 0; row < first.Count(); row++) {
		CHECK(first.GetValue(0, row) == Value::INTEGER(1));
		CHECK(first.GetValue(1, row) == Value::INTEGER(2));
	}
}

TEST_CASE("Memo sharing preserves distinct constant representations", "[cbo][cbo_sharing_e1][cbo_cse_identity]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto check = [&](Value left, Value right) {
		CAPTURE(left.type().ToString());
		REQUIRE(Value::NotDistinctFrom(left, right));
		BoundConstantExpression lhs(left);
		BoundConstantExpression rhs(right);
		CHECK(lhs.Equals(*lhs.Copy()));
		CHECK_FALSE(lhs.Equals(rhs));
		CHECK_FALSE(rhs.Equals(lhs));
		ColumnBinding input(TableIndex(1), ProjectionIndex(0));
		auto scalar = [&](const Value &value) {
			return make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE, value.type(),
			                                          make_uniq<BoundColumnRefExpression>(value.type(), input),
			                                          make_uniq<BoundConstantExpression>(value));
		};
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(scalar(left));
		expressions.push_back(scalar(right));
		expressions.push_back(scalar(left));
		auto plan = make_uniq<LogicalProjection>(TableIndex(2), std::move(expressions));
		plan->children.push_back(
		    make_uniq<LogicalEmptyResult>(vector<LogicalType> {left.type()}, vector<ColumnBinding> {input}));
		Memo memo;
		auto group = memo.InsertLogicalPlan(std::move(plan));
		SearchBudget budget(*con.context, 10000);
		auto handle = MemoExpressionHandle::Attach(memo, group, memo.GetRepresentativeExpressionId(group), budget);
		REQUIRE(handle);
		auto analysis = handle->AnalyzeCommonSubExpressions();
		REQUIRE(analysis);
		REQUIRE(analysis->expressions.size() == 1);
		CHECK(OccurrencePaths(*analysis, analysis->expressions.front()) == vector<vector<idx_t>> {{0}, {2}});
	};
	check(Value::DOUBLE(0.0), Value::DOUBLE(-0.0));
	check(Value::FLOAT(0.0f), Value::FLOAT(-0.0f));
	check(Value::ARRAY(LogicalType::DOUBLE, {Value::DOUBLE(0.0)}),
	      Value::ARRAY(LogicalType::DOUBLE, {Value::DOUBLE(-0.0)}));
	auto nested = [](const Value &value) {
		return Value::STRUCT({{"items", Value::LIST(value.type(), {Value(value.type()), value})}});
	};
	check(nested(Value::INTERVAL(1, 0, 0)), nested(Value::INTERVAL(0, 30, 0)));
	check(nested(Value::FLOAT(0.0f)), nested(Value::FLOAT(-0.0f)));
	auto map = [](int32_t days, int64_t micros) {
		return Value::MAP(LogicalType::INTEGER, LogicalType::INTERVAL, {Value::INTEGER(1)},
		                  {Value::INTERVAL(0, days, micros)});
	};
	check(map(1, 0), map(0, 86400000000));
	auto tagged = [](double value) {
		return Value::UNION({{"n", LogicalType::DOUBLE}, {"s", LogicalType::VARCHAR}}, 0, Value::DOUBLE(value));
	};
	check(tagged(0.0), tagged(-0.0));
	con.Rollback();
}

TEST_CASE("Memo handles borrow wide outputs in matching coordinates and restore reordered bindings",
          "[cbo][cbo_output_layout][cbo_handle_outputs]") {
	const auto mode = GENERATE(0, 1, 2, 3, 4);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	constexpr idx_t width = 129;
	auto insert = [&](idx_t table, idx_t shift) {
		vector<unique_ptr<Expression>> values;
		for (idx_t i = 0; i < width; i++) {
			values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t((i + shift) % width))));
		}
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return memo.InsertLogicalPlan(std::move(plan));
	};
	idx_t shift = mode >= 2 ? 1 : 0;
	auto source = insert(1, shift);
	auto expression = memo.GetRepresentativeExpressionId(source);
	auto group = source;
	if (mode != 0) {
		group = insert(2, 0);
		vector<idx_t> mapping;
		for (idx_t i = 0; i < width; i++) {
			mapping.push_back((i + shift) % width);
		}
		memo.MergeGroups(group, source, mapping);
		if (mode == 3) {
			expression = memo.GetRepresentativeExpressionId(group);
			group = source;
			shift = width - 1;
		}
	}
	SearchBudget budget(*con.context, 10000);
	MemoExpressionHandle::InputProgress progress;
	for (idx_t attempt = 0; attempt < 128; attempt++) {
		if (mode == 4 && attempt == 8) {
			auto next = insert(3, 1);
			vector<idx_t> undo;
			for (idx_t i = 0; i < width; i++) {
				undo.push_back((i + width - 1) % width);
			}
			memo.MergeGroups(next, group, undo);
			group = next;
			shift = 0;
		}
		const auto before = budget.GetConsumedWork();
		SearchBudget::WorkScope scope(budget, 16, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto handle = MemoExpressionHandle::Attach(memo, group, expression, budget, progress);
		REQUIRE(budget.GetConsumedWork() - before <= 16);
		if (!handle) {
			REQUIRE(mode >= 2);
			continue;
		}
		if (mode == 4) {
			REQUIRE(attempt >= 8);
		}
		auto &original = memo.GetOperatorSnapshot(expression).GetOutputBindings();
		auto &outputs = handle->GetOutputBindings();
		REQUIRE(outputs.size() == width);
		CHECK(RefersToSameObject(outputs, original) == (shift == 0));
		for (idx_t i = 0; i < width; i++) {
			CHECK(outputs[i] == original[(i + width - shift) % width]);
		}
		auto again = MemoExpressionHandle::Attach(memo, group, expression, budget, progress);
		if (again) {
			CHECK(again->GetOutputBindings() == outputs);
			return;
		}
	}
	FAIL("Memo output attachment did not converge");
}

TEST_CASE("Memo handles resume reordered child types and reject stale collations",
          "[cbo][cbo_output_layout][cbo_handle_outputs]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	constexpr idx_t width = 129;
	auto input = [&](idx_t table, idx_t shift, const LogicalType &text_type) {
		vector<unique_ptr<Expression>> values;
		for (idx_t i = 0; i < width; i++) {
			auto slot = (i + shift) % width;
			if (slot == 0) {
				auto text = make_uniq<BoundConstantExpression>(Value("x"));
				text->SetReturnType(text_type);
				values.push_back(std::move(text));
			} else {
				values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t(slot))));
			}
		}
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return plan;
	};
	vector<unique_ptr<Expression>> values;
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(1)));
	auto parent = make_uniq<LogicalProjection>(TableIndex(3), std::move(values));
	parent->children.push_back(input(1, 1, LogicalType::VARCHAR));
	auto root = memo.InsertLogicalPlan(std::move(parent));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto alias = memo.GetChildGroups(expression).at(0);
	auto canonical = memo.InsertLogicalPlan(input(2, 0, LogicalType::VARCHAR));
	vector<idx_t> mapping;
	for (idx_t i = 0; i < width; i++) {
		mapping.push_back((i + 1) % width);
	}
	memo.MergeGroups(canonical, alias, mapping);
	SearchBudget budget(*con.context, 10000);
	MemoExpressionHandle::InputProgress progress;
	auto attach = [&]() {
		for (idx_t attempt = 0; attempt < 128; attempt++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, 16, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto handle = MemoExpressionHandle::Attach(memo, root, expression, budget, progress);
			REQUIRE(budget.GetConsumedWork() - before <= 16);
			if (handle) {
				CHECK(handle->GetChildGroup(0) == alias);
				return true;
			}
		}
		return false;
	};
	REQUIRE(attach());
	auto changed = memo.InsertLogicalPlan(input(4, 0, LogicalType::VARCHAR_COLLATION("nocase")));
	memo.MergeGroups(changed, canonical);
	REQUIRE_THROWS_WITH(attach(), Catch::Contains("child output type or position changed"));
}

TEST_CASE("Resumed CSE stores one path link per visible node across nested roots",
          "[cbo][cbo_cse_analysis][cbo_cse_deep]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t depth = 32;
	string expr = "i";
	for (idx_t i = 0; i < depth; i++) {
		expr = "sign(" + expr + ")";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT " + expr + ", i, " + expr + " FROM range(3) t(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	const auto &op = *planner.plan;
	auto bindings = op.children.at(0)->GetColumnBindings();
	CommonSubExpressionOptimizer::InputProgress progress;
	struct Stop {};
	for (idx_t attempt = 0; attempt < 512; attempt++) {
		idx_t used = 0;
		try {
			auto analysis = CommonSubExpressionOptimizer::Analyze(
			    op, bindings, depth + 1,
			    [&]() {
				    if (++used > 31) {
					    throw Stop();
				    }
			    },
			    progress);
			REQUIRE(attempt > 0);
			REQUIRE(analysis);
			REQUIRE(analysis->paths.entries.size() == 2 * (depth + 1) + 1);
			REQUIRE(analysis->expressions.size() == depth);
			vector<vector<idx_t>> expected {{0}, {2}};
			for (const auto &entry : analysis->expressions) {
				CHECK(OccurrencePaths(*analysis, entry) == expected);
				for (auto &path : expected) {
					path.push_back(0);
				}
			}
			con.Rollback();
			return;
		} catch (const Stop &) {
			REQUIRE(used == 32);
		}
	}
	FAIL("CSE did not finish nested paths within the stage bound");
}

TEST_CASE("CBO resolves repeated CASE results without rescanning all sibling arms",
          "[cbo][cbo_cse_analysis][cbo_cse_case_paths]") {
	const bool operand = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto analyze = [&](idx_t width) {
		CAPTURE(operand, width);
		string sql = operand ? "SELECT CASE random()" : "SELECT CASE";
		for (idx_t i = 0; i < width; i++) {
			sql += string(operand ? " WHEN " : " WHEN i=") + to_string(i) + " THEN sign(i)";
		}
		Parser parser(*con.context);
		parser.ParseQuery(sql + " ELSE sign(j) END, sign(i), sign(j) FROM (SELECT i,-i j FROM range(3) t(i)) s");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &op = *planner.plan;
		idx_t work = 0;
		auto analysis =
		    CommonSubExpressionOptimizer::Analyze(op, op.children.at(0)->GetColumnBindings(), 64, [&]() { work++; });
		REQUIRE(analysis);
		REQUIRE(analysis->expressions.size() == 2);
		auto &then_expr = analysis->expressions[0];
		auto &else_expr = analysis->expressions[1];
		auto arms = OccurrencePaths(*analysis, then_expr);
		REQUIRE(arms.size() == width + 1);
		CHECK(arms.front() == vector<idx_t> {1});
		CHECK(then_expr.conditional_occurrences.size() == width);
		std::sort(arms.begin() + 1, arms.end());
		for (idx_t i = 0; i < width; i++) {
			CHECK(arms[i + 1] == vector<idx_t> {0, operand + 2 * i + 1});
		}
		CHECK(OccurrencePaths(*analysis, else_expr) == vector<vector<idx_t>> {{2}, {0, operand + 2 * width}});
		CHECK(else_expr.conditional_occurrences == vector<idx_t> {1});
		return work;
	};
	const auto narrow = analyze(32);
	const auto wide = analyze(64);
	CHECK(wide <= 2 * narrow);
	con.Rollback();
}

TEST_CASE("Resumed CSE preserves conditional evaluation and late depth rejection",
          "[cbo][cbo_cse_analysis][cbo_cse_deep]") {
	const bool over_depth = GENERATE(false, true);
	CAPTURE(over_depth);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	string args = "sign(i)";
	for (idx_t i = 1; i < 64; i++) {
		args += ", sign(i)";
	}
	Parser parser(*con.context);
	parser.ParseQuery("SELECT CASE WHEN i = 0 THEN hash(" + args + ") ELSE hash(" + args +
	                  ") END, sign(sign(sign(sign(sign(sign(i)))))) FROM range(3) t(i)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	const auto &op = *planner.plan;
	auto bindings = op.children.at(0)->GetColumnBindings();
	const idx_t depth = over_depth ? 5 : 16;
	auto direct = CommonSubExpressionOptimizer::Analyze(op, bindings, depth, [] {});
	REQUIRE(bool(direct) == !over_depth);
	if (direct) {
		REQUIRE(direct->expressions.empty());
	}
	CommonSubExpressionOptimizer::InputProgress progress;
	struct Stop {};
	for (idx_t attempt = 0; attempt < 256; attempt++) {
		idx_t used = 0;
		try {
			auto analysis = CommonSubExpressionOptimizer::Analyze(
			    op, bindings, depth,
			    [&]() {
				    if (used == 31) {
					    throw Stop();
				    }
				    used++;
			    },
			    progress);
			REQUIRE(attempt > 0);
			REQUIRE(bool(analysis) == !over_depth);
			if (analysis) {
				CHECK(analysis->expressions.empty());
				CHECK(analysis->paths.entries.empty());
			}
			con.Rollback();
			return;
		} catch (const Stop &) {
			REQUIRE(used == 31);
		}
	}
	FAIL("CSE did not finish the conditional tree within the stage bound");
}

TEST_CASE("Memo CSE needs only the visibility pass when no pair can exist",
          "[cbo][cbo_cse_analysis][cbo_cse_single_pass]") {
	const bool aggregate = GENERATE(false, true);
	const bool scalar = GENERATE(false, true);
	CAPTURE(aggregate, scalar);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	string input = scalar ? "lower(s)" : "s";
	string select = aggregate ? "min(" + input + "), max(s)" : input + ", s";
	parser.ParseQuery("SELECT " + select + " FROM (VALUES ('a')) t(s)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	if (aggregate) {
		root = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
	}
	SearchBudget budget(*con.context, 10000);
	auto handle = MemoExpressionHandle::Attach(memo, root, memo.GetRepresentativeExpressionId(root), budget);
	REQUIRE(handle);
	const idx_t work = 1 + 2 + (aggregate ? 2 : 0) + (scalar ? 1 : 0);
	SearchBudget::WorkScope scope(budget, work, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
	auto result = handle->AnalyzeCommonSubExpressions();
	REQUIRE(result);
	CHECK(result->expressions.empty());
	CHECK(result->input_slots.empty());
	CHECK_FALSE(scope.IsSearchStopped());
	con.Rollback();
}

TEST_CASE("Memo common expression analysis owns positions and respects search stops", "[cbo][cbo_cse_analysis]") {
	const bool aggregate = GENERATE(false, true);
	CAPTURE(aggregate);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cse_inputs(s VARCHAR, t VARCHAR)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(aggregate ? "SELECT count(DISTINCT lower(s)), max(lower(s)), count(lower(t)) FROM cse_inputs"
	                            : "SELECT length(lower(s)), lower(s), lower(t), upper(t) COLLATE NOCASE, "
	                              "upper(t) COLLATE NFC, random(), random(), coalesce(s, t::INTEGER::VARCHAR), "
	                              "coalesce(s, t::INTEGER::VARCHAR || 'x'), t::INTEGER, t::INTEGER FROM cse_inputs");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(planner.plan));
	if (aggregate) {
		group = memo.GetChildGroups(memo.GetLogicalGroupExpressions(group).at(0)).at(0);
	}
	const auto expression = memo.GetLogicalGroupExpressions(group).at(0);
	SearchBudget budget(*con.context, 10000);
	auto handle = MemoExpressionHandle::Attach(memo, group, expression, budget);
	REQUIRE(handle);
	REQUIRE(handle->GetOperator().type == (aggregate ? LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY
	                                                 : LogicalOperatorType::LOGICAL_PROJECTION));
	CHECK_FALSE(CommonSubExpressionOptimizer::Analyze(handle->GetOperator(), handle->GetChildBindings()[0], 1, [] {}));
	const auto revision = memo.GetVersion();
	auto before = handle->GetOperator().ToString();
	{
		SearchBudget::WorkScope stop(budget, 4, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		CHECK_FALSE(handle->AnalyzeCommonSubExpressions());
		CHECK(stop.IsSearchStopped());
	}
	REQUIRE_FALSE(budget.IsExhausted());
	auto first = handle->AnalyzeCommonSubExpressions();
	auto second = handle->AnalyzeCommonSubExpressions();
	REQUIRE(first);
	REQUIRE(second);
	REQUIRE(first->expressions.size() == 1);
	REQUIRE(second->expressions.size() == 1);
	const auto &entry = first->expressions.at(0);
	CHECK(OccurrencePaths(*first, entry) ==
	      (aggregate ? vector<vector<idx_t>> {{0, 0}, {1, 0}} : vector<vector<idx_t>> {{0, 0}, {1}}));
	CHECK(entry.node_count == 2);
	REQUIRE(handle->GetChildBindings().size() == 1);
	const auto &bindings = handle->GetChildBindings()[0];
	CHECK(entry.input_bindings == vector<ColumnBinding> {bindings[0]});
	REQUIRE(bindings.size() == 2);
	CHECK(first->input_slots.at(bindings[0]) == 0);
	CHECK(first->input_slots.at(bindings[1]) == 1);
	auto repeated = CommonSubExpressionOptimizer::Analyze(handle->GetOperator(),
	                                                      {bindings[1], bindings[0], bindings[1]}, 32, [] {});
	REQUIRE(repeated);
	REQUIRE(repeated->input_slots.size() == 2);
	CHECK(repeated->input_slots.at(bindings[1]) == 0);
	CHECK(repeated->input_slots.at(bindings[0]) == 1);
	CHECK(second->expressions.at(0).occurrences == entry.occurrences);
	CHECK(second->expressions.at(0).node_count == entry.node_count);
	CHECK(second->expressions.at(0).input_bindings == entry.input_bindings);
	CHECK(memo.GetVersion() == revision);
	CHECK(handle->GetOperator().ToString() == before);
	con.Rollback();
}

TEST_CASE("CBO native matcher enumerates the child alternative product", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto left_first = memo.GetLogicalGroupExpressions(left)[0];
	auto left_other = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto left_second = memo.GetLogicalGroupExpressions(left_other)[0];
	memo.MergeGroups(left, left_other);
	auto right = memo.InsertLogicalPlan(RuleConstant(3, 9));
	auto right_first = memo.GetLogicalGroupExpressions(right)[0];
	auto right_other = memo.InsertLogicalPlan(RuleConstant(4, 9));
	auto right_second = memo.GetLogicalGroupExpressions(right_other)[0];
	memo.MergeGroups(right, right_other);
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(3, 9)));
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	auto pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	SearchBudget budget(*con.context, 100);
	vector<pair<idx_t, idx_t>> bindings;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, root, pattern, budget, [&](const MemoBinding &binding) {
		        bindings.emplace_back(binding.children[0].expression.index, binding.children[1].expression.index);
		        return true;
	        }) == MemoMatchResult::COMPLETED);
	vector<pair<idx_t, idx_t>> expected {{left_first.index, right_first.index},
	                                     {left_first.index, right_second.index},
	                                     {left_second.index, right_first.index},
	                                     {left_second.index, right_second.index}};
	REQUIRE(bindings == expected);
}

TEST_CASE("CBO native matcher preserves requested alias boundaries", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto a = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto b = memo.InsertLogicalPlan(RuleConstant(2, 7));
	memo.MergeGroups(a, b);
	SearchBudget budget(*con.context, 100);
	idx_t calls = 0;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(
	            memo, b,
	            MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                               {MemoPattern::CreateGroupPattern()}),
	            budget, [&](const MemoBinding &binding) {
		            REQUIRE(binding.group == b);
		            REQUIRE(memo.ResolveGroup(memo.GetExpressionGroup(binding.expression)) == memo.ResolveGroup(b));
		            calls++;
		            return true;
	            }) == MemoMatchResult::COMPLETED);
	REQUIRE(calls == 2);
}

TEST_CASE("CBO group patterns remain opaque and native matching does not copy scans", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto copies = make_shared_ptr<idx_t>(0);
	auto group = memo.InsertLogicalPlan(RuleScan(5, copies));
	auto before = *copies;
	SearchBudget budget(*con.context, 100);
	idx_t calls = 0;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, group, MemoPattern::CreateGroupPattern(), budget,
	                                             [&](const MemoBinding &binding) {
		                                             REQUIRE(binding.group == group);
		                                             REQUIRE_FALSE(binding.expression.IsValid());
		                                             REQUIRE(binding.children.empty());
		                                             calls++;
		                                             return true;
	                                             }) == MemoMatchResult::COMPLETED);
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, group,
	                                             MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET),
	                                             budget, [&](const MemoBinding &binding) {
		                                             REQUIRE(binding.expression.IsValid());
		                                             calls++;
		                                             return true;
	                                             }) == MemoMatchResult::COMPLETED);
	REQUIRE(calls == 2);
	REQUIRE(*copies == before);
}

TEST_CASE("CBO scan rewrites detach bind data only on write", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Memo memo;
	auto copies = make_shared_ptr<idx_t>(0);
	auto group = memo.InsertLogicalPlan(RuleScan(5, copies));
	auto before = *copies;
	SearchBudget budget(*con.context, 100);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET);
	auto result = NativeRuleAdapter::EnumerateBindings(memo, group, pattern, budget, [&](const MemoBinding &binding) {
		auto fragment = NativeRuleFragment::CopyBinding(memo, binding, budget, *binder, 64, 64, true);
		REQUIRE(fragment);
		auto &data = fragment->GetPlan()->Cast<LogicalGet>().bind_data;
		const auto &source = memo.GetOperatorSnapshot(binding.expression).GetOperator().Cast<LogicalGet>().bind_data;
		REQUIRE(data.shares_with(source));
		REQUIRE(*copies == before);
		data.write();
		REQUIRE_FALSE(data.shares_with(source));
		return true;
	});
	REQUIRE(result == MemoMatchResult::COMPLETED);
	REQUIRE(*copies == before + 1);
}

TEST_CASE("CBO native matcher rejects incompatible types and arities", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 100);
	idx_t calls = 0;
	auto emit = [&](const MemoBinding &) {
		calls++;
		return true;
	};
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, root,
	                                             MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_GET),
	                                             budget, emit) == MemoMatchResult::COMPLETED);
	REQUIRE(NativeRuleAdapter::EnumerateBindings(
	            memo, root, MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION), budget,
	            emit) == MemoMatchResult::COMPLETED);
	REQUIRE(calls == 0);
}

TEST_CASE("CBO native matcher bounds partial binding work", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(2, 9)));
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	auto pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	for (auto limit : {idx_t(0), idx_t(2)}) {
		SearchBudget budget(*con.context, limit);
		idx_t calls = 0;
		REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, root, pattern, budget, [&](const MemoBinding &) {
			        calls++;
			        return true;
		        }) == MemoMatchResult::BUDGET_EXHAUSTED);
		REQUIRE(calls == 0);
		REQUIRE(budget.GetConsumedWork() <= limit);
	}
}

TEST_CASE("CBO native matcher supports early stop and propagates cancellation", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 100);
	idx_t calls = 0;
	REQUIRE(NativeRuleAdapter::EnumerateBindings(memo, root, MemoPattern::CreateGroupPattern(), budget,
	                                             [&](const MemoBinding &) {
		                                             calls++;
		                                             return false;
	                                             }) == MemoMatchResult::STOPPED);
	REQUIRE(calls == 1);
	con.Interrupt();
	REQUIRE_THROWS_WITH(NativeRuleAdapter::EnumerateBindings(memo, root, MemoPattern::CreateGroupPattern(), budget,
	                                                         [](const MemoBinding &) { return true; }),
	                    Catch::Contains("Interrupted!"));
}

TEST_CASE("CBO native matcher rejects mutation during a binding enumeration", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 100);
	REQUIRE_THROWS_WITH(NativeRuleAdapter::EnumerateBindings(memo, root, MemoPattern::CreateGroupPattern(), budget,
	                                                         [&](const MemoBinding &) {
		                                                         memo.InsertLogicalPlan(RuleConstant(2, 8));
		                                                         return true;
	                                                         }),
	                    Catch::Contains("Memo changed during native rule matching"));
}

TEST_CASE("CBO native matcher rejects physical insertion during binding enumeration", "[cbo][cbo_physical_memo]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 100);
	REQUIRE_THROWS_WITH(
	    NativeRuleAdapter::EnumerateBindings(memo, root, MemoPattern::CreateGroupPattern(), budget,
	                                         [&](const MemoBinding &) {
		                                         PhysicalExpressionDescriptor physical;
		                                         physical.origin = memo.GetRepresentativeExpressionId(root);
		                                         physical.implementation = PhysicalOperatorId(1);
		                                         physical.op =
		                                             make_shared_ptr<TestPhysicalOperator>(physical.implementation);
		                                         auto children = memo.GetChildGroups(physical.origin);
		                                         REQUIRE(memo.InsertPhysicalExpression(physical, children));
		                                         return true;
	                                         }),
	    Catch::Contains("Memo changed during native rule matching"));
}

TEST_CASE("CBO native matcher bounds nesting and retains callback errors", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 100);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	REQUIRE_THROWS_WITH(NativeRuleAdapter::EnumerateBindings(
	                        memo, root, pattern, budget, [](const MemoBinding &) { return true; }, 1),
	                    Catch::Contains("native rule matching depth limit"));
	REQUIRE_THROWS_WITH(
	    NativeRuleAdapter::EnumerateBindings(
	        memo, root, MemoPattern::CreateGroupPattern(), budget,
	        [](const MemoBinding &) -> bool { throw InternalException("native rule callback failure"); }),
	    Catch::Contains("native rule callback failure"));
}

TEST_CASE("CBO candidate submission retains alternatives and deduplicates repeated work", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	SearchBudget budget(*con.context, 10);
	NativeCandidateSink sink(memo, budget);
	auto inserted = sink.InsertCandidate(RuleId(3), source, target, RuleConstantSnapshot(2, 42), {child}, {0});
	REQUIRE(inserted);
	REQUIRE(inserted->group == memo.ResolveGroup(target));
	REQUIRE(memo.GetLogicalGroupExpressions(target).size() == 2);
	REQUIRE(sink.GetCandidateRecords().size() == 1);
	REQUIRE(sink.GetCandidateRecords()[0].rule == RuleId(3));
	REQUIRE(sink.GetCandidateRecords()[0].source == source);
	REQUIRE(sink.GetCandidateRecords()[0].memo_changed);
	auto version = memo.GetVersion();
	auto count = memo.GetExpressionCount();
	auto repeated = sink.InsertCandidate(RuleId(3), source, target, RuleConstantSnapshot(2, 42), {child}, {0});
	REQUIRE(repeated);
	REQUIRE(repeated->expression == inserted->expression);
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE_FALSE(sink.GetCandidateRecords()[1].memo_changed);
}

TEST_CASE("Independent projection names do not share a scalar comparison bucket",
          "[cbo][cbo_rules][cbo_projection_publication]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	const idx_t count = 128;
	for (idx_t i = 0; i < count; i++) {
		memo.InsertLogicalPlan(RuleConstant(i + 1, 42));
	}
	CHECK(memo.GetGroupCount() == count + 1);
	CHECK(profile.counters[static_cast<idx_t>(MemoProfileKind::EQUAL)].calls <= 2 * count);
}

TEST_CASE("An interrupted projection merge does not publish a reusable result",
          "[cbo][cbo_rules][cbo_projection_publication]") {
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(target);
	auto children = memo.GetChildGroups(source);
	ExpressionOrigin origin {RuleId(3), source, false};
	const auto before = memo.GetExpressionCount();
	auto stop = [&]() {
		if (memo.GetExpressionCount() > before) {
			throw InterruptException();
		}
	};
	REQUIRE_THROWS_MATCHES(
	    memo.InsertEquivalentExpression(target, RuleConstantSnapshot(2, 42), children, {}, origin, stop),
	    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	CHECK(memo.GetExpressionCount() == before);
	// Reuse the rolled-back id for an unrelated projection before retrying.
	auto independent = memo.InsertLogicalPlan(RuleConstant(3, 0));
	auto next = memo.InsertEquivalentExpression(target, RuleConstantSnapshot(4, 42), children, {}, origin);
	CHECK(memo.ResolveGroup(independent) != memo.ResolveGroup(next.group));
	CHECK(memo.GetLogicalGroupExpressions(target).size() == 2);
	auto repeated = memo.InsertEquivalentExpression(target, RuleConstantSnapshot(4, 42), children, {}, origin);
	CHECK(next.expression == repeated.expression);
}

TEST_CASE("Projection publication respects output names and target coordinates",
          "[cbo][cbo_rules][cbo_projection_publication]") {
	const bool plan = GENERATE(false, true);
	CAPTURE(plan);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto pair = [](idx_t table) {
		auto op = RuleConstant(table, 42);
		op->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		op->ResolveOperatorTypes();
		return op;
	};
	auto target = memo.InsertLogicalPlan(pair(1));
	auto source = memo.GetRepresentativeExpressionId(target);
	auto child = memo.GetChildGroups(source)[0];
	SearchBudget budget(*con.context, 100);
	NativeCandidateSink sink(memo, budget);
	auto publish = [&](idx_t table, vector<idx_t> mapping) {
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(pair(table)).snapshot;
		if (!plan) {
			return sink.InsertCandidate(RuleId(3), source, target, std::move(snapshot), {child}, std::move(mapping));
		}
		NativeCandidatePlan candidate;
		candidate.AddExpression(std::move(snapshot), {NativeCandidateInput::ExistingGroup(child)});
		return sink.InsertPlanCandidate(RuleId(3), source, target, std::move(candidate), std::move(mapping));
	};
	auto first = publish(2, {});
	REQUIRE(first);
	CHECK(first->expression != source);
	auto version = memo.GetVersion();
	auto repeated = publish(2, {0, 1});
	REQUIRE(repeated);
	CHECK(repeated->expression == first->expression);
	CHECK(memo.GetVersion() == version);
	CHECK_FALSE(sink.GetCandidateRecords().back().memo_changed);
	auto renamed = publish(3, {0, 1});
	REQUIRE(renamed);
	CHECK(renamed->expression != first->expression);
	CHECK(memo.GetVersion() != version);
	CHECK(sink.GetCandidateRecords().back().memo_changed);
	auto reordered = publish(4, {1, 0});
	REQUIRE(reordered);
	CHECK(reordered->expression != first->expression);
	CHECK(memo.GetOutputSlotMapping(memo.GetExpressionGroup(reordered->expression)) == vector<idx_t> {1, 0});
	REQUIRE_THROWS_MATCHES(publish(5, {0, 0}), std::exception,
	                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("bijection")));
	auto independent = memo.InsertLogicalPlan(pair(6));
	CHECK(memo.ResolveGroup(independent) != memo.ResolveGroup(target));
	// An exact name match still joins the groups.
	auto original = memo.GetRepresentativeExpressionId(independent);
	auto exact = publish(6, {});
	REQUIRE(exact);
	CHECK(exact->expression == original);
	CHECK(memo.ResolveGroup(independent) == memo.ResolveGroup(target));
}

TEST_CASE("CBO candidate history moves linearly across repeated publications", "[cbo][cbo_rules][cbo_record_growth]") {
	const bool plan = GENERATE(false, true);
	CAPTURE(plan);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(target);
	auto child = memo.GetChildGroups(source)[0];
	const idx_t count = 257;
	SearchBudget budget(*con.context, count);
	NativeCandidateSink sink(memo, budget);
	const auto &records = sink.GetCandidateRecords();
	idx_t moved = 0;
	for (idx_t i = 0; i < count; i++) {
		auto capacity = records.capacity();
		if (plan) {
			NativeCandidatePlan candidate;
			candidate.AddExpression(RuleConstantSnapshot(2, 42), {NativeCandidateInput::ExistingGroup(child)});
			REQUIRE(sink.InsertPlanCandidate(RuleId(i), source, target, std::move(candidate)));
		} else {
			REQUIRE(sink.InsertCandidate(RuleId(i), source, target, RuleConstantSnapshot(2, 42), {child}, {0}));
		}
		if (capacity != records.capacity()) {
			moved += i;
		}
	}
	CHECK(moved < 2 * count);
	REQUIRE(records.size() == count);
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == count);
	CHECK(memo.GetLogicalGroupExpressions(target).size() == 2);
	for (idx_t i = 0; i < count; i++) {
		CHECK(records[i].rule == RuleId(i));
		CHECK(records[i].insertion.expression == records.front().insertion.expression);
		CHECK(records[i].output_mapping == vector<idx_t> {0});
		CHECK(records[i].memo_changed == (i == 0));
	}
}

TEST_CASE("CBO candidate submission rolls back invalid output mappings", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 10);
	NativeCandidateSink sink(memo, budget);
	REQUIRE_THROWS_WITH(sink.InsertCandidate(RuleId(0), source, target, RuleConstantSnapshot(2, 42), {child}, {1}),
	                    Catch::Contains("type-preserving output bijection"));
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(memo.GetLogicalGroupExpressions(target).size() == 1);
	REQUIRE(sink.GetCandidateRecords().empty());
	REQUIRE(sink.InsertCandidate(RuleId(0), source, target, RuleConstantSnapshot(2, 42), {child}, {0}));
}

TEST_CASE("CBO candidate submission enforces source and child boundaries", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto other = memo.InsertLogicalPlan(RuleConstant(3, 99));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	auto count = memo.GetExpressionCount();
	SearchBudget budget(*con.context, 10);
	NativeCandidateSink sink(memo, budget);
	REQUIRE_THROWS_WITH(sink.InsertCandidate(RuleId(0), memo.GetLogicalGroupExpressions(other)[0], target,
	                                         RuleConstantSnapshot(2, 42), {child}),
	                    Catch::Contains("Candidate source does not belong to target group"));
	auto bad = RuleConstant(2, 42);
	bad->children[0] = make_uniq<LogicalDummyScan>(TableIndex(999));
	bad->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(bad));
	REQUIRE_THROWS_WITH(sink.InsertCandidate(RuleId(0), source, target, std::move(captured.snapshot), {child}),
	                    Catch::Contains("child output boundary mismatch"));
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE(sink.GetCandidateRecords().empty());
}

TEST_CASE("CBO candidate submission cannot replace a scan occurrence", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto copies = make_shared_ptr<idx_t>(0);
	auto target = memo.InsertLogicalPlan(RuleScan(5, copies));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto count = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 10);
	NativeCandidateSink sink(memo, budget);
	auto captured = NativeOperatorSnapshot::CaptureOperator(RuleScan(5, copies));
	REQUIRE_THROWS_WITH(sink.InsertCandidate(RuleId(0), source, target, std::move(captured.snapshot), {}),
	                    Catch::Contains("changes evaluation occurrences"));
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(sink.GetCandidateRecords().empty());
}

TEST_CASE("CBO candidate submission leaves the Memo unchanged after budget exhaustion", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetLogicalGroupExpressions(target)[0];
	auto child = memo.GetChildGroups(source)[0];
	auto count = memo.GetExpressionCount();
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 0);
	NativeCandidateSink sink(memo, budget);
	REQUIRE_FALSE(sink.InsertCandidate(RuleId(0), source, target, RuleConstantSnapshot(2, 42), {child}));
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(sink.GetCandidateRecords().empty());
	REQUIRE(budget.IsExhausted());
}

TEST_CASE("CBO builtin exploration masks are independent across searches", "[cbo][cbo_rules][cbo_builtin_catalog]") {
	const auto &registry = DefaultImplementationRules();
	const auto root = LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	const auto all = cbo::LogicalCandidates(root);
	const auto candidates = registry.ExplorationCandidates(root, all);
	REQUIRE(candidates.size() > 1);
	const auto selected = candidates.back();
	cbo::TransformSet stage;
	stage.Include(*registry.GetExplorationRule(selected).id);
	REQUIRE(registry.ExplorationCandidates(root, stage) == vector<RuleId> {selected});
	REQUIRE(registry.ExplorationCandidates(root, all) == candidates);
}

TEST_CASE("CBO rule registry validates unique names and freezes before search", "[cbo][cbo_rules]") {
	NativeRuleRegistry registry;
	registry.RegisterRule(RegistryConstantRule("constant_alternative"));
	REQUIRE_THROWS_WITH(registry.RegisterRule(RegistryConstantRule("constant_alternative")),
	                    Catch::Contains("already registered"));
	REQUIRE_THROWS_WITH(registry.RegisterRule(RegistryConstantRule("")), Catch::Contains("requires a name"));
	registry.Freeze();
	REQUIRE_THROWS_WITH(registry.RegisterRule(RegistryConstantRule("another_alternative")), Catch::Contains("frozen"));
}

TEST_CASE("CBO relative work limits reject invalid reserve divisors", "[cbo][cbo_rules][cbo_a52_policy_validation]") {
	const auto divisor = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(4));
	CAPTURE(divisor);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("relative_work");
	rule.remaining_work_divisor = divisor;
	if (divisor < 2) {
		REQUIRE_THROWS_WITH(registry.RegisterRule(std::move(rule)), Catch::Contains("divisor of at least two"));
	} else {
		REQUIRE(registry.RegisterRule(std::move(rule)) == RuleId(0));
	}
}

TEST_CASE("CBO registered exploration converges without replacing the original", "[cbo][cbo_rules]") {
	const bool trace = GENERATE(false, true);
	CAPTURE(trace);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto original = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	auto rule = registry.RegisterRule(RegistryConstantRule("constant_alternative"));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, nullptr,
	                        trace ? NativeRuleHistory::KEEP : NativeRuleHistory::DISCARD);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	auto expressions = memo.GetLogicalGroupExpressions(root);
	REQUIRE(expressions.size() == 2);
	REQUIRE(expressions[0] == original);
	REQUIRE(search.GetCandidateRecords().empty() == !trace);
	REQUIRE(search.GetRuleTriggers().empty() == !trace);
	for (auto &record : search.GetCandidateRecords()) {
		REQUIRE(record.rule == rule);
		REQUIRE(memo.ResolveGroup(memo.GetExpressionGroup(record.source)) == memo.ResolveGroup(root));
	}
	auto version = memo.GetVersion();
	auto triggered = search.GetRuleTriggers().size();
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(search.GetRuleTriggers().size() == triggered);
}

TEST_CASE("CBO waiting exploration jobs stop after their expression leaves active membership",
          "[cbo][cbo_rules][cbo_retired_expression_job]") {
	const bool reverse = GENERATE(false, true);
	CAPTURE(reverse);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto filtered = [](idx_t table) -> unique_ptr<LogicalOperator> {
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(RuleConstant(table, 42));
		filter->ResolveOperatorTypes();
		return std::move(filter);
	};
	Memo memo;
	auto root =
	    memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(filtered(reverse ? 2 : 1), filtered(reverse ? 1 : 2)));
	NativeRuleRegistry registry;
	auto merge = RegistryConstantRule("merge_equal_constant_inputs", 1);
	merge.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return context.memo.GetOperatorSnapshot(binding.expression)
		           .GetOperator()
		           .Cast<LogicalProjection>()
		           .table_index == TableIndex(2);
	};
	registry.RegisterRule(std::move(merge));
	idx_t retired_callbacks = 0;
	NativeRuleDefinition filter;
	filter.name = "observe_filter_exploration";
	filter.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	filter.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		auto members = context.memo.GetLogicalGroupExpressions(context.memo.GetExpressionGroup(binding.expression));
		if (std::find(members.begin(), members.end(), binding.expression) == members.end()) {
			retired_callbacks++;
		}
		return true;
	};
	filter.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(filter));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	CHECK(retired_callbacks == 0);
	auto head = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(head);
	REQUIRE(children.size() == 2);
	CHECK(memo.ResolveGroup(children[0]) == memo.ResolveGroup(children[1]));
	CHECK(memo.GetLogicalGroupExpressions(children[0]).size() == 1);
}

TEST_CASE("CBO rule promise rejects before binding and preserves the query budget",
          "[cbo][cbo_rules][cbo_rule_promise]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto disabled = GENERATE(false, true);
	const auto applicable = GENERATE(false, true);
	CAPTURE(disabled, applicable);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("promised_alternative");
	idx_t promises = 0;
	idx_t legal = 0;
	rule.promise = [&](GroupExpressionId source, NativeRuleContext &context) {
		promises++;
		CHECK(source == expression);
		CHECK(&context.memo == &memo);
		return applicable;
	};
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		legal++;
		return true;
	};
	auto id = registry.RegisterRule(std::move(rule));
	NativeRulePolicy policy;
	policy.enabled = !disabled;
	SearchBudget budget(*con.context, !disabled && applicable ? 100 : 0);
	NativeRuleSearch search(optimizer, memo, budget, registry, policy);
	CHECK(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(promises == (disabled ? 0 : 1));
	if (disabled || !applicable) {
		CHECK(legal == 0);
		CHECK(budget.GetConsumedWork() == 0);
		CHECK_FALSE(budget.IsExhausted());
		CHECK(search.GetRuleTriggers().empty());
		CHECK(search.GetCandidateRecords().empty());
	} else {
		CHECK(legal == 1);
		CHECK(budget.GetConsumedWork(SearchWork::MATCH) > 0);
		CHECK(search.GetCandidateRecords().size() == 1);
	}
}

TEST_CASE("CBO promises reject Memo changes before accepting, rejecting or suspending a rule",
          "[cbo][cbo_rules][cbo_a52_memo_guard][cbo_promise_guard]") {
	const bool physical = GENERATE(false, true);
	const bool accepted = GENERATE(false, true);
	const auto mode = GENERATE(0, 1, 2);
	CAPTURE(physical, accepted, mode);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto original = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("mutating_promise");
	rule.promise = [&](GroupExpressionId source, NativeRuleContext &context) {
		if (physical) {
			PhysicalExpressionDescriptor descriptor;
			descriptor.origin = source;
			descriptor.implementation = PhysicalOperatorId(17);
			descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(source)));
		} else {
			memo.InsertLogicalPlan(RuleConstant(99, 117));
		}
		if (mode) {
			while (context.budget.TryConsumeWork(SearchWork::MATCH)) {
			}
		}
		return accepted;
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	{
		SearchBudget::WorkScope scope(budget, 100,
		                              mode == 2 ? SearchBudget::WorkScope::LimitMode::THROW
		                                        : SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_THROWS_WITH(search.ApplyRule(original, id),
		                    Catch::Contains("Memo changed during native rule matching"));
	}
	CHECK(search.GetRuleTriggers().empty());
	CHECK(search.GetCandidateRecords().empty());
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
}

TEST_CASE("CBO interrupted promises retry the original binding before closing exploration",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_promise_stop]") {
	const auto mode = GENERATE(0, 1, 2);
	const bool late = GENERATE(false, true);
	CAPTURE(mode, late);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto original = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("interrupted_promise", 3);
	bool interrupted = false;
	rule.promise = [&](GroupExpressionId expression, NativeRuleContext &context) {
		if (expression != original || (late && context.memo.GetLogicalGroupExpressions(root).size() < 2)) {
			return false;
		}
		if (!interrupted) {
			interrupted = true;
			while (context.budget.TryConsumeWork(SearchWork::MATCH)) {
			}
			return false;
		}
		return true;
	};
	auto id = registry.RegisterRule(std::move(rule));
	auto publish = registry.RegisterRule(RegistryConstantRule("preceding_publication", 2));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	const auto target = mode == 1 ? optional<GroupId>(root) : nullopt;
	if (!mode && late) {
		REQUIRE(search.ApplyRule(original, publish) == NativeRuleResult::COMPLETED);
	}
	{
		SearchBudget::WorkScope stage(budget, 1000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		if (!mode) {
			CHECK(search.ApplyRule(original, id) == NativeRuleResult::BUDGET_EXHAUSTED);
		} else {
			REQUIRE(search.Explore(target) == SchedulerResult::BUDGET_EXHAUSTED);
		}
		REQUIRE(interrupted);
		REQUIRE(stage.IsSearchStopped());
		CHECK(memo.GetLogicalGroupExpressions(root).size() == (late ? 2 : 1));
	}
	if (!mode) {
		REQUIRE(search.ApplyRule(original, id) == NativeRuleResult::COMPLETED);
	} else {
		REQUIRE(search.Explore(target) == SchedulerResult::COMPLETED);
		CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
	}
	CHECK(memo.GetLogicalGroupExpressions(root).size() == (!mode && !late ? 2 : 3));
}

TEST_CASE("CBO rule promise is reconsidered after late Memo alternatives", "[cbo][cbo_rules][cbo_rule_promise]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	auto late = RegistryConstantRule("late_promised_alternative", 3);
	idx_t rejected = 0;
	idx_t accepted = 0;
	late.promise = [&](GroupExpressionId, NativeRuleContext &context) {
		if (context.memo.GetLogicalGroupExpressions(root).size() == 1) {
			rejected++;
			return false;
		}
		accepted++;
		return true;
	};
	registry.RegisterRule(std::move(late));
	registry.RegisterRule(RegistryConstantRule("first_alternative", 2));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	CHECK(rejected > 0);
	CHECK(accepted > 0);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 3);
}

TEST_CASE("CBO rule scheduling revisits work after late alternatives", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	auto late = RegistryConstantRule("late_alternative", 3);
	late.legal = [root](const MemoBinding &, NativeRuleContext &context) {
		return context.memo.GetLogicalGroupExpressions(root).size() > 1;
	};
	auto late_id = registry.RegisterRule(std::move(late));
	registry.RegisterRule(RegistryConstantRule("first_alternative", 2));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 3);
	bool rejected = false;
	bool generated = false;
	for (auto &trigger : search.GetRuleTriggers()) {
		if (trigger.rule == late_id) {
			rejected = rejected || !trigger.legal;
			generated = generated || trigger.candidates > 0;
		}
	}
	REQUIRE(rejected);
	REQUIRE(generated);
}

TEST_CASE("CBO registered rules respect the existing disabled optimizer option", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	registry.RegisterRule(RegistryConstantRule("disabled_alternative"));
	SearchBudget budget(*con.context, 0);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(search.GetRuleTriggers().empty());
	REQUIRE(budget.GetConsumedWork() == 0);
}

TEST_CASE("CBO optional exploration stays disabled when optimization is off", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	registry.RegisterRule(RegistryConstantRule("disabled_alternative"));
	SearchBudget budget(*con.context, 0);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(search.GetRuleTriggers().empty());
}

TEST_CASE("CBO binding limits retain completed candidates and leave later rules work",
          "[cbo][cbo_rules][cbo_rule_local_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	plan->children[0] = RuleConstant(2, 7);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetLogicalGroupExpressions(root)[0];
	auto child = memo.GetChildGroups(expression)[0];
	auto other = memo.InsertLogicalPlan(RuleConstant(3, 7));
	memo.MergeGroups(child, other);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("bounded_bindings");
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                       {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                                           {MemoPattern::CreateGroupPattern()})});
	const auto limit = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3));
	CAPTURE(limit);
	rule.binding_limit = limit;
	auto generate = [](idx_t table, const MemoBinding &binding, NativeRuleContext &context,
	                   NativeCandidateEmitter &emit) {
		auto children = context.memo.GetChildGroups(binding.expression);
		auto alternative = RuleConstant(table, 42);
		alternative->children[0] = context.memo.CopyRepresentativePlan(children[0]);
		alternative->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
		                   std::move(children));
	};
	idx_t bindings = 0;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		bindings++;
		generate(10 + binding.children[0].expression.index, binding, context, emit);
	};
	auto id = registry.RegisterRule(std::move(rule));
	auto followup = RegistryConstantRule("later_alternative", 99);
	followup.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		generate(99, binding, context, emit);
	};
	auto later = registry.RegisterRule(std::move(followup));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto result = search.ApplyRule(expression, id);
	CHECK(result == (limit <= 2 ? NativeRuleResult::BINDING_LIMIT : NativeRuleResult::COMPLETED));
	const auto expected = MinValue<idx_t>(limit, 2);
	CHECK(bindings == expected);
	CHECK(search.GetCandidateRecords().size() == expected);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1 + expected);
	CHECK_FALSE(budget.IsExhausted());
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto consumed = budget.GetConsumedWork();
	REQUIRE(search.ApplyRule(expression, later) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork() > consumed);
	CHECK(search.GetCandidateRecords().size() == expected + 1);
	CHECK_FALSE(budget.IsExhausted());
}

TEST_CASE("CBO local work stops preserve emitted candidates without completing a binding",
          "[cbo][cbo_rules][cbo_rule_work_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetLogicalGroupExpressions(root)[0];
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("bounded_work");
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
	rule.work_limit = 32;
	idx_t attempts = 0;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		for (idx_t i = 0; i < 1000; i++) {
			attempts++;
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE) ||
			    !emit.EmitCandidate(RuleConstantSnapshot(2 + i, 42), context.memo.GetChildGroups(binding.expression))) {
				return;
			}
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	auto later = registry.RegisterRule(RegistryConstantRule("later_alternative", 1002));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	CHECK(search.ApplyRule(expression, id) == NativeRuleResult::WORK_LIMIT);
	REQUIRE_FALSE(search.GetCandidateRecords().empty());
	CHECK(attempts > 0);
	CHECK(attempts < 1000);
	CHECK_FALSE(search.GetRuleTriggers().back().completed);
	CHECK(search.GetRuleTriggers().back().candidates == search.GetCandidateRecords().size());
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1 + search.GetCandidateRecords().size());
	CHECK_FALSE(budget.IsExhausted());
	auto consumed = budget.GetConsumedWork();
	auto previous_attempts = attempts;
	CHECK(search.ApplyRule(expression, id) == NativeRuleResult::WORK_LIMIT);
	CHECK(attempts > previous_attempts);
	CHECK(budget.GetConsumedWork() > consumed);
	CHECK_FALSE(search.GetRuleTriggers().back().completed);
	CHECK_FALSE(budget.IsExhausted());
	consumed = budget.GetConsumedWork();
	CHECK(search.ApplyRule(expression, later) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork() > consumed);
	CHECK_FALSE(budget.IsExhausted());
}

TEST_CASE("CBO local work stops during matching differ from total exhaustion",
          "[cbo][cbo_rules][cbo_rule_work_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("matching_work");
	const auto limit = GENERATE(idx_t(0), idx_t(1));
	const auto total = GENERATE(idx_t(0), idx_t(1), idx_t(100));
	CAPTURE(limit, total);
	rule.work_limit = limit;
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, total);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto result = search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], id);
	if (total <= limit) {
		CHECK(result == NativeRuleResult::BUDGET_EXHAUSTED);
		CHECK(budget.IsExhausted());
		CHECK(budget.GetConsumedWork() == total);
	} else {
		CHECK(result == NativeRuleResult::WORK_LIMIT);
		CHECK_FALSE(budget.IsExhausted());
		CHECK(budget.GetConsumedWork() == limit);
		CHECK(budget.TryConsumeWork(SearchWork::GENERATE));
		CHECK(budget.GetConsumedWork() == limit + 1);
	}
	CHECK(search.GetCandidateRecords().empty());
	CHECK(search.GetRuleTriggers().empty());
}

TEST_CASE("CBO work truncation publishes whole plans and discards unfinished fragments",
          "[cbo][cbo_rules][cbo_rule_work_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetLogicalGroupExpressions(root)[0];
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("whole_plan_work");
	rule.work_limit = 32;
	const auto submitting = GENERATE(false, true);
	CAPTURE(submitting);
	rule.generate = [submitting](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto dummy = context.memo.GetChildGroups(binding.expression)[0];
		NativeCandidatePlan plan;
		auto child = plan.AddExpression(RuleConstantSnapshot(50, 7), {NativeCandidateInput::ExistingGroup(dummy)});
		auto parent = RuleConstant(51, 42);
		parent->children[0] = RuleConstant(50, 7);
		parent->ResolveOperatorTypes();
		plan.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
		                   {NativeCandidateInput::NewExpression(child)});
		REQUIRE(emit.EmitPlanCandidate(std::move(plan)));
		if (submitting) {
			NativeCandidatePlan pending;
			auto previous = NativeCandidateInput::ExistingGroup(dummy);
			for (idx_t i = 0; i < 64; i++) {
				auto op = RuleConstant(60 + i, i == 63 ? 42 : 7);
				if (i) {
					op->children[0] = RuleConstant(59 + i, 7);
				}
				op->ResolveOperatorTypes();
				auto added =
				    pending.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(op)).snapshot, {previous});
				previous = NativeCandidateInput::NewExpression(added);
			}
			emit.EmitPlanCandidate(std::move(pending));
			return;
		}
		NativeCandidatePlan unfinished;
		unfinished.AddExpression(RuleConstantSnapshot(60, 7), {NativeCandidateInput::ExistingGroup(dummy)});
		for (idx_t i = 0; i < 1000; i++) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	CHECK(search.ApplyRule(expression, id) == NativeRuleResult::WORK_LIMIT);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	CHECK(memo.GetGroupCount() == groups + 2);
	CHECK(memo.GetExpressionCount() == expressions + 2);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 2);
	CHECK_FALSE(budget.IsExhausted());
	CHECK_FALSE(search.GetRuleTriggers().back().completed);
	for (idx_t e = 0; e < memo.GetExpressionCount(); e++) {
		auto &op = memo.GetOperatorSnapshot(GroupExpressionId(e)).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_PROJECTION) {
			CHECK(op.Cast<LogicalProjection>().table_index != TableIndex(60));
		}
	}
}

TEST_CASE("CBO local stops still reject Memo mutations during candidate generation",
          "[cbo][cbo_rules][cbo_rule_work_limit][cbo_a52_memo_guard]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetLogicalGroupExpressions(root)[0];
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("mutation_before_local_stop");
	rule.work_limit = 32;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		REQUIRE(emit.EmitCandidate(RuleConstantSnapshot(2, 42), context.memo.GetChildGroups(binding.expression)));
		memo.InsertLogicalPlan(RuleConstant(3, 99));
		for (idx_t i = 0; i < 1000; i++) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	CHECK_THROWS_WITH(search.ApplyRule(expression, id), Catch::Contains("Memo changed during native rule matching"));
	CHECK(memo.GetVersion() != version);
	CHECK(search.GetCandidateRecords().empty());
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
	CHECK_FALSE(budget.IsExhausted());
	CHECK(budget.TryConsumeWork(SearchWork::CONTEXT));
}

TEST_CASE("CBO local scopes release the shared budget after cancellation and native errors",
          "[cbo][cbo_rules][cbo_rule_work_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto cancel = GENERATE(false, true);
	CAPTURE(cancel);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("exceptional_work");
	rule.work_limit = 32;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		REQUIRE(emit.EmitCandidate(RuleConstantSnapshot(2, 42), context.memo.GetChildGroups(binding.expression)));
		if (cancel) {
			con.Interrupt();
			context.budget.CheckInterrupt();
		}
		throw InternalException("native generation error under local scope");
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (cancel) {
		REQUIRE_THROWS_WITH(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], id),
		                    Catch::Contains("Interrupted!"));
		con.context->ClearInterrupt();
	} else {
		REQUIRE_THROWS_WITH(search.ApplyRule(memo.GetLogicalGroupExpressions(root)[0], id),
		                    Catch::Contains("native generation error under local scope"));
	}
	CHECK(search.GetCandidateRecords().empty());
	CHECK(memo.GetVersion() == version);
	CHECK_FALSE(budget.IsExhausted());
	for (idx_t i = 0; i < 64; i++) {
		REQUIRE(budget.TryConsumeWork(SearchWork::GENERATE));
	}
}

TEST_CASE("CBO locally bounded transformation jobs still implement and price native plans",
          "[cbo][cbo_rules][cbo_rule_local_limit][cbo_rule_work_limit]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("bounded_job");
	const auto limit_work = GENERATE(false, true);
	CAPTURE(limit_work);
	if (limit_work) {
		rule.work_limit = 32;
		auto source = memo.GetLogicalGroupExpressions(root)[0];
		rule.promise = [source](GroupExpressionId expression, NativeRuleContext &) {
			return expression == source;
		};
		rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
			for (idx_t i = 0; i < 1000; i++) {
				if (!emit.EmitCandidate(RuleConstantSnapshot(2 + i, 42),
				                        context.memo.GetChildGroups(binding.expression))) {
					return;
				}
			}
		};
	} else {
		rule.binding_limit = 1;
	}
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, &rules, true);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	REQUIRE(result.best->IsExecutable());
	CHECK_FALSE(budget.IsExhausted());
	CHECK_FALSE(rules.GetCandidateRecords().empty());
	bool limited = false;
	bool implemented = false;
	for (auto &event : engine.GetJobEvents()) {
		limited |= event.key.type == SearchTaskType::TRANSFORM && event.type == SearchEventType::STATE &&
		           event.state ==
		               static_cast<idx_t>(limit_work ? NativeRuleResult::WORK_LIMIT : NativeRuleResult::BINDING_LIMIT);
		implemented |=
		    event.key.type == SearchTaskType::IMPLEMENT_TRANSFORM && event.type == SearchEventType::COMPLETED;
	}
	CHECK(limited);
	CHECK(implemented);
	con.Rollback();
}

TEST_CASE("CBO rule emission is bounded by the same query budget", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("many_alternatives");
	idx_t attempts = 0;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		for (idx_t i = 0; i < 1000; i++) {
			attempts++;
			if (!emit.EmitCandidate(RuleConstantSnapshot(2 + i, 42), context.memo.GetChildGroups(binding.expression))) {
				break;
			}
		}
	};
	registry.RegisterRule(std::move(rule));
	const auto limit = GENERATE(idx_t(20), idx_t(128));
	CAPTURE(limit);
	SearchBudget budget(*con.context, limit);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::BUDGET_EXHAUSTED);
	if (limit == 128) {
		REQUIRE(attempts > 0);
	}
	REQUIRE(attempts < 1000);
	REQUIRE(budget.GetConsumedWork() <= limit);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
}

TEST_CASE("CBO rule errors propagate before staged candidates enter the Memo",
          "[cbo][cbo_rules][cbo_lifecycle_audit]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto version = memo.GetVersion();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("failing_alternative");
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		emit.EmitCandidate(RuleConstantSnapshot(2, 42), context.memo.GetChildGroups(binding.expression));
		throw InternalException("native exploration generation failure");
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE_THROWS_WITH(search.Explore(), Catch::Contains("native exploration generation failure"));
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(search.GetMemoSearch().GetState(root) == MemoState::UNEXPLORED);
	REQUIRE_THROWS_WITH(search.Explore(root), Catch::Contains("failed native rule search"));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(search.GetCandidateRecords().empty());
	REQUIRE_FALSE(search.GetRuleTriggers().back().completed);
}

TEST_CASE("CBO rule search revisits disabled work when query options change", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	registry.RegisterRule(RegistryConstantRule("constant_alternative"));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
}

TEST_CASE("CBO rule search rejects reentrant execution", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	optional_ptr<NativeRuleSearch> active;
	auto rule = RegistryConstantRule("reentrant");
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		active->Explore();
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	active = &search;
	REQUIRE_THROWS_WITH(search.Explore(), Catch::Contains("running native rule search"));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE_THROWS_WITH(search.Explore(), Catch::Contains("failed native rule search"));
}

TEST_CASE("CBO rule search revisits groups after an external merge", "[cbo][cbo_rules]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 42));
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("after_merge", 3);
	rule.legal = [](const MemoBinding &binding, NativeRuleContext &context) {
		return context.memo.GetLogicalGroupExpressions(binding.group).size() > 1;
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 1000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(search.GetCandidateRecords().empty());
	memo.MergeGroups(left, right);
	REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(right).size() == 3);
}

TEST_CASE("CBO native scalar preparation respects query options without optional quota", "[cbo][cbo_normalize]") {
	DuckDB db(nullptr);
	Connection con(db);
	bool enabled = true;
	SECTION("enabled") {
	}
	SECTION("expression rewriter disabled") {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='expression_rewriter'"));
		enabled = false;
	}
	SECTION("all optional optimizers disabled") {
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		enabled = false;
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 1+2 AS folded_value");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	auto plan = optimizer.LowerMandatoryAggregateRewrites(std::move(planner.plan));
	REQUIRE(plan->expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
	SearchBudget budget(*con.context, 0);
	plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(plan), budget);
	REQUIRE(plan->expressions[0]->GetAlias() == Identifier("folded_value"));
	if (enabled) {
		REQUIRE(plan->expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT);
		REQUIRE(plan->expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(3));
		REQUIRE(budget.GetMandatoryWorkCount() > 0);
	} else {
		REQUIRE(plan->expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
	}
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE_FALSE(budget.IsExhausted());
	con.Rollback();
}

TEST_CASE("CBO scalar preparation freezes secure view statistics before simplification", "[cbo][cbo_normalize]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(RuleConstant(1, 42));
	auto view = make_uniq<LogicalSecureView>("filtered_view", std::move(filter));
	view->ResolveOperatorTypes();
	SearchBudget budget(*con.context, 0);
	auto normalized = NativeRuleAdapter::NormalizeInput(optimizer, std::move(view), budget);
	REQUIRE_FALSE(normalized->Cast<LogicalSecureView>().propagate_statistics);
	auto unfiltered = make_uniq<LogicalSecureView>("unfiltered_view", RuleConstant(1, 42));
	unfiltered->ResolveOperatorTypes();
	normalized = NativeRuleAdapter::NormalizeInput(optimizer, std::move(unfiltered), budget);
	REQUIRE(normalized->Cast<LogicalSecureView>().propagate_statistics);
}

TEST_CASE("CBO binding-only rules require complete patterns", "[cbo][cbo_rules]") {
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("opaque_binding_once");
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	REQUIRE_THROWS_WITH(registry.RegisterRule(std::move(rule)), Catch::Contains("fully specified pattern"));
}

TEST_CASE("CBO binding policies settle legal calls after all their outputs",
          "[cbo][cbo_binding_policy][cbo_binding_cursor]") {
	enum class Mode : uint8_t { ALL, ONCE, TWO, CONTINUE, REJECT_FIRST, LIMIT };
	auto mode = GENERATE(Mode::ALL, Mode::ONCE, Mode::TWO, Mode::CONTINUE, Mode::REJECT_FIRST, Mode::LIMIT);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	memo.MergeGroups(left, memo.InsertLogicalPlan(RuleConstant(2, 7)));
	auto right = memo.InsertLogicalPlan(RuleConstant(3, 9));
	memo.MergeGroups(right, memo.InsertLogicalPlan(RuleConstant(4, 9)));
	memo.MergeGroups(right, memo.InsertLogicalPlan(RuleConstant(5, 9)));
	auto product = []() {
		auto node = make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(3, 9));
		node->ResolveOperatorTypes();
		return node;
	};
	auto root = memo.InsertLogicalPlan(product());
	auto expression = memo.GetRepresentativeExpressionId(root);
	NativeRuleDefinition rule;
	rule.name = "enumerate_product";
	auto child = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                {MemoPattern::CreateGroupPattern()});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {child, child});
	idx_t visited = 0, calls = 0, decisions = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		return ++visited != 1 || mode != Mode::REJECT_FIRST;
	};
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &, NativeCandidateEmitter &emit) {
		if (++calls == 1) {
			return;
		}
		for (idx_t i = 0; i < 2; i++) {
			auto snapshot = NativeOperatorSnapshot::CaptureOperator(product()).snapshot;
			REQUIRE(emit.EmitCandidate(std::move(snapshot), memo.GetChildGroups(binding.expression)));
		}
	};
	if (mode == Mode::LIMIT) {
		rule.binding_limit = 2;
	}
	rule.binding_policy.apply_once = mode == Mode::ONCE || mode == Mode::REJECT_FIRST;
	if (mode == Mode::TWO || mode == Mode::CONTINUE) {
		rule.binding_policy.continue_after_output = [&](const MemoBinding &, const cbo::BindingSummary &summary) {
			++decisions;
			CHECK(summary.visited == visited);
			CHECK(summary.applications == calls);
			CHECK(summary.results == 2 * (calls - 1));
			return mode == Mode::CONTINUE;
		};
	}
	NativeRuleRegistry registry;
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto result = search.ApplyRule(expression, id);
	if (mode == Mode::ALL || mode == Mode::CONTINUE) {
		REQUIRE(result == NativeRuleResult::COMPLETED);
		CHECK(calls == 6);
	} else {
		CHECK(result == (mode == Mode::LIMIT ? NativeRuleResult::BINDING_LIMIT : NativeRuleResult::POLICY_STOP));
		CHECK(calls == (mode == Mode::TWO || mode == Mode::LIMIT ? 2 : 1));
	}
	CHECK(visited == calls + (mode == Mode::REJECT_FIRST ? 1 : 0));
	CHECK(decisions == (mode == Mode::TWO ? 1 : mode == Mode::CONTINUE ? 5 : 0));
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
}

TEST_CASE("CBO variadic patterns preserve fixed ends and independently bind repeated group slots",
          "[cbo][cbo_binding_cursor][cbo_variadic_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t width = GENERATE(2, 3, 4, 5);
	CAPTURE(width);
	Memo memo;
	auto repeated = memo.InsertLogicalPlan(RuleConstant(2, 9));
	auto other = memo.InsertLogicalPlan(RuleConstant(3, 9));
	memo.MergeGroups(repeated, other);
	vector<unique_ptr<LogicalOperator>> inputs;
	inputs.push_back(RuleConstant(1, 7));
	for (idx_t i = 2; i < width; i++) {
		inputs.push_back(RuleConstant(2, 9));
	}
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(4, 11));
	inputs.push_back(std::move(filter));
	auto plan =
	    make_uniq<LogicalSetOperation>(TableIndex(6), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto leaf = MemoPattern::CreateGroupPattern();
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {leaf});
	auto suffix = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {projection});
	auto pattern =
	    MemoPattern::CreateVariadicPattern(LogicalOperatorType::LOGICAL_UNION, {leaf, projection, suffix}, 1, 2, 4);
	SearchBudget budget(*con.context, 10000);
	NativeBindingCursor cursor(memo, memo.GetRepresentativeExpressionId(root), pattern, budget);
	MemoBinding binding;
	set<vector<idx_t>> combinations;
	for (;;) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto result = cursor.Next(binding);
		if (result == MemoBindingResult::EXHAUSTED) {
			break;
		}
		if (result == MemoBindingResult::BUDGET_EXHAUSTED) {
			REQUIRE(scope.IsSearchStopped());
			REQUIRE(budget.GetConsumedWork() < 10000);
			continue;
		}
		REQUIRE(binding.children.size() == width);
		CHECK_FALSE(binding.children.front().expression.IsValid());
		CHECK(binding.children.back().children.at(0).expression.IsValid());
		vector<idx_t> slots;
		for (idx_t i = 1; i + 1 < width; i++) {
			const auto &input = binding.children.at(i);
			CHECK(memo.ResolveGroup(input.group) == memo.ResolveGroup(repeated));
			slots.push_back(input.expression.index);
		}
		REQUIRE(combinations.insert(std::move(slots)).second);
	}
	CHECK(combinations.size() == (width > 4 ? 0 : idx_t(1) << (width - 2)));
	REQUIRE_THROWS(MemoPattern::CreateVariadicPattern(LogicalOperatorType::LOGICAL_UNION, {leaf}, 1, 0));
	REQUIRE_THROWS(MemoPattern::CreateVariadicPattern(LogicalOperatorType::LOGICAL_UNION, {leaf, leaf}, 1, 0));
	REQUIRE_THROWS(MemoPattern::CreateVariadicPattern(LogicalOperatorType::LOGICAL_UNION, {leaf}, 0, 3, 2));
}

TEST_CASE("CBO physical rules receive concrete bindings once across work slices",
          "[cbo][cbo_binding_cursor][cbo_physical_bindings]") {
	const idx_t stop = GENERATE(0, 1, 2, 3, 4);
	const bool sliced = GENERATE(false, true);
	CAPTURE(stop, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(3, 9)));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto groups = memo.GetChildGroups(source);
	auto left = memo.GetRepresentativeExpressionId(groups[0]);
	auto right = memo.GetRepresentativeExpressionId(groups[1]);
	auto append = [&](GroupId group, idx_t table, int32_t value) {
		auto other = memo.InsertLogicalPlan(RuleConstant(table, value));
		auto expression = memo.GetRepresentativeExpressionId(other);
		memo.MergeGroups(group, other);
		return expression;
	};
	auto l2 = append(groups[0], 2, 7);
	auto r2 = append(groups[1], 4, 9);
	auto r3 = append(groups[1], 5, 9);
	NativeRuleRegistry registry;
	auto projection = MemoPattern::CreateOperatorPattern(LogicalProjection::TYPE, {MemoPattern::CreateGroupPattern()});
	vector<pair<GroupExpressionId, GroupExpressionId>> visits, generated;
	for (auto rule : DefaultImplementationRules().Implementations()) {
		if (rule.name != "CrossToProduct") {
			continue;
		}
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalCrossProduct::TYPE, {projection, projection});
		rule.legal_binding = [&](const Memo &, const MemoBinding &binding) {
			visits.emplace_back(binding.children.at(0).expression, binding.children.at(1).expression);
			return stop >= 3 || visits.size() != 1;
		};
		if (stop == 3) {
			for (idx_t i = 0; i < 12; ++i) {
				rule.additional_families.emplace_back(2000 + i);
			}
		}
		rule.generate = [&, build = rule.generate](const Memo &owner, const MemoBinding &binding, idx_t position) {
			generated.emplace_back(binding.children.at(0).expression, binding.children.at(1).expression);
			if (stop == 4 && visits.size() == 1) {
				return cbo::ImplementationResult {};
			}
			auto item = build(owner, binding, position);
			if (stop == 3) {
				REQUIRE(position < 3);
				const auto id = 2000 + 2 * (visits.size() - 1) + (position == 1 ? 1 : 0);
				item.value->physical.op = make_shared_ptr<cbo::PhysicalCrossProduct>(
				    PhysicalOperatorId(id), owner.GetLogicalExpressionIdentity(source),
				    owner.GetOperatorSnapshotOwner(source));
				item.more = position < 2;
			}
			return item;
		};
		rule.binding_policy.apply_once = stop == 1;
		if (stop == 2) {
			rule.binding_policy.continue_after_output = [](const MemoBinding &, const cbo::BindingSummary &summary) {
				CHECK(summary.visited == summary.applications + 1);
				CHECK(summary.results == summary.applications);
				return summary.results < 2;
			};
		}
		if (stop == 4) {
			rule.binding_policy.continue_after_output = [](const MemoBinding &, const cbo::BindingSummary &summary) {
				CHECK(summary.applications == 2);
				CHECK(summary.results == 1);
				return false;
			};
		}
		registry.RegisterImplementation(std::move(rule));
	}
	registry.Freeze();
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	CollectedTemplates cursor;
	bool done = false;
	for (idx_t i = 0; i < 256 && !done; ++i) {
		SearchBudget::WorkScope slice(budget, sliced ? 1 : 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		done = AppendTemplatesForTest(provider, source, budget, cursor);
		REQUIRE(slice.IsSearchStopped() == !done);
	}
	REQUIRE(done);
	vector<pair<GroupExpressionId, GroupExpressionId>> expected {{left, right}, {left, r2}, {left, r3},
	                                                             {l2, right},   {l2, r2},   {l2, r3}};
	if (stop == 4) {
		expected.resize(2);
	} else if (stop && stop < 3) {
		expected.resize(stop + 1);
	}
	CHECK(visits == expected);
	if (stop == 3) {
		REQUIRE(cursor.expressions.size() == 18);
		REQUIRE(generated.size() == 18);
		for (idx_t i = 0; i < 18; ++i) {
			CHECK(generated[i] == expected[i / 3]);
			auto &entry = cursor.expressions[i];
			CHECK(entry.physical.implementation.index == 2000 + 2 * (i / 3) + (i % 3 == 1 ? 1 : 0));
			REQUIRE(memo.InsertPhysicalExpression(entry.physical, entry.children));
		}
		CHECK(memo.GetGroupExpressions(root).size() == 13);
	} else if (stop == 4) {
		CHECK(generated == expected);
		CHECK(cursor.expressions.size() == 1);
	} else {
		expected.erase(expected.begin());
		CHECK(generated == expected);
		CHECK(cursor.expressions.size() == expected.size());
	}
	con.Rollback();
}

TEST_CASE("CBO empty child bindings stop the product independently of sibling fanout", "[cbo][cbo_binding_cursor]") {
	const bool sliced = GENERATE(false, true);
	CAPTURE(sliced);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(2, 9)));
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	auto filter =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, filter});
	auto measure = [&]() {
		SearchBudget budget(*con.context, 1000);
		NativeBindingCursor cursor(memo, root, pattern, budget);
		MemoBinding binding;
		for (idx_t attempt = 0; attempt < 100; attempt++) {
			SearchBudget::WorkScope scope(budget, sliced ? 1 : 1000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto result = cursor.Next(binding);
			if (result == MemoBindingResult::EXHAUSTED) {
				return budget.GetConsumedWork(SearchWork::MATCH);
			}
			REQUIRE(result == MemoBindingResult::BUDGET_EXHAUSTED);
			REQUIRE(scope.IsSearchStopped());
		}
		FAIL("Binding cursor did not finish");
		return idx_t(0);
	};
	auto work = measure();
	REQUIRE(work > 0);
	for (idx_t i = 3; i <= 9; i++) {
		memo.MergeGroups(left, memo.InsertLogicalPlan(RuleConstant(i, 7)));
	}
	CHECK(measure() == work);
}

TEST_CASE("CBO binding cursor resumes the child Cartesian product across physical insertion",
          "[cbo][cbo_binding_cursor]") {
	const bool sliced = GENERATE(false, true);
	CAPTURE(sliced);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto l1 = memo.GetRepresentativeExpressionId(left);
	auto left_other = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto l2 = memo.GetRepresentativeExpressionId(left_other);
	memo.MergeGroups(left, left_other);
	auto right = memo.InsertLogicalPlan(RuleConstant(3, 9));
	auto r1 = memo.GetRepresentativeExpressionId(right);
	auto right_other = memo.InsertLogicalPlan(RuleConstant(4, 9));
	auto r2 = memo.GetRepresentativeExpressionId(right_other);
	memo.MergeGroups(right, right_other);
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(3, 9)));
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	auto pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	SearchBudget budget(*con.context, 1000);
	NativeBindingCursor cursor(memo, root, pattern, budget);
	const vector<pair<GroupExpressionId, GroupExpressionId>> expected {{l1, r1}, {l1, r2}, {l2, r1}, {l2, r2}};
	MemoBinding binding;
	auto next = [&]() {
		if (!sliced) {
			return cursor.Next(binding);
		}
		for (idx_t attempt = 0; attempt < 100; attempt++) {
			SearchBudget::WorkScope scope(budget, 2, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto result = cursor.Next(binding);
			if (result != MemoBindingResult::BUDGET_EXHAUSTED) {
				return result;
			}
			REQUIRE(scope.IsSearchStopped());
		}
		return MemoBindingResult::BUDGET_EXHAUSTED;
	};
	for (idx_t i = 0; i < expected.size(); i++) {
		REQUIRE(next() == MemoBindingResult::MATCHED);
		REQUIRE(binding.children.size() == 2);
		REQUIRE(binding.children[0].expression == expected[i].first);
		REQUIRE(binding.children[1].expression == expected[i].second);
		if (i == 0) {
			PhysicalExpressionDescriptor physical;
			physical.origin = binding.expression;
			physical.implementation = PhysicalOperatorId(1);
			physical.op = make_shared_ptr<TestPhysicalOperator>(physical.implementation);
			REQUIRE(memo.InsertPhysicalExpression(physical, memo.GetChildGroups(binding.expression)));
		}
	}
	REQUIRE(next() == MemoBindingResult::EXHAUSTED);
	auto used = budget.GetConsumedWork();
	REQUIRE(cursor.Next(binding) == MemoBindingResult::EXHAUSTED);
	REQUIRE(budget.GetConsumedWork() == used);
	REQUIRE(binding.children.at(1).OutputMapping(memo).IsIdentity());
	auto append = [&](idx_t table) {
		auto extra = memo.InsertLogicalPlan(RuleConstant(table, 9));
		auto expression = memo.GetRepresentativeExpressionId(extra);
		memo.MergeGroups(right, extra);
		return expression;
	};
	auto r3 = append(5);
	REQUIRE_THROWS(binding.children.at(1).OutputMapping(memo));
	REQUIRE_THROWS(cursor.Next(binding));
	vector<GroupExpressionId> rights {r1, r2, r3};
	auto verify_product = [&]() {
		NativeBindingCursor fresh(memo, root, pattern, budget);
		for (auto lhs : {l1, l2}) {
			for (auto rhs : rights) {
				REQUIRE(fresh.Next(binding) == MemoBindingResult::MATCHED);
				REQUIRE(binding.children.at(0).expression == lhs);
				REQUIRE(binding.children.at(1).expression == rhs);
				REQUIRE(binding.children.at(1).OutputMapping(memo).IsIdentity());
			}
		}
		REQUIRE(fresh.Next(binding) == MemoBindingResult::EXHAUSTED);
	};
	verify_product();
	rights.push_back(append(6));
	verify_product();
}

TEST_CASE("CBO binding cursor resumes matching and materializing wide and deep bindings", "[cbo][cbo_binding_cursor]") {
	const bool wide = GENERATE(false, true);
	CAPTURE(wide);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	const idx_t width = 65;
	unique_ptr<LogicalOperator> plan;
	if (wide) {
		vector<unique_ptr<LogicalOperator>> inputs;
		for (idx_t i = 0; i < width; i++) {
			inputs.push_back(RuleConstant(i + 1, NumericCast<int32_t>(i)));
		}
		plan = make_uniq<LogicalSetOperation>(TableIndex(width + 1), 1, std::move(inputs),
		                                      LogicalOperatorType::LOGICAL_UNION, true);
	} else {
		plan = RuleConstant(1, 7);
		for (idx_t i = 0; i < width; i++) {
			auto filter = make_uniq<LogicalFilter>();
			filter->children.push_back(std::move(plan));
			plan = std::move(filter);
		}
	}
	plan->ResolveOperatorTypes();
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 10000);
	NativeBindingCursor cursor(memo, root, MemoPattern::CreateFilterRegionPattern(), budget);
	MemoBinding binding;
	binding.group = GroupId(10000);
	auto result = MemoBindingResult::BUDGET_EXHAUSTED;
	for (idx_t attempt = 0; attempt < 256 && result == MemoBindingResult::BUDGET_EXHAUSTED; attempt++) {
		SearchBudget::WorkScope scope(budget, 11, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		result = cursor.Next(binding);
		if (result == MemoBindingResult::BUDGET_EXHAUSTED) {
			REQUIRE(scope.IsSearchStopped());
			REQUIRE(binding.group == GroupId(10000));
		}
	}
	REQUIRE(result == MemoBindingResult::MATCHED);
	REQUIRE(binding.group == root);
	// Each node needs frame initialization, one candidate match and one output visit.
	const idx_t nodes = wide ? 1 + 2 * width : width + 2;
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) <= 3 * nodes);
	if (wide) {
		REQUIRE(binding.children.size() == width);
		const auto &inputs = memo.GetChildGroups(binding.expression);
		REQUIRE(inputs.size() == binding.children.size());
		for (idx_t i = 0; i < inputs.size(); i++) {
			CHECK(binding.children[i].group == inputs[i]);
			CHECK(binding.children[i].expression == memo.GetRepresentativeExpressionId(inputs[i]));
		}
	} else {
		const auto *current = &binding;
		for (idx_t i = 0; i < width; i++) {
			REQUIRE(current->children.size() == 1);
			current = &current->children.front();
		}
		CHECK(memo.GetOperatorSnapshot(current->expression).GetOperator().type ==
		      LogicalOperatorType::LOGICAL_PROJECTION);
	}
	REQUIRE(cursor.Next(binding) == MemoBindingResult::EXHAUSTED);
}

TEST_CASE("CBO exploration jobs resume a partially matched rule", "[cbo][cbo_exploration_jobs][cbo_rule_resume]") {
	const auto scenario = GENERATE(0, 1, 2, 3, 4, 5);
	const bool reject_resume = scenario == 5;
	const bool late = scenario == 1;
	const bool change_revision = scenario == 2;
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 9));
	const auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(2, 9)));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	const auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                           {MemoPattern::CreateGroupPattern()});
	vector<pair<GroupExpressionId, GroupExpressionId>> expected;
	vector<pair<GroupExpressionId, GroupExpressionId>> observed;
	NativeRuleDefinition rule;
	rule.name = "resumable_cartesian_match";
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	bool interrupted = false;
	if (scenario == 3 || scenario == 4) {
		rule.promise = [&](GroupExpressionId, NativeRuleContext &context) {
			if (!interrupted && !observed.empty()) {
				interrupted = true;
				while (context.budget.TryConsumeWork(SearchWork::MATCH)) {
				}
				return scenario == 4;
			}
			return true;
		};
	}
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		return !reject_resume || !interrupted ||
		       make_pair(binding.children[0].expression, binding.children[1].expression) != expected.at(1);
	};
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		for (idx_t i = 0; i < 7; i++) {
			if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
				return;
			}
		}
		REQUIRE(binding.expression == expression);
		auto pair = make_pair(binding.children[0].expression, binding.children[1].expression);
		if (reject_resume && !interrupted && pair == expected.at(1)) {
			interrupted = true;
			while (context.budget.TryConsumeWork(SearchWork::GENERATE)) {
			}
			emit.Suspend([](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
				FAIL("A rejected binding passed its suspended generator to a different binding");
			});
			return;
		}
		if (!expected.empty() && pair == expected.front()) {
			auto copy = memo.CopyRepresentativePlan(root);
			copy->ResolveOperatorTypes();
			auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(copy)).snapshot;
			if (!emit.EmitCandidate(std::move(snapshot), memo.GetChildGroups(expression))) {
				return;
			}
		}
		observed.push_back(pair);
	};
	NativeRuleRegistry registry;
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 30000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (late) {
		REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
		REQUIRE(observed.size() == 1);
	}
	for (idx_t i = 0; i < 8; i++) {
		memo.MergeGroups(left, memo.InsertLogicalPlan(RuleConstant(3 + i, 7)));
		memo.MergeGroups(right, memo.InsertLogicalPlan(RuleConstant(11 + i, 9)));
	}
	for (auto lhs : memo.GetLogicalGroupExpressions(left)) {
		for (auto rhs : memo.GetLogicalGroupExpressions(right)) {
			expected.emplace_back(lhs, rhs);
		}
	}
	if (late) {
		REQUIRE(expected.front() == observed.front());
		expected.erase(expected.begin());
		observed.clear();
	}
	const idx_t slice = 48;
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stopped = 0;
	bool inserted = false;
	for (idx_t i = 0; i < 128 && result != SchedulerResult::COMPLETED; i++) {
		SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		result = search.Explore(root);
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (result == SchedulerResult::BUDGET_EXHAUSTED) {
			REQUIRE(scope.IsSearchStopped());
			stopped++;
			if (change_revision && !inserted && !observed.empty()) {
				REQUIRE(observed.front() == expected.front());
				REQUIRE(search.GetCandidateRecords().empty());
				REQUIRE(memo.InsertLogicalPlan(RuleConstant(100, 99)) != root);
				observed.clear();
				inserted = true;
			}
		}
	}
	REQUIRE(inserted == change_revision);
	REQUIRE(interrupted == (scenario >= 3));
	REQUIRE(stopped > 1);
	REQUIRE(result == SchedulerResult::COMPLETED);
	if (reject_resume) {
		expected.erase(expected.begin() + 1);
	}
	CHECK(observed == expected);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	CHECK(search.GetCandidateRecords().front().insertion.expression == expression);
	CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
}

TEST_CASE("CBO history-only publication resumes without matching completed bindings again",
          "[cbo][cbo_exploration_jobs][cbo_rule_publish][cbo_history_publish]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(2, 9)));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(source);
	constexpr idx_t width = 12;
	for (idx_t i = 1; i < width; i++) {
		memo.MergeGroups(children[0], memo.InsertLogicalPlan(RuleConstant(2 * i + 1, 7)));
		memo.MergeGroups(children[1], memo.InsertLogicalPlan(RuleConstant(2 * i + 2, 9)));
	}
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("history_only_publication");
	auto projection = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.binding_limit = width * width;
	idx_t calls = 0;
	idx_t last = 0;
	idx_t context_before_publication = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		calls++;
		last = context.budget.GetConsumedWork();
		context_before_publication = context.budget.GetConsumedWork(SearchWork::CONTEXT);
		return false;
	};
	auto id = registry.RegisterRule(std::move(rule));
	idx_t publication_start = 0;
	idx_t match_work = 0;
	for (bool sliced : {false, true}) {
		calls = 0;
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		jobs.Prepare();
		vector<SearchEvent> events;
		SearchScheduler scheduler(budget, 100000, events);
		jobs.ScheduleExploration(scheduler, root);
		if (sliced) {
			SearchBudget::WorkScope stage(budget, publication_start + 1,
			                              SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
			REQUIRE(stage.IsSearchStopped());
			REQUIRE(calls == width * width);
			CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) == context_before_publication + 1);
			CHECK(budget.GetConsumedWork(SearchWork::MATCH) == match_work);
		}
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		REQUIRE(calls == width * width);
		if (!sliced) {
			publication_start = last;
			match_work = budget.GetConsumedWork(SearchWork::MATCH);
		}
		CHECK(budget.GetConsumedWork(SearchWork::MATCH) == match_work);
		CHECK(search.GetCandidateRecords().empty());
		vector<idx_t> states;
		for (auto &event : events) {
			if (event.key.type == SearchTaskType::TRANSFORM && event.key.object == source.index &&
			    event.type == SearchEventType::STATE) {
				states.push_back(event.state);
			}
		}
		REQUIRE(states.size() == (sliced ? 2 : 1));
		if (sliced) {
			CHECK(states.front() == static_cast<idx_t>(NativeRuleResult::BUDGET_EXHAUSTED));
		}
		CHECK(states.back() == static_cast<idx_t>(NativeRuleResult::BINDING_LIMIT));
		REQUIRE(search.ApplyRule(source, id) == NativeRuleResult::BINDING_LIMIT);
		CHECK(calls == width * width);
	}
}

TEST_CASE("CBO staged history survives interleaved normalization after its candidate merges groups",
          "[cbo][cbo_history_publish][cbo_history_normalization]") {
	const bool partial = GENERATE(false, true);
	CAPTURE(partial);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto product = [](idx_t table) {
		return make_uniq<LogicalCrossProduct>(RuleConstant(table, 7), RuleConstant(table + 1, 9));
	};
	auto parent = [&](idx_t table) {
		auto node = RuleConstant(100, 42);
		node->children[0] = product(table);
		node->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto left = parent(1);
	auto right = parent(50);
	auto root = memo.GetChildGroups(memo.GetRepresentativeExpressionId(left))[0];
	auto other = memo.GetChildGroups(memo.GetRepresentativeExpressionId(right))[0];
	auto source = memo.GetRepresentativeExpressionId(root);
	auto alternate = memo.GetRepresentativeExpressionId(other);
	auto children = memo.GetChildGroups(source);
	constexpr idx_t width = 12;
	for (idx_t i = 1; i < width; i++) {
		memo.MergeGroups(children[0], memo.InsertLogicalPlan(RuleConstant(2 * i + 1, 7)));
		memo.MergeGroups(children[1], memo.InsertLogicalPlan(RuleConstant(2 * i + 2, 9)));
	}
	auto probe = memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(RuleConstant(101, 7)));
	auto sibling = product(102);
	sibling->ResolveOperatorTypes();
	auto sibling_id = memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(sibling)));
	// Make the sibling a survivor so a new binding must inspect the interrupted publication.
	auto copy = product(102);
	copy->children[0] = RuleConstant(104, 7);
	copy->ResolveOperatorTypes();
	auto retired = memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(copy)));
	memo.MergeGroups(memo.GetChildGroups(sibling_id)[0], memo.GetChildGroups(retired)[0]);
	REQUIRE(memo.ResolveExpression(retired) == sibling_id);
	NativeRuleRegistry registry;
	auto observer = RegistryConstantRule("interleaved_probe");
	observer.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	observer.promise = [&](GroupExpressionId expression, NativeRuleContext &) {
		return expression == probe;
	};
	observer.legal = [](const MemoBinding &, NativeRuleContext &) {
		return false;
	};
	auto probe_id = registry.RegisterRule(std::move(observer));
	auto rule = RegistryConstantRule("interleaved_merge");
	auto projection = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.binding_limit = width * width;
	rule.promise = [&](GroupExpressionId expression, NativeRuleContext &) {
		return expression == source || expression == sibling_id;
	};
	idx_t calls = 0;
	idx_t sibling_calls = 0;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		if (binding.expression == sibling_id) {
			sibling_calls++;
			return false;
		}
		return ++calls == width * width;
	};
	rule.generate = [&](const MemoBinding &, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto node = product(50);
		node->ResolveOperatorTypes();
		REQUIRE(emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot,
		                           memo.GetChildGroups(alternate)));
		while (context.budget.GetRemainingWork() > 2) {
			REQUIRE(context.budget.TryConsumeWork(SearchWork::GENERATE));
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, events);
	jobs.ScheduleExploration(scheduler, root);
	auto version = memo.GetNormalizationVersion();
	{
		SearchBudget::WorkScope stage(budget, 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		REQUIRE(calls == width * width);
		REQUIRE(search.GetCandidateRecords().size() == 1);
		REQUIRE(memo.ResolveGroup(left) == memo.ResolveGroup(right));
		REQUIRE(memo.GetNormalizationVersion() != version);
	}
	{
		SearchBudget::WorkScope stage(budget, partial ? 16 : 2000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(search.ApplyRule(probe, probe_id) == NativeRuleResult::COMPLETED);
	}
	{
		SearchBudget::WorkScope stage(budget, partial ? 16 : 2000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(search.ApplyRule(sibling_id, id) ==
		        (partial ? NativeRuleResult::BUDGET_EXHAUSTED : NativeRuleResult::COMPLETED));
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(search.ApplyRule(probe, probe_id) == NativeRuleResult::COMPLETED);
	REQUIRE(search.ApplyRule(sibling_id, id) == NativeRuleResult::COMPLETED);
	CHECK(sibling_calls == 2);
	REQUIRE(search.ApplyRule(source, id) == NativeRuleResult::BINDING_LIMIT);
	CHECK(calls == width * width);
	CHECK(search.GetCandidateRecords().size() == 1);
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == 1);
}

TEST_CASE("CBO retains native binding check state only when the check suspends",
          "[cbo][cbo_exploration_jobs][cbo_binding_check]") {
	const bool pause = GENERATE(false, true);
	const bool allowed = GENERATE(false, true);
	CAPTURE(pause, allowed);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	NativeRuleRegistry registry;
	SearchBudget budget(*con.context, 100);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	NativeRuleContext context(optimizer, memo, budget, search);
	NativeRuleContext::LegalityCheck resume;
	context.resume_legal = resume;
	auto state = make_shared_ptr<idx_t>(0);
	{
		SearchBudget::WorkScope stage(budget, pause ? 1 : 2, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto legal = CheckNativeBinding(context, [state, allowed](NativeRuleContext &ctx) {
			while (*state < 2) {
				if (!ctx.budget.TryConsumeWork(SearchWork::MATCH)) {
					return false;
				}
				++*state;
			}
			return allowed;
		});
		CHECK(legal == (!pause && allowed));
		CHECK(stage.IsSearchStopped() == pause);
	}
	CHECK(*state == (pause ? 1 : 2));
	CHECK(state.use_count() == (pause ? 2 : 1));
	if (pause || allowed) {
		REQUIRE(resume);
		CHECK(resume(context) == allowed);
	} else {
		CHECK_FALSE(resume);
	}
	CHECK(*state == 2);
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) == 2);
}

TEST_CASE("CBO rule publication resumes a multi-node candidate", "[cbo][cbo_exploration_jobs][cbo_rule_publish]") {
	const bool late = GENERATE(false, true);
	const auto change = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12);
	const bool revoke_added = change == 12;
	const bool publish_added = change == 10 || change == 11;
	const bool shared_plan = change == 11;
	const bool grow_child = change == 9 || publish_added || revoke_added;
	const bool short_generation = change == 5;
	const bool merge = change == 3 || change == 4;
	const bool retry = change == 1 || change == 3 || change == 8 || grow_child;
	const bool withdraw = change == 2 || change == 4;
	CAPTURE(late, change);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto input = RuleConstant(2, 7);
	auto plan = RuleConstant(1, 42);
	plan->children[0] = std::move(input);
	plan->ResolveOperatorTypes();
	const auto target = merge ? memo.InsertLogicalPlan(RuleConstant(500, 42)) : GroupId();
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto source = memo.GetRepresentativeExpressionId(root);
	const auto child = memo.GetChildGroups(source)[0];
	const auto initial_member = memo.GetRepresentativeExpressionId(child);
	const idx_t plan_nodes = 64;
	idx_t generations = 0;
	idx_t attempts = 0;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("resumable_candidate_publication");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	if (change == 6 || change == 8) {
		rule.work_limit = 512;
	} else if (change == 7) {
		rule.binding_limit = late ? 2 : 1;
	}
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {projection});
	bool revised = false;
	GroupExpressionId added_member;
	idx_t added_visits = 0;
	idx_t resumed_checks = 0;
	idx_t rechecks = 0;
	if (withdraw) {
		rule.promise = [&](GroupExpressionId expression, NativeRuleContext &) {
			if (revised && expression == source) {
				rechecks++;
				return false;
			}
			return true;
		};
	}
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		if (grow_child && revised && binding.expression == source && binding.children[0].expression == added_member) {
			added_visits++;
			if (revoke_added) {
				return added_visits == 1;
			}
			if (publish_added && context.resume_legal) {
				const auto revision = memo.GetRevision();
				*context.resume_legal = [&, revision](NativeRuleContext &ctx) {
					REQUIRE(ctx.memo.GetRevision() == revision);
					resumed_checks++;
					return true;
				};
			}
			return publish_added;
		}
		return binding.expression == source && (!late || binding.children[0].expression != initial_member);
	};
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		attempts++;
		const bool added = publish_added && revised && binding.children[0].expression == added_member;
		const idx_t offset = added && !shared_plan ? 200 : revised ? 100 : 0;
		auto first = RuleConstant(3, 42);
		first->children[0] = memo.CopyRepresentativePlan(child);
		first->ResolveOperatorTypes();
		if (!emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(first)).snapshot, {child})) {
			return;
		}
		NativeCandidatePlan candidate;
		auto previous = NativeCandidateInput::ExistingGroup(child);
		for (idx_t i = 0; i < plan_nodes; i++) {
			auto node = RuleConstant(10 + i + offset, i + 1 == plan_nodes ? 42 : 7);
			node->children[0] = i ? RuleConstant(9 + i + offset, 7) : memo.CopyRepresentativePlan(child);
			node->ResolveOperatorTypes();
			previous = NativeCandidateInput::NewExpression(
			    candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot, {previous}));
		}
		if (!emit.EmitPlanCandidate(std::move(candidate))) {
			return;
		}
		generations++;
		while (!short_generation && context.budget.GetRemainingWork() > 10) {
			REQUIRE(context.budget.TryConsumeWork(SearchWork::GENERATE));
		}
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 30000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (late) {
		REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
		REQUIRE(generations == 0);
		memo.MergeGroups(child, memo.InsertLogicalPlan(RuleConstant(4, 7)));
	}
	const auto start_count = memo.GetExpressionCount();
	bool observed_prefix = false;
	bool paused_generation = false;
	idx_t extra = 0;
	idx_t discarded_work = 0;
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 100 && result != SchedulerResult::COMPLETED; i++) {
		const bool generating = generations == 0 || (retry && generations == 1);
		const idx_t slice = generating && !short_generation ? 256 : 48;
		SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		result = search.Explore(root);
		REQUIRE(budget.GetConsumedWork() - before <= slice);
		if (short_generation && attempts && budget.GetConsumedWork(SearchWork::GENERATE) < plan_nodes + 2) {
			paused_generation = true;
			REQUIRE(search.GetCandidateRecords().empty());
			REQUIRE(memo.GetExpressionCount() == start_count);
			REQUIRE(budget.GetConsumedWork(SearchWork::INSERT) == 0);
		}
		if (result == SchedulerResult::BUDGET_EXHAUSTED && search.GetCandidateRecords().size() == 1) {
			observed_prefix = true;
			CHECK(memo.GetExpressionCount() == start_count + 1 + extra);
			if ((retry || withdraw) && !revised) {
				const auto revision = memo.GetRevision();
				discarded_work = budget.GetConsumedWork(SearchWork::INSERT);
				REQUIRE(discarded_work > 1);
				REQUIRE(discarded_work < plan_nodes + 1);
				if (merge) {
					memo.MergeGroups(target, root);
					REQUIRE(memo.ResolveGroup(root) == target);
				} else if (grow_child) {
					const auto added = memo.InsertLogicalPlan(RuleConstant(501, 7));
					added_member = memo.GetRepresentativeExpressionId(added);
					memo.MergeGroups(child, added);
				} else {
					REQUIRE(memo.InsertLogicalPlan(RuleConstant(500, 99)) != root);
				}
				REQUIRE(memo.GetRevision() != revision);
				extra = memo.GetExpressionCount() - start_count - 1;
				revised = true;
			}
		}
	}
	if (short_generation) {
		REQUIRE(paused_generation);
		CHECK(attempts == 1);
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) == plan_nodes + 2);
	}
	REQUIRE(observed_prefix);
	CHECK(added_visits == (revoke_added ? 2 : grow_child ? 1 : 0));
	CHECK(resumed_checks == (publish_added ? 1 : 0));
	REQUIRE(result == SchedulerResult::COMPLETED);
	const idx_t published = withdraw ? 0 : publish_added ? 2 : 1;
	const idx_t prefix = retry || withdraw ? 1 : 0;
	CHECK(generations == published + prefix);
	const auto &records = search.GetCandidateRecords();
	REQUIRE(records.size() == prefix + published * 2);
	for (const auto &record : records) {
		CHECK(record.source == source);
		CHECK(memo.ResolveGroup(record.target) == memo.ResolveGroup(root));
		CHECK(memo.ResolveGroup(memo.GetExpressionGroup(record.insertion.expression)) == memo.ResolveGroup(root));
	}
	if (withdraw) {
		CHECK(rechecks > 0);
	} else {
		for (idx_t i = 0; i < published; i++) {
			CHECK(records[0].insertion.expression == records[prefix + 2 * i].insertion.expression);
			const auto &op = memo.GetOperatorSnapshot(records[prefix + 2 * i + 1].insertion.expression).GetOperator();
			const idx_t expected_offset = !retry ? 0 : i == 0 || shared_plan ? 100 : 200;
			CHECK(op.Cast<LogicalProjection>().table_index.index == 9 + plan_nodes + expected_offset);
		}
		if (publish_added) {
			CHECK((records[2].insertion.expression == records[4].insertion.expression) == shared_plan);
		}
	}
	const idx_t distinct_plans = shared_plan ? 1 : published;
	CHECK(memo.GetExpressionCount() == start_count + extra + 1 + distinct_plans * plan_nodes);
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == discarded_work + published * (1 + plan_nodes));
	CHECK(search.GetMemoSearch().GetState(memo.ResolveGroup(root)) == MemoState::EXPLORED);
}

TEST_CASE("CBO paused publication reports the original rule limit to the transformation job",
          "[cbo][cbo_exploration_jobs][cbo_rule_publish]") {
	const bool work = GENERATE(false, true);
	const bool trace = GENERATE(false, true);
	CAPTURE(work, trace);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("bounded_publication_result");
	if (work) {
		rule.work_limit = 96;
	} else {
		rule.binding_limit = 1;
	}
	idx_t emitted = 0;
	rule.promise = [&](GroupExpressionId expression, NativeRuleContext &) {
		return expression == source && !emitted;
	};
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &emit) {
		for (; emitted < 96; emitted++) {
			if (!emit.EmitCandidate(RuleConstantSnapshot(2, 42), memo.GetChildGroups(source))) {
				return;
			}
		}
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, nullptr,
	                        trace ? NativeRuleHistory::KEEP : NativeRuleHistory::DISCARD);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, events);
	jobs.ScheduleExploration(scheduler, root);
	{
		SearchBudget::WorkScope slice(budget, 144, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		REQUIRE(search.GetCandidateRecords().empty() == !trace);
		REQUIRE(budget.GetConsumedWork(SearchWork::INSERT) > 0);
		REQUIRE(budget.GetConsumedWork(SearchWork::INSERT) < emitted);
		REQUIRE(search.GetCandidateRecords().size() < emitted);
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(search.GetCandidateRecords().size() == (trace ? emitted : 0));
	CHECK(search.GetRuleTriggers().empty() == !trace);
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == emitted);
	vector<idx_t> states;
	for (auto &event : events) {
		if (event.key.type == SearchTaskType::TRANSFORM && event.key.object == source.index &&
		    event.type == SearchEventType::STATE) {
			states.push_back(event.state);
		}
	}
	REQUIRE(states.size() >= 2);
	CHECK(states[0] == static_cast<idx_t>(NativeRuleResult::BUDGET_EXHAUSTED));
	CHECK(states[1] == static_cast<idx_t>(work ? NativeRuleResult::WORK_LIMIT : NativeRuleResult::BINDING_LIMIT));
}

TEST_CASE("CBO unfinished plan generation respects hard limits and promise withdrawal",
          "[cbo][cbo_exploration_jobs][cbo_rule_publish][cbo_rule_work_limit]") {
	const auto mode = GENERATE(0, 1, 2);
	const bool rule_limit = mode == 0;
	const bool query_limit = mode == 1;
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	const auto source = memo.GetRepresentativeExpressionId(root);
	const auto count = memo.GetExpressionCount();
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("bounded_plan_generation");
	if (rule_limit) {
		rule.work_limit = 32;
	}
	bool allowed = true;
	idx_t rejected = 0;
	rule.promise = [&](GroupExpressionId, NativeRuleContext &) {
		rejected += !allowed;
		return allowed;
	};
	idx_t attempts = 0;
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &emit) {
		attempts++;
		NativeCandidatePlan plan;
		auto input = NativeCandidateInput::ExistingGroup(memo.GetChildGroups(source)[0]);
		for (idx_t i = 0; i < 128; i++) {
			auto node = RuleConstant(10 + i, 42);
			if (i) {
				node->children[0] = RuleConstant(9 + i, 42);
				node->ResolveOperatorTypes();
			}
			input = NativeCandidateInput::NewExpression(
			    plan.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot, {input}));
		}
		emit.EmitPlanCandidate(std::move(plan));
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, query_limit ? 96 : 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (rule_limit) {
		CHECK(search.ApplyRule(source, id) == NativeRuleResult::WORK_LIMIT);
		REQUIRE(search.GetRuleTriggers().size() == 1);
		CHECK_FALSE(search.GetRuleTriggers()[0].completed);
		CHECK_FALSE(budget.IsExhausted());
	} else {
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 8 && result != SchedulerResult::COMPLETED && !budget.IsExhausted(); i++) {
			SearchBudget::WorkScope scope(budget, 48, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = search.Explore(root);
			if (!query_limit && attempts) {
				allowed = false;
			}
			CHECK(search.GetRuleTriggers().empty());
		}
		if (query_limit) {
			CHECK(result == SchedulerResult::BUDGET_EXHAUSTED);
			CHECK(budget.GetConsumedWork() == 96);
			CHECK(budget.IsExhausted());
		} else {
			CHECK(result == SchedulerResult::COMPLETED);
			CHECK(rejected > 0);
		}
	}
	CHECK(attempts == 1);
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == 0);
	CHECK(search.GetCandidateRecords().empty());
	CHECK(memo.GetExpressionCount() == count);
}

TEST_CASE("CBO rule binding keys resume their input reads", "[cbo][cbo_exploration_jobs][cbo_binding_key_resume]") {
	const auto dependency =
	    GENERATE(NativeRuleDependency::BINDING_LAYOUTS, NativeRuleDependency::BINDING_REGION,
	             NativeRuleDependency::BINDING_FILTER_PROPERTIES, NativeRuleDependency::BINDING_STATISTICS);
	CAPTURE(dependency);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const idx_t width = 65;
	vector<unique_ptr<LogicalOperator>> plans;
	vector<MemoPattern> patterns;
	for (idx_t i = 0; i < width; i++) {
		plans.push_back(RuleConstant(i + 1, NumericCast<int32_t>(i)));
		patterns.push_back(MemoPattern::CreateGroupPattern());
	}
	auto plan = make_uniq<LogicalSetOperation>(TableIndex(width + 1), 1, std::move(plans),
	                                           LogicalOperatorType::LOGICAL_UNION, true);
	plan->ResolveOperatorTypes();
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	const auto inputs = memo.GetChildGroups(expression);

	NativeRuleDefinition rule;
	rule.name = "wide_binding_dependencies";
	rule.dependency = dependency;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_UNION, std::move(patterns));
	idx_t reads = 0;
	if (dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES) {
		rule.filter_inputs = [&](const MemoBinding &, const Memo &) {
			reads++;
			return inputs;
		};
	}
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		REQUIRE(binding.expression == expression);
		REQUIRE(binding.children.size() == inputs.size());
		for (idx_t i = 0; i < inputs.size(); i++) {
			CHECK(binding.children[i].group == inputs[i]);
		}
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	NativeRuleRegistry registry;
	auto rule_id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 20000);
	unique_ptr<NativeStatisticsProvider> statistics;
	if (dependency == NativeRuleDependency::BINDING_STATISTICS) {
		// Isolate the per-binding read sequence from constructing one dependency graph.
		statistics = make_uniq<NativeStatisticsProvider>(*con.context, memo, budget);
		REQUIRE(statistics->GetDependencies(root));
		for (auto input : inputs) {
			REQUIRE(statistics->GetDependencies(input));
		}
	}
	NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, statistics);
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stops = 0;
	for (idx_t i = 0; i < 256 && result == SchedulerResult::BUDGET_EXHAUSTED; i++) {
		SearchBudget::WorkScope scope(budget, 48, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		result = search.Explore(root);
		CHECK(budget.GetConsumedWork() - before <= 48);
		if (result == SchedulerResult::BUDGET_EXHAUSTED) {
			REQUIRE(scope.IsSearchStopped());
			stops++;
		}
	}
	REQUIRE(stops > 1);
	REQUIRE(result == SchedulerResult::COMPLETED);
	CHECK(calls == 1);
	CHECK(reads == (dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES ? 1 : 0));
	CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
	REQUIRE(search.ApplyRule(expression, rule_id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 1);
	con.Rollback();
}

TEST_CASE("CBO filter dependency keys resume two inputs across budget stops",
          "[cbo][cbo_filter_locality][cbo_filter_dependency_resume]") {
	const bool deep = GENERATE(false, true);
	const bool change_input = GENERATE(false, true);
	const auto slice = GENERATE(idx_t(1), idx_t(12));
	CAPTURE(deep, change_input, slice);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const idx_t width = 65;
	auto make_input = [&](idx_t table, int32_t value) {
		if (deep) {
			auto plan = RuleConstant(table, value);
			for (idx_t i = 1; i < width; i++) {
				auto parent = RuleConstant(table + i, value);
				parent->children[0] = std::move(plan);
				parent->ResolveOperatorTypes();
				plan = std::move(parent);
			}
			return memo.InsertLogicalPlan(std::move(plan));
		}
		auto group = memo.InsertLogicalPlan(RuleConstant(table, value));
		for (idx_t i = 1; i < width; i++) {
			memo.MergeGroups(group, memo.InsertLogicalPlan(RuleConstant(table + i, value)));
		}
		REQUIRE(memo.GetLogicalGroupExpressions(group).size() == width);
		return group;
	};
	const auto first = make_input(1, 7);
	const auto second = make_input(100, 9);
	REQUIRE(first != second);
	SearchBudget budget(*con.context, 16000);
	NativeFilterProperties properties(optimizer, memo, budget);
	vector<idx_t> first_key {321};
	vector<idx_t> second_key {321};
	auto read_slice = [&](GroupId group, vector<idx_t> &key) {
		SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		const bool complete = properties.AppendDependencyKey(group, key);
		CHECK(budget.GetConsumedWork() - before <= slice);
		if (!complete) {
			REQUIRE(scope.IsSearchStopped());
			REQUIRE(key == vector<idx_t> {321});
		}
		return complete;
	};
	bool first_complete = false, second_complete = false;
	GroupId new_child;
	for (idx_t attempt = 0; attempt < 512 && (!first_complete || !second_complete); attempt++) {
		if (!first_complete) {
			first_complete = read_slice(first, first_key);
		}
		if (!second_complete) {
			second_complete = read_slice(second, second_key);
		}
		if (change_input && attempt == 1) {
			REQUIRE_FALSE(first_complete);
			new_child = memo.InsertLogicalPlan(RuleConstant(210, 8));
			auto member = RuleConstant(211, 7);
			member->children[0] = memo.CopyRepresentativePlan(new_child);
			member->ResolveOperatorTypes();
			memo.MergeGroups(first, memo.InsertLogicalPlan(std::move(member)));
		}
		if (change_input && (!first_complete || !second_complete)) {
			memo.InsertLogicalPlan(RuleConstant(1000 + attempt, 99));
		}
	}
	REQUIRE(first_complete);
	REQUIRE(second_complete);
	REQUIRE(first_key.size() == 3);
	REQUIRE(second_key.size() == 3);
	CHECK(first_key[1] == first.index);
	CHECK(second_key[1] == second.index);
	if (change_input) {
		REQUIRE(new_child.IsValid());
		const auto before = budget.GetConsumedWork();
		vector<idx_t> child_key;
		REQUIRE(properties.AppendDependencyKey(new_child, child_key));
		CHECK(budget.GetConsumedWork() - before == 1);
	}
	vector<idx_t> cached {321};
	REQUIRE(properties.AppendDependencyKey(first, cached));
	CHECK(cached == first_key);
	memo.MergeGroups(first, memo.InsertLogicalPlan(RuleConstant(200, 7)));
	vector<idx_t> changed {321};
	REQUIRE(properties.AppendDependencyKey(first, changed));
	CHECK(changed != first_key);
	cached = {321};
	REQUIRE(properties.AppendDependencyKey(second, cached));
	CHECK(cached == second_key);
}

TEST_CASE("CBO binding cursor preserves output when its budget is exhausted", "[cbo][cbo_binding_cursor]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 0);
	NativeBindingCursor cursor(memo, root, MemoPattern::CreateGroupPattern(), budget);
	MemoBinding binding;
	binding.group = GroupId(77);
	REQUIRE(cursor.Next(binding) == MemoBindingResult::BUDGET_EXHAUSTED);
	REQUIRE(binding.group == GroupId(77));
	REQUIRE(cursor.Next(binding) == MemoBindingResult::BUDGET_EXHAUSTED);
	REQUIRE(budget.GetConsumedWork() == 0);
}

TEST_CASE("CBO binding cursor rejects logical changes between requests", "[cbo][cbo_binding_cursor]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	SearchBudget budget(*con.context, 100);
	NativeBindingCursor cursor(memo, root, MemoPattern::CreateGroupPattern(), budget);
	MemoBinding binding;
	REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
	memo.InsertLogicalPlan(RuleConstant(2, 7));
	REQUIRE_THROWS_WITH(cursor.Next(binding), Catch::Contains("Memo changed during native rule matching"));
}

TEST_CASE("CBO group expression lists retain order and ownership through merge and rejection",
          "[cbo][cbo_binding_cursor]") {
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto first = memo.GetRepresentativeExpressionId(left);
	PhysicalExpressionDescriptor physical;
	physical.origin = first;
	physical.implementation = PhysicalOperatorId(1);
	physical.op = make_shared_ptr<TestPhysicalOperator>(physical.implementation);
	REQUIRE(memo.InsertPhysicalExpression(physical, memo.GetChildGroups(first)));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto second = memo.GetRepresentativeExpressionId(right);
	memo.MergeGroups(left, right);
	REQUIRE(memo.GetLogicalGroupExpressions(right) == vector<GroupExpressionId> {first, second});
	physical.implementation = PhysicalOperatorId(2);
	physical.op = make_shared_ptr<TestPhysicalOperator>(physical.implementation);
	auto current = memo.InsertPhysicalExpression(physical, memo.GetChildGroups(first));
	REQUIRE(current);
	auto before = memo.GetGroupExpressions(left);
	REQUIRE(before == vector<GroupExpressionId> {first, second, current->expression});
	auto child = memo.GetChildGroups(first)[0];
	REQUIRE_THROWS_WITH(memo.MergeGroups(left, child, {99}), Catch::Contains("output bijection"));
	REQUIRE(memo.GetGroupExpressions(left) == before);
	REQUIRE(memo.GetGroupExpressions(right) == before);
}

TEST_CASE("CBO binding cursor neither prefetches the product nor replays earlier prefixes",
          "[cbo][cbo_binding_cursor]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto first_left = memo.GetRepresentativeExpressionId(left);
	for (idx_t i = 2; i <= 20; i++) {
		memo.MergeGroups(left, memo.InsertLogicalPlan(RuleConstant(i, 7)));
	}
	auto right = memo.InsertLogicalPlan(RuleConstant(101, 9));
	vector<GroupExpressionId> right_heads {memo.GetRepresentativeExpressionId(right)};
	for (idx_t i = 102; i <= 120; i++) {
		auto group = memo.InsertLogicalPlan(RuleConstant(i, 9));
		right_heads.push_back(memo.GetRepresentativeExpressionId(group));
		memo.MergeGroups(right, group);
	}
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(101, 9)));
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	auto pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	SearchBudget budget(*con.context, 45);
	NativeBindingCursor cursor(memo, root, pattern, budget);
	MemoBinding binding;
	for (idx_t i = 0; i < 5; i++) {
		REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
		REQUIRE(binding.children[0].expression == first_left);
		REQUIRE(binding.children[1].expression == right_heads[i]);
	}
	REQUIRE_FALSE(budget.IsExhausted());
}

TEST_CASE("CBO expression origin preserves the first rule and input identity", "[cbo][cbo_origin]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(target);
	auto children = memo.GetChildGroups(source);
	SearchBudget budget(*con.context, 100);
	NativeCandidateSink sink(memo, budget);
	REQUIRE_FALSE(memo.GetExpressionOrigin(source));
	auto first = sink.InsertCandidate(RuleId(3), source, target, RuleConstantSnapshot(2, 42), children);
	REQUIRE(first);
	auto origin = memo.GetExpressionOrigin(first->expression);
	REQUIRE(origin);
	REQUIRE(origin->rule == RuleId(3));
	REQUIRE(origin->source == source);
	REQUIRE_FALSE(origin->intermediate);
	auto repeated = sink.InsertCandidate(RuleId(4), first->expression, target, RuleConstantSnapshot(2, 42), children);
	REQUIRE(repeated);
	REQUIRE(repeated->expression == first->expression);
	REQUIRE(memo.GetExpressionOrigin(repeated->expression)->rule == RuleId(3));
	REQUIRE(memo.GetExpressionOrigin(repeated->expression)->source == source);
	auto input = sink.InsertCandidate(RuleId(5), first->expression, target, RuleConstantSnapshot(1, 42), children);
	REQUIRE(input);
	REQUIRE(input->expression == source);
	REQUIRE_FALSE(memo.GetExpressionOrigin(source));
	REQUIRE(sink.GetCandidateRecords().size() == 3);
	REQUIRE(sink.GetCandidateRecords()[1].rule == RuleId(4));
	REQUIRE(sink.GetCandidateRecords()[1].source == first->expression);
	REQUIRE(sink.GetCandidateRecords()[2].insertion.expression == source);
}

TEST_CASE("CBO plan origin distinguishes intermediate nodes and existing group leaves", "[cbo][cbo_origin]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(target);
	auto existing_child = memo.GetChildGroups(source)[0];
	auto existing_expression = memo.GetRepresentativeExpressionId(existing_child);
	auto plan = RuleConstant(2, 42);
	plan->children[0] = make_uniq<LogicalDummyScan>(TableIndex(99));
	plan->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(plan));
	NativeCandidatePlan candidate;
	auto child =
	    candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0])).snapshot, {});
	candidate.AddExpression(std::move(captured.snapshot), {NativeCandidateInput::NewExpression(child)});
	SearchBudget budget(*con.context, 100);
	NativeCandidateSink sink(memo, budget);
	auto insertion = sink.InsertPlanCandidate(RuleId(7), source, target, std::move(candidate));
	REQUIRE(insertion);
	auto origin = memo.GetExpressionOrigin(insertion->expression);
	REQUIRE(origin);
	REQUIRE(origin->rule == RuleId(7));
	REQUIRE(origin->source == source);
	REQUIRE_FALSE(origin->intermediate);
	auto intermediate = memo.GetRepresentativeExpressionId(memo.GetChildGroups(insertion->expression)[0]);
	auto child_origin = memo.GetExpressionOrigin(intermediate);
	REQUIRE(child_origin);
	REQUIRE(child_origin->rule == RuleId(7));
	REQUIRE(child_origin->source == source);
	REQUIRE(child_origin->intermediate);
	REQUIRE_FALSE(memo.GetExpressionOrigin(existing_expression));
	NativeCandidatePlan reused;
	reused.AddExpression(RuleConstantSnapshot(3, 42), {NativeCandidateInput::ExistingGroup(existing_child)});
	auto next = sink.InsertPlanCandidate(RuleId(8), source, target, std::move(reused));
	REQUIRE(next);
	REQUIRE(memo.GetExpressionOrigin(next->expression)->rule == RuleId(8));
	REQUIRE_FALSE(memo.GetExpressionOrigin(existing_expression));
}

TEST_CASE("CBO failed plan insertion leaves no expression origin behind", "[cbo][cbo_origin]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(target);
	auto count = memo.GetExpressionCount();
	auto groups = memo.GetGroupCount();
	auto version = memo.GetVersion();
	auto make_candidate = []() {
		auto plan = RuleConstant(2, 42);
		plan->children[0] = make_uniq<LogicalDummyScan>(TableIndex(99));
		plan->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(plan));
		NativeCandidatePlan candidate;
		auto child = candidate.AddExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(captured.children[0])).snapshot, {});
		candidate.AddExpression(std::move(captured.snapshot), {NativeCandidateInput::NewExpression(child)});
		return candidate;
	};
	SearchBudget short_budget(*con.context, 1);
	NativeCandidateSink short_sink(memo, short_budget);
	REQUIRE_FALSE(short_sink.InsertPlanCandidate(RuleId(9), source, target, make_candidate()));
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(short_sink.GetCandidateRecords().empty());
	REQUIRE_FALSE(memo.GetExpressionOrigin(source));
	SearchBudget budget(*con.context, 100);
	NativeCandidateSink sink(memo, budget);
	REQUIRE_THROWS(sink.InsertPlanCandidate(RuleId(10), source, target, make_candidate(), {1}));
	REQUIRE(memo.GetExpressionCount() == count);
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(sink.GetCandidateRecords().empty());
	auto insertion = sink.InsertPlanCandidate(RuleId(11), source, target, make_candidate());
	REQUIRE(insertion);
	auto origin = memo.GetExpressionOrigin(insertion->expression);
	REQUIRE(origin);
	REQUIRE(origin->rule == RuleId(11));
	REQUIRE(origin->source == source);
}

TEST_CASE("CBO history normalization resumes a chain of retired expressions",
          "[cbo][cbo_history_normalization][cbo_retired_chain]") {
	const bool revise = GENERATE(false, true);
	CAPTURE(revise);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	vector<GroupId> children;
	vector<GroupExpressionId> parents;
	for (idx_t i = 0; i < 42; i++) {
		auto plan = RuleConstant(100, 42);
		plan->children[0] = RuleConstant(i + 1, 7);
		plan->ResolveOperatorTypes();
		auto parent = memo.InsertLogicalPlan(std::move(plan));
		auto expression = memo.GetRepresentativeExpressionId(parent);
		parents.push_back(expression);
		children.push_back(memo.GetChildGroups(expression)[0]);
	}
	auto probe = memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(RuleConstant(101, 7)));
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("retired_member_chain");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(parents.back(), id) == NativeRuleResult::COMPLETED);
	for (idx_t i = children.size() - 1; i > 1; i--) {
		memo.MergeGroups(children[i - 1], children[i]);
	}
	idx_t edges = 0;
	REQUIRE(memo.ResolveExpression(parents.back(), [&]() { edges++; }) == parents[1]);
	REQUIRE(edges == 40);
	// A fresh expression cannot match the retired chain, even on a miss of the same rule.
	{
		SearchBudget::WorkScope stage(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(search.ApplyRule(probe, id) == NativeRuleResult::COMPLETED);
	}
	REQUIRE(calls == 2);
	auto result = NativeRuleResult::BUDGET_EXHAUSTED;
	for (idx_t attempt = 0; attempt < 16 && result != NativeRuleResult::COMPLETED; attempt++) {
		SearchBudget::WorkScope stage(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		result = search.ApplyRule(memo.ResolveExpression(parents.back()), id);
		CHECK(budget.GetConsumedWork() - before <= 24);
		if (attempt == 0) {
			REQUIRE(result == NativeRuleResult::BUDGET_EXHAUSTED);
			REQUIRE(calls == 2);
			if (revise) {
				memo.MergeGroups(children[0], children[1]);
			}
		}
	}
	REQUIRE(result == NativeRuleResult::COMPLETED);
	CHECK(memo.ResolveExpression(parents.back()) == parents[revise ? 0 : 1]);
	REQUIRE(search.ApplyRule(probe, id) == NativeRuleResult::COMPLETED);
	// The survivor has a different opaque input binding.
	CHECK(calls == 3);
}

TEST_CASE("CBO binding keys resume inside a wide reordered group member",
          "[cbo][cbo_exploration_jobs][cbo_history_normalization][cbo_wide_binding_key]") {
	const bool statistics = GENERATE(false, true);
	CAPTURE(statistics);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	constexpr idx_t width = 129;
	auto insert = [&](idx_t table, idx_t shift) {
		vector<unique_ptr<Expression>> values;
		for (idx_t i = 0; i < width; i++) {
			values.push_back(
			    make_uniq<BoundConstantExpression>(Value::INTEGER(NumericCast<int32_t>((i + shift) % width))));
		}
		auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
		plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto root = insert(1, 0);
	auto other = insert(2, 1);
	vector<idx_t> mapping;
	for (idx_t i = 0; i < width; i++) {
		mapping.push_back((i + 1) % width);
	}
	memo.MergeGroups(root, other, mapping);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("wide_member_key");
	rule.dependency = statistics ? NativeRuleDependency::BINDING_STATISTICS : NativeRuleDependency::BINDING_LAYOUTS;
	vector<idx_t> calls;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		calls.push_back(binding.expression.index);
		return false;
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto explore = [&]() {
		auto status = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t attempt = 0; attempt < 256 && status != SchedulerResult::COMPLETED; attempt++) {
			SearchBudget::WorkScope stage(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto before = budget.GetConsumedWork();
			status = search.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= 24);
		}
		CAPTURE(calls, budget.GetConsumedWork(SearchWork::CONTEXT));
		REQUIRE(status == SchedulerResult::COMPLETED);
		CHECK(search.GetMemoSearch().GetState(memo.ResolveGroup(root)) == MemoState::EXPLORED);
	};
	explore();
	REQUIRE(calls.size() == 2);
	CHECK(calls[0] != calls[1]);

	// Change the representative and force the existing wide keys through history normalization.
	auto duplicate = [&](idx_t table) {
		auto plan = RuleConstant(10, 42);
		plan->children[0] = RuleConstant(table, 7);
		plan->ResolveOperatorTypes();
		auto parent = memo.InsertLogicalPlan(std::move(plan));
		return memo.GetChildGroups(memo.GetRepresentativeExpressionId(parent))[0];
	};
	auto first = duplicate(11);
	auto second = duplicate(12);
	auto replacement = insert(3, 0);
	memo.MergeGroups(replacement, root);
	const auto version = memo.GetNormalizationVersion();
	memo.MergeGroups(first, second);
	REQUIRE(memo.GetNormalizationVersion() != version);
	explore();
	auto latest = memo.GetRepresentativeExpressionId(replacement);
	CHECK(std::count(calls.begin(), calls.end(), latest.index) == 1);
	const auto completed = calls.size();
	for (auto member : memo.GetLogicalGroupExpressions(replacement)) {
		REQUIRE(search.ApplyRule(member, RuleId(0)) == NativeRuleResult::COMPLETED);
	}
	CHECK(calls.size() == completed);
	con.Rollback();
}

TEST_CASE("CBO binding history normalization resumes large and wide histories", "[cbo][cbo_history_normalization]") {
	const bool wide = GENERATE(false, true);
	const bool merge_again = GENERATE(false, true);
	CAPTURE(wide, merge_again);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	NativeRuleRegistry registry;
	idx_t calls = 0;
	auto observe = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	auto small_rule = RegistryConstantRule("resumable_history_projection");
	small_rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	small_rule.legal = observe;
	const auto small = registry.RegisterRule(std::move(small_rule));
	const idx_t width = 65;
	vector<pair<GroupExpressionId, RuleId>> entries;
	auto probe = memo.InsertLogicalPlan(RuleConstant(1, 42));
	entries.emplace_back(memo.GetRepresentativeExpressionId(probe), small);
	if (wide) {
		auto wide_rule = RegistryConstantRule("resumable_history_union");
		wide_rule.dependency = NativeRuleDependency::BINDING_REGION;
		wide_rule.pattern = MemoPattern::CreateVariadicPattern(LogicalOperatorType::LOGICAL_UNION,
		                                                       {MemoPattern::CreateGroupPattern()}, 0, 2);
		wide_rule.legal = observe;
		const auto union_rule = registry.RegisterRule(std::move(wide_rule));
		for (auto count : {idx_t(2), width, idx_t(2)}) {
			vector<unique_ptr<LogicalOperator>> children;
			for (idx_t i = 0; i < count; i++) {
				children.push_back(RuleConstant(10 + i, NumericCast<int32_t>(i)));
			}
			auto plan = make_uniq<LogicalSetOperation>(TableIndex(100 + entries.size()), 1, std::move(children),
			                                           LogicalOperatorType::LOGICAL_UNION, true);
			plan->ResolveOperatorTypes();
			auto root = memo.InsertLogicalPlan(std::move(plan));
			entries.emplace_back(memo.GetRepresentativeExpressionId(root), union_rule);
		}
	} else {
		for (idx_t i = 0; i <= width; i++) {
			auto group = memo.InsertLogicalPlan(RuleConstant(10 + i, NumericCast<int32_t>(i)));
			entries.emplace_back(memo.GetRepresentativeExpressionId(group), small);
		}
	}
	// Keep one unseen binding of the same rule to exercise the miss after a direct hit.
	const auto miss = entries.back();
	entries.pop_back();
	auto duplicate = [&](idx_t table) {
		auto left = memo.InsertLogicalPlan(RuleConstant(table, 7));
		auto right = memo.InsertLogicalPlan(RuleConstant(table + 1, 7));
		auto parent = [&](GroupId child) {
			auto plan = RuleConstant(table + 2, 42);
			plan->children[0] = memo.CopyRepresentativePlan(child);
			plan->ResolveOperatorTypes();
			return memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(plan)));
		};
		const auto left_parent = parent(left);
		const auto right_parent = parent(right);
		REQUIRE(left_parent != right_parent);
		return make_pair(left, right);
	};
	auto unrelated = duplicate(190);
	auto first = duplicate(200);
	auto second = duplicate(210);
	auto merge = [&](const pair<GroupId, GroupId> &groups) {
		auto version = memo.GetNormalizationVersion();
		memo.MergeGroups(groups.first, groups.second);
		REQUIRE(memo.GetNormalizationVersion() != version);
	};

	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	for (auto &entry : entries) {
		REQUIRE(search.ApplyRule(entry.first, entry.second) == NativeRuleResult::COMPLETED);
	}
	REQUIRE(calls == entries.size());
	if (wide) {
		merge(unrelated);
		{
			SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE(search.ApplyRule(entries.front().first, small) == NativeRuleResult::COMPLETED);
		}
		REQUIRE(calls == entries.size());
		// A change below the union must still trigger resumable inspection of the wide history.
		auto child = memo.GetChildGroups(entries.back().first).front();
		auto source = memo.GetRepresentativeExpressionId(child);
		auto added = memo.InsertEquivalentExpression(child, RuleConstantSnapshot(300, 0), memo.GetChildGroups(source));
		REQUIRE(added.expression != source);
	}
	merge(first);
	if (wide) {
		// A small rule must not pay for another rule's invalidated union bindings.
		SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(search.ApplyRule(entries.front().first, small) == NativeRuleResult::COMPLETED);
	}
	const auto &hit = entries[wide ? 1 : 0];
	{
		SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(search.ApplyRule(hit.first, hit.second) == NativeRuleResult::COMPLETED);
	}
	REQUIRE(calls == entries.size());
	// Retire a duplicate into the new member. Its miss can now hide an earlier binding.
	auto copy = memo.CopyRepresentativePlan(memo.GetExpressionGroup(miss.first));
	if (wide) {
		copy->children[0] = RuleConstant(310, 0);
	} else {
		copy->children[0] = make_uniq<LogicalDummyScan>(TableIndex(310));
	}
	copy->ResolveOperatorTypes();
	auto retired = memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(copy)));
	REQUIRE(retired != miss.first);
	merge(make_pair(memo.GetChildGroups(miss.first)[0], memo.GetChildGroups(retired)[0]));
	REQUIRE(memo.ResolveExpression(retired) == miss.first);
	auto result = NativeRuleResult::BUDGET_EXHAUSTED;
	idx_t stops = 0;
	for (idx_t i = 0; i < 64 && result == NativeRuleResult::BUDGET_EXHAUSTED; i++) {
		{
			SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = search.ApplyRule(miss.first, miss.second);
			if (result == NativeRuleResult::BUDGET_EXHAUSTED) {
				REQUIRE(scope.IsSearchStopped());
				stops++;
			}
		}
		if (merge_again && i == 0) {
			REQUIRE(stops == 1);
			merge(second);
		}
	}
	REQUIRE(stops > 1);
	REQUIRE(result == NativeRuleResult::COMPLETED);
	entries.push_back(miss);
	REQUIRE(calls == entries.size());
	for (auto &entry : entries) {
		REQUIRE(search.ApplyRule(entry.first, entry.second) == NativeRuleResult::COMPLETED);
	}
	CHECK(calls == entries.size());
}

TEST_CASE("CBO Memo retains correlated collations inside boolean expressions", "[cbo][cbo_correlation_scope]") {
	Memo memo;
	const ColumnBinding binding(TableIndex(9), ProjectionIndex(0));
	auto column = [&](const string &collation) {
		auto ref = make_uniq<BoundColumnRefExpression>(LogicalType::VARCHAR_COLLATION(collation), binding, 1);
		return make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_IS_NULL, LogicalType::BOOLEAN,
		                                          std::move(ref));
	};
	auto projection = [&](idx_t table, const vector<string> &collations) {
		vector<unique_ptr<Expression>> expressions;
		for (auto &collation : collations) {
			expressions.push_back(column(collation));
		}
		auto node = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto filter = [&](const string &collation) {
		auto node = make_uniq<LogicalFilter>();
		node->expressions.push_back(column(collation));
		node->children.push_back(RuleConstant(10, 42));
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto filtered = filter("nocase");
	CHECK(filtered != filter("noaccent"));
	CHECK(filtered == filter("nocase"));
	auto left = projection(1, {"nocase"});
	auto right = projection(1, {"noaccent"});
	CHECK(left != right);
	auto other = projection(2, {"noaccent"});
	CHECK_THROWS_WITH(memo.MergeGroups(left, other), Catch::Contains("correlation scope"));
	auto mixed = projection(3, {"nocase", "noaccent", "nocase"});
	auto columns = memo.GetCorrelatedColumns(mixed);
	REQUIRE(columns.size() == 2);
	CHECK(columns[0].type.EqualsIncludingCollation(LogicalType::VARCHAR_COLLATION("nocase")));
	CHECK(columns[1].type.EqualsIncludingCollation(LogicalType::VARCHAR_COLLATION("noaccent")));
	auto reversed = projection(4, {"noaccent", "nocase", "nocase"});
	memo.MergeGroups(mixed, reversed, {1, 0, 2});
	CHECK(memo.ResolveGroup(mixed) == memo.ResolveGroup(reversed));
}

TEST_CASE("CBO interrupts correlated scope traversal and wide scalar hash rebuilds", "[cbo][cbo_correlation_scope]") {
	const bool hashing = GENERATE(false, true);
	CAPTURE(hashing);
	Memo memo;
	auto input = hashing ? memo.InsertLogicalPlan(RuleConstant(2, 42)) : GroupId();
	auto wide = [&](idx_t table) {
		vector<unique_ptr<Expression>> expressions;
		for (idx_t i = 0; i < 256; i++) {
			expressions.push_back(make_uniq<BoundColumnRefExpression>(
			    LogicalType::INTEGER, ColumnBinding(TableIndex(9), ProjectionIndex(i)), 1));
		}
		if (!hashing) {
			auto nested = make_uniq<BoundOperatorExpression>(ExpressionType::OPERATOR_COALESCE, LogicalType::INTEGER,
			                                                 std::move(expressions));
			expressions.clear();
			expressions.push_back(std::move(nested));
		}
		auto node = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		if (hashing) {
			node->children.push_back(memo.CopyRepresentativePlan(input));
		} else {
			node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
		}
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto original = wide(1);
	auto left = hashing ? input : original;
	auto right = hashing ? memo.InsertLogicalPlan(RuleConstant(3, 42)) : wide(3);
	auto version = memo.GetVersion();
	idx_t checks = 0;
	auto check = [&]() {
		if ((memo.ResolveGroup(left) == memo.ResolveGroup(right)) == hashing && ++checks == 3) {
			throw InterruptException();
		}
	};
	REQUIRE_THROWS_MATCHES(memo.MergeGroups(left, right, {}, check), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	CHECK(checks == 3);
	CHECK(memo.ResolveGroup(left) != memo.ResolveGroup(right));
	CHECK(wide(1) == original);
	CHECK(memo.GetVersion() == version);
	auto columns = memo.GetCorrelatedColumns(original);
	REQUIRE(columns.size() == 256);
	for (idx_t i = 0; i < columns.size(); i++) {
		CHECK(columns[i].binding.column_index == ProjectionIndex(i));
	}
	memo.MergeGroups(left, right);
	CHECK(memo.ResolveGroup(left) == memo.ResolveGroup(right));
}

TEST_CASE("Memo retains unrelated output layouts across group merges", "[cbo][cbo_layout_locality]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto &remaps = profile.counters[static_cast<idx_t>(MemoProfileKind::REMAP)].calls;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto independent = memo.InsertLogicalPlan(RuleConstant(3, 9));
	auto bindings = memo.GetOutputBindings(independent);
	auto slots = memo.GetOutputSlotMapping(independent);
	memo.MergeGroups(left, right);
	REQUIRE(memo.GetOutputBindings(right) == memo.GetOriginalOutputBindings(left));
	auto before = remaps;
	CHECK(memo.GetOutputBindings(independent) == bindings);
	CHECK(memo.GetOutputSlotMapping(independent) == slots);
	CHECK(remaps == before);
}

TEST_CASE("Memo seeds new layouts only from unchanged children after a merge", "[cbo][cbo_layout_locality]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto &remaps = profile.counters[static_cast<idx_t>(MemoProfileKind::REMAP)].calls;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	memo.MergeGroups(left, right);
	auto filter = [&](idx_t table, int32_t value) {
		auto node = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		node->children.push_back(RuleConstant(table, value));
		node->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto independent = filter(3, 9);
	auto before = remaps;
	CHECK(memo.GetOutputBindings(independent) == memo.GetOriginalOutputBindings(independent));
	CHECK(memo.GetOutputSlotMapping(independent) == vector<idx_t> {0});
	CHECK(remaps == before);
	auto dependent = filter(2, 7);
	CHECK(memo.GetOutputBindings(dependent) == memo.GetOriginalOutputBindings(left));
	CHECK(memo.CopyRepresentativePlan(dependent)->GetColumnBindings() == memo.GetOutputBindings(dependent));
}

TEST_CASE("CBO interrupts large member merges and index rebuilds without backing up unrelated groups",
          "[cbo][cbo_history_normalization]") {
	const bool rebuilding = GENERATE(false, true);
	CAPTURE(rebuilding);
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto &hashes = profile.counters[static_cast<idx_t>(MemoProfileKind::HASH)].calls;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 8));
	auto inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(left));
	for (int32_t i = 0; i < 192; i++) {
		if (rebuilding) {
			memo.InsertLogicalPlan(RuleConstant(3, 100 + i));
		} else {
			memo.InsertEquivalentExpression(left, RuleConstantSnapshot(3 + i, 7), inputs);
		}
	}
	auto original = memo.GetLogicalGroupExpressions(left);
	if (rebuilding) {
		REQUIRE(memo.GetGroupCount() > 192);
	} else {
		REQUIRE(original.size() == 193);
	}
	const auto version = memo.GetVersion();
	idx_t before = 0;
	idx_t after = 0;
	auto check = [&]() {
		bool merged = memo.ResolveGroup(left) == memo.ResolveGroup(right);
		auto &checks = merged ? after : before;
		checks++;
		if (merged == rebuilding && checks == (rebuilding ? 1 : 3)) {
			throw InterruptException();
		}
	};
	REQUIRE_THROWS_MATCHES(memo.MergeGroups(left, right, {}, check), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	if (rebuilding) {
		CHECK(before == 1);
		CHECK(after == 1);
	} else {
		CHECK(before == 3);
		CHECK(after == 0);
	}
	CHECK(memo.ResolveGroup(left) != memo.ResolveGroup(right));
	CHECK(memo.GetLogicalGroupExpressions(left) == original);
	CHECK(memo.InsertLogicalPlan(RuleConstant(1, 7)) == left);
	CHECK(memo.InsertLogicalPlan(RuleConstant(2, 8)) == right);
	CHECK(memo.GetVersion() == version);
	const auto initial = hashes;
	memo.MergeGroups(left, right);
	CHECK(hashes == initial);
	CHECK(memo.ResolveGroup(left) == memo.ResolveGroup(right));
	CHECK(memo.GetLogicalGroupExpressions(left).size() == original.size() + 1);
}

TEST_CASE("CBO rehashes renamed projection inputs without copying independent scalar siblings",
          "[cbo][cbo_history_normalization]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto local = make_shared_ptr<std::function<void()>>();
	auto independent = make_shared_ptr<std::function<void()>>();
	auto parent = [&](idx_t table) {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT 1+2, 1+2, 1+2");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &plan = planner.plan;
		plan->children[0] = RuleConstant(table, 7);
		for (idx_t i = 0; i < plan->expressions.size(); i++) {
			auto &function = plan->expressions[i]->Cast<BoundFunctionExpression>();
			function.BindInfoMutable() = make_uniq<HistoryCopyGuardData>(i == 0 ? local : independent);
			if (i < 2) {
				auto binding = ColumnBinding(TableIndex(i == 0 ? table : 2), ProjectionIndex(0));
				function.GetChildrenMutable()[0] =
				    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding, i);
			}
		}
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto original = parent(2);
	idx_t renamed = 0;
	idx_t unchanged = 0;
	*local = [&]() {
		renamed++;
	};
	*independent = [&]() {
		unchanged++;
	};
	memo.MergeGroups(left, right);
	*local = {};
	*independent = {};
	CHECK(renamed == 1);
	CHECK(unchanged == 0);
	auto version = memo.GetVersion();
	CHECK(parent(1) == original);
	CHECK(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO reindexes only dependent parents across successive group merges", "[cbo][cbo_history_normalization]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto &hashes = profile.counters[static_cast<idx_t>(MemoProfileKind::HASH)].calls;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 8));
	auto final_group = memo.InsertLogicalPlan(RuleConstant(3, 9));
	auto parent = [&](GroupId child, idx_t table) {
		auto node = RuleConstant(table, 42);
		node->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto root = parent(right, 10);
	auto top = parent(root, 11);
	vector<GroupId> unrelated;
	for (idx_t i = 0; i < 192; i++) {
		unrelated.push_back(parent(final_group, 20 + i));
	}
	const auto initial = hashes;
	memo.MergeGroups(left, right);
	CHECK(hashes == initial + 2);
	CHECK(parent(left, 10) == root);
	CHECK(parent(root, 11) == top);
	for (idx_t i = 0; i < unrelated.size(); i++) {
		REQUIRE(parent(final_group, 20 + i) == unrelated[i]);
	}
	const auto version = memo.GetVersion();
	memo.MergeGroups(final_group, left);
	CHECK(parent(final_group, 10) == root);
	CHECK(parent(root, 11) == top);
	CHECK(memo.GetVersion() == version + 1);
}

TEST_CASE("CBO closes independent congruent parents in a single index pass", "[cbo][cbo_history_normalization]") {
	const bool sparse = GENERATE(false, true);
	const idx_t levels = GENERATE(idx_t(1), idx_t(2), idx_t(4));
	CAPTURE(sparse, levels);
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	if (sparse) {
		for (idx_t i = 0; i < 256; i++) {
			memo.InsertLogicalPlan(RuleConstant(500 + i, 8));
		}
	}
	auto parent = [&](GroupId child, idx_t table) {
		auto plan = RuleConstant(table, 42);
		plan->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(plan));
	};
	vector<pair<GroupId, GroupId>> pairs;
	const idx_t width = 24;
	for (idx_t i = 0; i < width; i++) {
		auto a = parent(left, 10 + i);
		auto b = parent(right, 10 + i);
		pairs.emplace_back(a, b);
	}
	for (idx_t i = width; i < levels * width; i++) {
		auto a = parent(pairs[i - width].first, 10 + i);
		auto b = parent(pairs[i - width].second, 10 + i);
		pairs.emplace_back(a, b);
	}
	const auto initial_version = memo.GetVersion();
	auto cancel = [&]() {
		if (memo.ResolveGroup(pairs[2].first) == memo.ResolveGroup(pairs[2].second)) {
			throw InterruptException();
		}
	};
	REQUIRE_THROWS_MATCHES(memo.MergeGroups(left, right, {}, cancel), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
	REQUIRE(memo.ResolveGroup(left) != memo.ResolveGroup(right));
	for (idx_t i = 0; i < pairs.size(); i++) {
		auto &entry = pairs[i];
		REQUIRE(memo.ResolveGroup(entry.first) != memo.ResolveGroup(entry.second));
		auto table = 10 + i;
		REQUIRE(parent(i < width ? left : pairs[i - width].first, table) == entry.first);
		REQUIRE(parent(i < width ? right : pairs[i - width].second, table) == entry.second);
	}
	REQUIRE(memo.GetVersion() == initial_version);
	auto &calls = profile.counters[static_cast<idx_t>(MemoProfileKind::HASH)].calls;
	auto before = calls;
	memo.MergeGroups(left, right);
	const auto hashes = calls - before;
	CAPTURE(hashes);
	CHECK(hashes == 2 * pairs.size());
	auto version = memo.GetVersion();
	for (idx_t i = 0; i < pairs.size(); i++) {
		auto &entry = pairs[i];
		auto owner = memo.ResolveGroup(entry.first);
		CHECK(owner == memo.ResolveGroup(entry.second));
		REQUIRE(memo.GetLogicalGroupExpressions(owner).size() == 1);
		auto child = i < width ? left : pairs[i - width].first;
		CHECK(memo.ResolveGroup(parent(child, 10 + i)) == owner);
	}
	CHECK(memo.GetVersion() == version);
}

TEST_CASE("CBO preserves earlier and later collisions in a newly reached parent bucket",
          "[cbo][cbo_history_normalization]") {
	MemoProfile profile;
	Memo memo(1000, 100000, &profile);
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto first = memo.InsertLogicalPlan(RuleConstant(3, 8));
	auto last = memo.InsertLogicalPlan(RuleConstant(4, 9));
	auto parent = [&](GroupId child, idx_t table) {
		auto plan = RuleConstant(table, 42);
		plan->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(plan));
	};
	// CombineHash XORs the child group and projection table index.
	const idx_t table = 128;
	auto before = parent(first, table ^ first.index ^ left.index);
	auto changed = parent(right, table);
	auto after = parent(last, table ^ last.index ^ left.index);
	auto &comparisons = profile.counters[static_cast<idx_t>(MemoProfileKind::EQUAL)].calls;
	auto initial = comparisons;
	memo.MergeGroups(left, right);
	CHECK(comparisons >= initial + 3);
	auto version = memo.GetVersion();
	CHECK(parent(first, table ^ first.index ^ left.index) == before);
	CHECK(parent(left, table) == changed);
	CHECK(parent(last, table ^ last.index ^ left.index) == after);
	CHECK(memo.GetVersion() == version);
}

TEST_CASE("CBO revisits parents indexed before the last congruent child", "[cbo][cbo_history_normalization]") {
	const bool sparse = GENERATE(false, true);
	const bool late_member = GENERATE(false, true);
	CAPTURE(sparse, late_member);
	Memo memo;
	if (sparse) {
		for (idx_t i = 0; i < 32; i++) {
			memo.InsertLogicalPlan(RuleConstant(100 + i, 8));
		}
	}
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto parent = [&](GroupId child, idx_t table) {
		auto node = RuleConstant(table, 42);
		node->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(node));
	};
	auto a = parent(left, 10);
	auto first = parent(a, 11);
	auto b = parent(late_member ? memo.InsertLogicalPlan(RuleConstant(3, 7)) : right, 10);
	auto second = parent(b, 11);
	if (late_member) {
		// Both upper keys have already been visited when this alternative becomes congruent with a.
		auto node = RuleConstant(10, 42);
		node->children[0] = memo.CopyRepresentativePlan(right);
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(node));
		auto inserted = memo.InsertEquivalentExpression(b, std::move(snapshot.snapshot), {right});
		REQUIRE(inserted.group == b);
		REQUIRE(memo.GetLogicalGroupExpressions(b).size() == 2);
	}
	memo.MergeGroups(right, left);
	CHECK(memo.ResolveGroup(a) == memo.ResolveGroup(b));
	REQUIRE(memo.ResolveGroup(first) == memo.ResolveGroup(second));
	CHECK(memo.GetLogicalGroupExpressions(first).size() == 1);
	auto version = memo.GetVersion();
	CHECK(memo.ResolveGroup(parent(a, 11)) == memo.ResolveGroup(first));
	CHECK(memo.GetVersion() == version);
}

TEST_CASE("CBO restores transitive parent versions after interrupted congruence closure",
          "[cbo][cbo_history_normalization]") {
	const bool sparse = GENERATE(false, true);
	CAPTURE(sparse);
	Memo memo;
	if (sparse) {
		for (int32_t i = 0; i < 192; i++) {
			memo.InsertLogicalPlan(RuleConstant(20, 500 + i));
		}
	}
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto right = memo.InsertLogicalPlan(RuleConstant(2, 8));
	auto parent = [&](GroupId child, idx_t table, int32_t value) {
		auto plan = RuleConstant(table, value);
		plan->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto a = parent(left, 10, 42);
	auto b = parent(right, 10, 42);
	auto top = parent(b, 11, 43);
	vector<GroupId> parents;
	vector<GroupPropertyVersion> versions;
	for (int32_t i = 0; i < 130; i++) {
		parents.push_back(parent(right, 12, 100 + i));
		versions.push_back(memo.GetLogicalPropertiesVersion(parents.back()));
	}
	auto original = memo.GetLogicalPropertiesVersion(top);
	auto revision = memo.GetRevision();
	auto version = memo.GetVersion();
	idx_t stop = 0;
	bool saw_parent_merge = false;
	bool saw_input_merge = false;
	for (;; stop++) {
		CAPTURE(stop);
		idx_t calls = 0;
		auto check = [&]() {
			if (calls++ != stop) {
				return;
			}
			if (memo.ResolveGroup(a) == memo.ResolveGroup(b)) {
				saw_parent_merge = true;
				REQUIRE_FALSE(memo.GetLogicalPropertiesVersion(top) == original);
			} else if (memo.ResolveGroup(left) == memo.ResolveGroup(right)) {
				saw_input_merge = true;
			}
			throw InterruptException();
		};
		try {
			memo.MergeGroups(left, right, {}, check);
			break;
		} catch (const InterruptException &) {
			CHECK(memo.GetRevision() == revision);
			CHECK(memo.GetLogicalPropertiesVersion(top) == original);
			CHECK(memo.ResolveGroup(a) != memo.ResolveGroup(b));
			CHECK(memo.ResolveGroup(left) != memo.ResolveGroup(right));
			REQUIRE(parent(left, 10, 42) == a);
			REQUIRE(parent(right, 10, 42) == b);
			REQUIRE(parent(b, 11, 43) == top);
			REQUIRE(memo.GetVersion() == version);
			for (idx_t i = 0; i < parents.size(); i++) {
				REQUIRE(memo.GetLogicalPropertiesVersion(parents[i]) == versions[i]);
			}
		}
	}
	CHECK(saw_parent_merge);
	CHECK(saw_input_merge);
	CHECK(memo.ResolveGroup(a) == memo.ResolveGroup(b));
	CHECK_FALSE(memo.GetLogicalPropertiesVersion(top) == original);
	auto updated = memo.GetLogicalPropertiesVersion(top);
	memo.InsertEquivalentExpression(left, RuleConstantSnapshot(4, 7),
	                                memo.GetChildGroups(memo.GetRepresentativeExpressionId(left)));
	CHECK_FALSE(memo.GetLogicalPropertiesVersion(top) == updated);
}

TEST_CASE("CBO retired parents reuse only coordinate-equivalent opaque inputs",
          "[cbo][cbo_history_normalization][cbo_exploration_closure][cbo_opaque_retirement]") {
	enum class Path : uint8_t { DIRECT, DOUBLE_SWAP, SWAPPED, RENAMED, RESTORED, RESTORED_SWAP };
	const auto path =
	    GENERATE(Path::DIRECT, Path::DOUBLE_SWAP, Path::SWAPPED, Path::RENAMED, Path::RESTORED, Path::RESTORED_SWAP);
	const bool nested = GENERATE(false, true);
	enum class Read : uint8_t { LAYOUT, REGION, CTE_ONLY, STATISTICS, FILTER };
	const auto read = GENERATE(Read::LAYOUT, Read::REGION, Read::CTE_ONLY, Read::STATISTICS, Read::FILTER);
	const idx_t slice = GENERATE(1, 100000);
	CAPTURE(idx_t(path), nested, idx_t(read), slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	constexpr idx_t width = 33;
	auto input = [&](idx_t table, bool cast, bool swap) {
		auto plan = RuleConstant(table, 7);
		plan->expressions.clear();
		for (idx_t i = 0; i < width; i++) {
			auto n = NumericCast<int32_t>(swap ? width - 1 - i : i);
			auto value = cast ? Value::BIGINT(n) : Value::INTEGER(n);
			plan->expressions.push_back(BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(value), LogicalType::INTEGER));
		}
		plan->ResolveOperatorTypes();
		return plan;
	};
	auto parent = [&](idx_t table, bool cast, bool swap) {
		auto plan = RuleConstant(10, 42);
		plan->children[0] = input(table, cast, swap);
		if (nested) {
			auto outer = RuleConstant(11, 42);
			outer->children[0] = std::move(plan);
			plan = std::move(outer);
		}
		plan->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto current = parent(1, false, false);
	GroupId intermediate;
	if (path == Path::RESTORED) {
		intermediate = parent(2, false, false);
	} else if (path == Path::RESTORED_SWAP) {
		intermediate = parent(1, false, true);
	}
	auto old = parent(path == Path::RENAMED ? 2 : 1, true, path == Path::SWAPPED);
	auto leaf = [&](GroupId group) {
		auto child = memo.GetChildGroups(memo.GetRepresentativeExpressionId(group)).at(0);
		return nested ? memo.GetChildGroups(memo.GetRepresentativeExpressionId(child)).at(0) : child;
	};
	auto left = leaf(current);
	auto right = leaf(old);
	REQUIRE(left != right);
	const auto retired = memo.GetRepresentativeExpressionId(old);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("retired_opaque_input");
	switch (read) {
	case Read::LAYOUT:
		rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		break;
	case Read::REGION:
		rule.dependency = NativeRuleDependency::BINDING_REGION;
		break;
	case Read::CTE_ONLY:
	case Read::STATISTICS:
		rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
		rule.statistics_boundary_type =
		    read == Read::CTE_ONLY ? LogicalOperatorType::LOGICAL_CTE_REF : LogicalOperatorType::LOGICAL_PROJECTION;
		break;
	case Read::FILTER:
		rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
		break;
	}
	rule.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalProjection>().table_index == TableIndex(10);
	};
	if (nested) {
		rule.root_predicate = [](const LogicalOperator &op) {
			return op.Cast<LogicalProjection>().table_index == TableIndex(11);
		};
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {rule.pattern});
	}
	vector<GroupId> observed;
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &, NativeCandidateEmitter &emit) {
		const auto &child = binding.children.at(0);
		const auto &boundary = nested ? child.children.at(0) : child;
		REQUIRE_FALSE(boundary.expression.IsValid());
		auto plan = RuleConstant(99, 42);
		auto inputs = memo.GetChildGroups(binding.expression);
		plan->children[0] = memo.CopyRepresentativePlan(inputs.at(0));
		plan->ResolveOperatorTypes();
		if (emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot, inputs)) {
			observed.push_back(boundary.group);
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(retired, id) == NativeRuleResult::COMPLETED);
	REQUIRE(observed == vector<GroupId> {right});
	vector<idx_t> swap;
	for (idx_t i = 0; i < width; i++) {
		swap.push_back(width - 1 - i);
	}
	vector<GroupId> expected {right};
	if (intermediate.IsValid()) {
		const auto next = memo.GetRepresentativeExpressionId(intermediate);
		const auto middle = leaf(intermediate);
		const auto mapping = path == Path::RESTORED_SWAP ? swap : vector<idx_t>();
		memo.MergeGroups(middle, right, mapping);
		REQUIRE(memo.ResolveExpression(retired) == next);
		REQUIRE(rules.ApplyRule(next, id) == NativeRuleResult::COMPLETED);
		expected.push_back(middle);
		REQUIRE(observed == expected);
		memo.MergeGroups(left, middle, mapping);
	} else if (path == Path::DOUBLE_SWAP) {
		auto middle = memo.InsertLogicalPlan(input(3, false, true));
		memo.MergeGroups(middle, right, swap);
		memo.MergeGroups(left, middle, swap);
	} else if (path == Path::SWAPPED) {
		memo.MergeGroups(left, right, swap);
	} else {
		memo.MergeGroups(left, right);
	}
	REQUIRE(memo.ResolveExpression(retired) == memo.GetRepresentativeExpressionId(current));
	REQUIRE(memo.HasSameOutputCoordinates(left, right) == (path != Path::SWAPPED));
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false, 10000, &rules);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(current, budget);
	if (path == Path::SWAPPED || path == Path::RENAMED || read == Read::STATISTICS || read == Read::FILTER) {
		expected.push_back(left);
	}
	for (idx_t stage = 0; stage < 2; stage++) {
		CAPTURE(stage);
		SearchResult result;
		for (idx_t attempt = 0; attempt < 8192; attempt++) {
			const auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(current, required, {{SearchStageId(stage), vector<RuleId> {id}, slice}});
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		CHECK(observed == expected);
		set<idx_t> priced;
		for (auto &record : engine.GetOptimizationContext(result.best->context).cost_contexts) {
			if (record->IsExecutable()) {
				const auto &op = memo.GetOperatorSnapshot(record->expression).GetOperator();
				priced.insert(op.Cast<LogicalProjection>().table_index.index);
			}
		}
		CHECK(priced == set<idx_t> {nested ? 11U : 10U, 99});
		expected.push_back(left);
	}
	con.Rollback();
}

TEST_CASE("CBO opaque history distinguishes retired input collations",
          "[cbo][cbo_history_normalization][cbo_opaque_retirement]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto insert = [&](const LogicalType &type, int32_t dummy) {
		auto text = make_uniq<BoundConstantExpression>(Value("x"));
		text->SetReturnType(type);
		auto input = RuleConstant(1, 7);
		input->expressions[0] = std::move(text);
		input->children[0] = make_uniq<LogicalDummyScan>(TableIndex(dummy));
		auto parent = RuleConstant(10, 42);
		parent->children[0] = std::move(input);
		parent->ResolveOperatorTypes();
		return memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(parent)));
	};
	const bool restore = GENERATE(false, true);
	auto final_parent = insert(restore ? LogicalType::VARCHAR : LogicalType::VARCHAR_COLLATION("noaccent"), 19);
	auto current = insert(LogicalType::VARCHAR_COLLATION("nocase"), 20);
	auto retired = insert(LogicalType::VARCHAR, 21);
	auto left = memo.GetChildGroups(current)[0];
	auto right = memo.GetChildGroups(retired)[0];
	REQUIRE(left != right);
	REQUIRE(memo.GetOriginalOutputBindings(left) == memo.GetOriginalOutputBindings(right));
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("opaque_collation_history");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	vector<string> seen;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		const auto &snapshot = memo.GetOperatorSnapshot(binding.expression);
		seen.push_back(StringType::GetCollation(snapshot.GetChildOutputTypes().at(0).at(0)));
		return false;
	};
	const auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(retired, id) == NativeRuleResult::COMPLETED);
	memo.MergeGroups(left, right);
	REQUIRE(memo.ResolveExpression(retired) == current);
	REQUIRE(rules.ApplyRule(current, id) == NativeRuleResult::COMPLETED);
	REQUIRE(seen == vector<string> {"", "nocase"});
	memo.MergeGroups(memo.GetChildGroups(final_parent)[0], left);
	REQUIRE(memo.ResolveExpression(retired) == final_parent);
	REQUIRE(rules.ApplyRule(final_parent, id) == NativeRuleResult::COMPLETED);
	vector<string> expected {"", "nocase"};
	if (!restore) {
		expected.push_back("noaccent");
	}
	CHECK(seen == expected);
}

TEST_CASE("CBO opaque history follows both declared edges of a retired binary parent",
          "[cbo][cbo_history_normalization][cbo_opaque_retirement]") {
	const bool reverse = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto insert = [&](idx_t dummy) {
		auto child = [&](idx_t table) {
			auto input = RuleConstant(table, NumericCast<int32_t>(table));
			input->children[0] = make_uniq<LogicalDummyScan>(TableIndex(dummy));
			input->ResolveOperatorTypes();
			return input;
		};
		auto plan = make_uniq<LogicalCrossProduct>(child(1), child(2));
		return memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(plan)));
	};
	auto current = insert(20);
	auto retired = insert(21);
	auto left = memo.GetChildGroups(current);
	auto right = memo.GetChildGroups(retired);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("opaque_binary_history");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT,
	                                       {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	const auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(retired, id) == NativeRuleResult::COMPLETED);
	for (idx_t i = 0; i < 2; i++) {
		auto slot = reverse ? 1 - i : i;
		memo.MergeGroups(left[slot], right[slot]);
	}
	REQUIRE(memo.ResolveExpression(retired) == current);
	REQUIRE(rules.ApplyRule(current, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 1);
}

TEST_CASE("CBO interleaved parent retirements distinguish statistics reads on either edge",
          "[cbo][cbo_history_normalization][cbo_mixed_retirement][cbo_exploration_closure]") {
	const bool reverse = GENERATE(false, true);
	const bool statistics_first = GENERATE(false, true);
	const idx_t slice = GENERATE(1, 100000);
	CAPTURE(reverse, statistics_first, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto insert = [&](idx_t source, idx_t other) {
		auto projection = [&](idx_t table, idx_t dummy) {
			auto plan = RuleConstant(table, 7);
			plan->children[0] = make_uniq<LogicalDummyScan>(TableIndex(dummy));
			return plan;
		};
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(projection(2, other));
		unique_ptr<LogicalOperator> left = projection(1, source);
		unique_ptr<LogicalOperator> right = std::move(filter);
		if (reverse) {
			left.swap(right);
		}
		auto plan = make_uniq<LogicalCrossProduct>(std::move(left), std::move(right));
		plan->ResolveOperatorTypes();
		return memo.GetRepresentativeExpressionId(memo.InsertLogicalPlan(std::move(plan)));
	};
	const auto final_parent = insert(10, 20);
	const auto middle = statistics_first ? insert(10, 21) : insert(11, 20);
	const auto original = insert(11, 21);
	const idx_t source_slot = reverse ? 1 : 0;
	NativeRuleRegistry registry;
	vector<GroupExpressionId> observed, filters;
	auto rule = RegistryConstantRule("mixed_statistics_history");
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT,
	                                       {MemoPattern::CreateGroupPattern(), MemoPattern::CreateGroupPattern()});
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.statistics_boundary_type = LogicalOperatorType::LOGICAL_PROJECTION;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		observed.push_back(binding.expression);
		return false;
	};
	registry.RegisterRule(rule);
	rule.name = "mixed_filter_history";
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.statistics_boundary_type = nullopt;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		filters.push_back(binding.expression);
		return false;
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, &statistics);
	auto explore = [&](GroupExpressionId expression) {
		auto root = memo.GetExpressionGroup(expression);
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 4096 && result == SchedulerResult::BUDGET_EXHAUSTED; i++) {
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			const auto before = budget.GetConsumedWork();
			result = search.Explore(root);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
		}
		REQUIRE(result == SchedulerResult::COMPLETED);
		REQUIRE(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
	};
	explore(original);
	vector<GroupExpressionId> expected {original};
	REQUIRE(observed == expected);
	REQUIRE(filters == expected);
	auto current = original;
	for (auto next : {middle, final_parent}) {
		const bool changed = (next == middle) == statistics_first;
		const auto slot = changed ? source_slot : 1 - source_slot;
		auto &before = memo.GetChildGroups(current);
		auto &after = memo.GetChildGroups(next);
		REQUIRE(before[slot] != after[slot]);
		REQUIRE(before[1 - slot] == after[1 - slot]);
		auto proof = statistics.GetDependencies(before[source_slot]);
		REQUIRE(proof);
		memo.MergeGroups(after[slot], before[slot]);
		REQUIRE(memo.ResolveExpression(original) == next);
		auto refreshed = statistics.GetDependencies(after[source_slot]);
		REQUIRE(refreshed);
		REQUIRE((proof != refreshed) == changed);
		explore(next);
		if (changed) {
			expected.push_back(next);
		}
		CHECK(observed == expected);
		current = next;
	}
	CHECK(filters == vector<GroupExpressionId> {original, middle, final_parent});
	con.Rollback();
}

TEST_CASE("CBO generated binding history follows retired roots and retains new child bindings",
          "[cbo][cbo_history_normalization]") {
	const bool stop = GENERATE(false, true);
	const auto columns = GENERATE(idx_t(1), idx_t(64));
	CAPTURE(stop, columns);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto input = [&](idx_t table, idx_t cast) {
		auto plan = RuleConstant(table, 7);
		plan->expressions.clear();
		for (idx_t column = 0; column < columns; column++) {
			auto value = cast == 0   ? Value::INTEGER(int32_t(7 + column))
			             : cast == 1 ? Value::BIGINT(int64_t(7 + column))
			                         : Value(std::to_string(7 + column));
			plan->expressions.push_back(BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(value), LogicalType::INTEGER));
		}
		plan->ResolveOperatorTypes();
		return plan;
	};
	auto left = memo.InsertLogicalPlan(input(1, 0));
	auto right = memo.InsertLogicalPlan(input(2, 1));
	REQUIRE(memo.ResolveGroup(left) != memo.ResolveGroup(right));
	auto parent = [&](idx_t table, GroupId child) {
		auto plan = RuleConstant(table, 42);
		plan->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto left_root = parent(10, left);
	auto right_root = parent(10, right);
	auto retired = memo.GetRepresentativeExpressionId(right_root);
	idx_t generations = 0;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("congruent_root_history");
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(
	        LogicalOperatorType::LOGICAL_PROJECTION,
	        {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)})});
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		generations++;
		auto inputs = context.memo.GetChildGroups(binding.expression);
		auto candidate = RuleConstant(99, 42);
		candidate->children[0] = context.memo.CopyRepresentativePlan(inputs[0]);
		candidate->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(candidate)).snapshot, std::move(inputs));
	};
	auto pattern = rule.pattern;
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	REQUIRE(rules.ApplyRule(retired, id) == NativeRuleResult::COMPLETED);
	REQUIRE(generations == 1);
	auto observe = make_shared_ptr<std::function<void()>>();
	Parser guard_parser(*con.context);
	guard_parser.ParseQuery("SELECT 1+2");
	Planner guard_planner(*con.context);
	guard_planner.CreatePlan(std::move(guard_parser.statements[0]));
	REQUIRE(guard_planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto &guarded = guard_planner.plan->expressions[0]->Cast<BoundFunctionExpression>();
	guarded.BindInfoMutable() = make_uniq<HistoryCopyGuardData>(observe);
	// Read a renamed input so hashing must copy the nested scalar.
	guarded.GetChildrenMutable()[0] =
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0)));
	guard_planner.plan->children[0] = memo.CopyRepresentativePlan(right);
	guard_planner.plan->ResolveOperatorTypes();
	auto guard_group = memo.InsertLogicalPlan(std::move(guard_planner.plan));
	REQUIRE_FALSE(
	    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(guard_group)).RequiresSeparateEvaluation());
	auto left_members = memo.GetLogicalMembersVersion(left);
	auto right_members = memo.GetLogicalMembersVersion(right);
	auto root_members = memo.GetLogicalMembersVersion(right_root);
	*observe = [&]() {
		throw InvalidInputException("reject while staging parent keys");
	};
	REQUIRE_THROWS_WITH(memo.MergeGroups(left, right), Catch::Contains("reject while staging parent keys"));
	*observe = {};
	CHECK(memo.ResolveGroup(left) != memo.ResolveGroup(right));
	CHECK(memo.ResolveExpression(retired) == retired);
	auto reject_retired = [&]() {
		if (memo.ResolveExpression(retired) != retired) {
			throw InvalidInputException("reject after duplicate retirement");
		}
	};
	REQUIRE_THROWS_WITH(memo.MergeGroups(left, right, {}, reject_retired),
	                    Catch::Contains("reject after duplicate retirement"));
	CHECK(memo.GetLogicalMembersVersion(left) == left_members);
	CHECK(memo.GetLogicalMembersVersion(right) == right_members);
	CHECK(memo.GetLogicalMembersVersion(right_root) == root_members);
	CHECK(memo.ResolveExpression(retired) == retired);
	CHECK(memo.ResolveGroup(left) != memo.ResolveGroup(right));
	CHECK(memo.ResolveGroup(left_root) != memo.ResolveGroup(right_root));
	// Interrupt after duplicate retirement, before publishing the rebuilt index.
	for (bool single : {false, true}) {
		CAPTURE(single);
		auto check = [&]() {
			if (memo.ResolveExpression(retired) != retired) {
				throw InterruptException();
			}
		};
		auto child = memo.GetChildGroups(memo.GetRepresentativeExpressionId(left))[0];
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(input(1, 0)).snapshot;
		if (single) {
			REQUIRE_THROWS_MATCHES(
			    memo.InsertEquivalentExpression(right, std::move(snapshot), {child}, {}, nullopt, check),
			    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		} else {
			NativeCandidatePlan candidate;
			candidate.AddExpression(std::move(snapshot), {NativeCandidateInput::ExistingGroup(child)});
			REQUIRE_THROWS_MATCHES(memo.InsertEquivalentPlan(right, std::move(candidate), {}, {}, check),
			                       std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("Interrupted")));
		}
		CHECK(memo.ResolveExpression(retired) == retired);
		CHECK(memo.ResolveGroup(left) != memo.ResolveGroup(right));
		CHECK(memo.ResolveGroup(left_root) != memo.ResolveGroup(right_root));
		CHECK(memo.GetLogicalMembersVersion(left) == left_members);
		CHECK(memo.GetLogicalMembersVersion(right) == right_members);
		CHECK(memo.GetLogicalMembersVersion(right_root) == root_members);
	}
	// A failed rebuild must leave both original hash buckets available for interning.
	const auto groups_before = memo.GetGroupCount();
	const auto members_before = memo.GetExpressionCount();
	const auto version_before = memo.GetVersion();
	CHECK(parent(10, left) == left_root);
	CHECK(parent(10, right) == right_root);
	CHECK(memo.GetGroupCount() == groups_before);
	CHECK(memo.GetExpressionCount() == members_before);
	CHECK(memo.GetVersion() == version_before);
	REQUIRE(rules.ApplyRule(retired, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 1);
	memo.MergeGroups(left, right);
	REQUIRE(memo.ResolveGroup(left_root) == memo.ResolveGroup(right_root));
	auto current = memo.GetRepresentativeExpressionId(left_root);
	REQUIRE(current != retired);
	auto members = memo.GetLogicalGroupExpressions(left_root);
	REQUIRE(std::find(members.begin(), members.end(), retired) == members.end());
	CHECK(memo.ResolveExpression(retired) == current);
	if (stop) {
		auto before_match = budget.GetConsumedWork();
		{
			NativeBindingCursor cursor(memo, current, pattern, budget);
			MemoBinding binding;
			REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
		}
		auto match_work = budget.GetConsumedWork() - before_match;
		auto before_context = budget.GetConsumedWork(SearchWork::CONTEXT);
		{
			SearchBudget::WorkScope scope(budget, match_work + 2);
			REQUIRE_THROWS_AS(rules.ApplyRule(current, id), SearchBudget::WorkLimitReached);
		}
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before_context == 2);
		CHECK(generations == 1);
	}
	auto before_apply = budget.GetConsumedWork(SearchWork::CONTEXT);
	REQUIRE(rules.ApplyRule(current, id) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before_apply <= 64);
	CHECK(generations == 2);
	REQUIRE(rules.ApplyRule(current, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 2);
	auto third = memo.InsertLogicalPlan(input(3, 2));
	auto third_root = parent(10, third);
	auto third_expression = memo.GetRepresentativeExpressionId(third_root);
	memo.MergeGroups(third_root, left_root);
	memo.MergeGroups(third, left);
	CHECK(memo.ResolveExpression(current) == third_expression);
	CHECK(memo.ResolveExpression(retired) == third_expression);
	REQUIRE(rules.ApplyRule(third_expression, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 3);
	auto normalization = memo.GetNormalizationVersion();
	memo.InsertLogicalPlan(RuleConstant(123, 123));
	CHECK(memo.GetNormalizationVersion() == normalization);
	REQUIRE(rules.ApplyRule(third_expression, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 3);
	CHECK_THROWS_WITH(memo.ResolveExpression(GroupExpressionId()), Catch::Contains("Expression ID"));
	con.Rollback();
}

TEST_CASE("CBO promises stop at entry and return deadlines without closing the rule",
          "[cbo][cbo_rule_deadline][cbo_exploration_jobs]") {
	const bool at_entry = GENERATE(false, true);
	CAPTURE(at_entry);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto group = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(group);
	SearchBudget budget(*con.context, 100);
	unique_ptr<SearchBudget::WorkScope> deadline;
	auto expire = [&]() {
		deadline = make_uniq<SearchBudget::WorkScope>(budget, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH,
		                                              idx_t(0));
	};
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("deadline_promise");
	idx_t calls = 0;
	bool retry = false;
	rule.promise = [&](GroupExpressionId, NativeRuleContext &) {
		calls++;
		if (!retry && !at_entry) {
			expire();
		}
		return retry;
	};
	auto id = registry.RegisterRule(std::move(rule));
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (at_entry) {
		expire();
	}
	CHECK(search.ApplyRule(source, id) == NativeRuleResult::BUDGET_EXHAUSTED);
	REQUIRE(deadline);
	CHECK(deadline->IsTimedOut());
	CHECK(calls == (at_entry ? 0 : 1));
	CHECK(budget.GetConsumedWork() == 0);
	CHECK(search.GetRuleTriggers().empty());
	CHECK(search.GetCandidateRecords().empty());
	deadline.reset();
	retry = true;
	REQUIRE(search.ApplyRule(source, id) == NativeRuleResult::COMPLETED);
	CHECK(search.GetCandidateRecords().size() == 1);
}

TEST_CASE("CBO binding enumeration observes deadlines after its last callback",
          "[cbo][cbo_rule_deadline][cbo_expression_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	SearchBudget budget(*con.context, 100);
	unique_ptr<SearchBudget::WorkScope> deadline;
	idx_t calls = 0;
	auto pattern = RegistryConstantRule("deadline_binding").pattern;
	auto result = NativeRuleAdapter::EnumerateBindings(
	    memo, memo.GetRepresentativeExpressionId(root), pattern, budget, [&](const MemoBinding &) {
		    calls++;
		    deadline = make_uniq<SearchBudget::WorkScope>(budget, nullopt,
		                                                  SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(0));
		    return true;
	    });
	REQUIRE(deadline);
	CHECK(deadline->IsTimedOut());
	CHECK(result == MemoMatchResult::BUDGET_EXHAUSTED);
	CHECK(calls == 1);
	CHECK(budget.GetConsumedWork() == 4);
}

TEST_CASE("CBO binding reads resume after a deadline without replaying the root",
          "[cbo][cbo_rule_deadline][cbo_expression_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto source = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(source)[0];
	SearchBudget budget(*con.context, 100);
	unique_ptr<SearchBudget::WorkScope> deadline;
	vector<GroupId> reads;
	NativeBindingCursor cursor(memo, source, RegistryConstantRule("deadline_reads").pattern, budget, 1000,
	                           [&](GroupId group, bool) {
		                           reads.push_back(group);
		                           if (reads.size() == 1) {
			                           deadline = make_uniq<SearchBudget::WorkScope>(
			                               budget, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(0));
		                           }
	                           });
	MemoBinding binding;
	REQUIRE(cursor.Next(binding) == MemoBindingResult::BUDGET_EXHAUSTED);
	REQUIRE(deadline);
	CHECK(deadline->IsTimedOut());
	CHECK(reads == vector<GroupId> {root});
	deadline.reset();
	REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
	CHECK(binding.expression == source);
	CHECK(cursor.Next(binding) == MemoBindingResult::EXHAUSTED);
	CHECK(reads == vector<GroupId> {root, child, child});
	CHECK(budget.GetConsumedWork() == 4);
}

TEST_CASE("CBO expression binding selects the scheduled expression after group merge",
          "[cbo][cbo_expression_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto first = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto other = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto selected = memo.GetRepresentativeExpressionId(other);
	memo.MergeGroups(first, other);
	SearchBudget budget(*con.context, 1000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	NativeBindingCursor cursor(memo, selected, pattern, budget);
	MemoBinding binding;
	REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
	REQUIRE(binding.expression == selected);
	// One visit and one output per node. A scheduled root needs no member enumeration.
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) == 4);
	REQUIRE(memo.ResolveGroup(binding.group) == memo.ResolveGroup(first));
	REQUIRE(cursor.Next(binding) == MemoBindingResult::EXHAUSTED);
}

TEST_CASE("CBO expression binding enumerates child alternatives without sibling roots",
          "[cbo][cbo_expression_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto left = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto l1 = memo.GetRepresentativeExpressionId(left);
	auto left_other = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto l2 = memo.GetRepresentativeExpressionId(left_other);
	memo.MergeGroups(left, left_other);
	auto right = memo.InsertLogicalPlan(RuleConstant(3, 9));
	auto r1 = memo.GetRepresentativeExpressionId(right);
	auto right_other = memo.InsertLogicalPlan(RuleConstant(4, 9));
	auto r2 = memo.GetRepresentativeExpressionId(right_other);
	memo.MergeGroups(right, right_other);
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(3, 9)));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto other = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(3, 9), RuleConstant(1, 7)));
	memo.MergeGroups(root, other, {1, 0});
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	auto pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	SearchBudget budget(*con.context, 1000);
	NativeBindingCursor cursor(memo, expression, pattern, budget);
	vector<pair<GroupExpressionId, GroupExpressionId>> expected {{l1, r1}, {l1, r2}, {l2, r1}, {l2, r2}};
	MemoBinding binding;
	for (auto &entry : expected) {
		REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
		REQUIRE(binding.expression == expression);
		REQUIRE(binding.children[0].expression == entry.first);
		REQUIRE(binding.children[1].expression == entry.second);
	}
	REQUIRE(cursor.Next(binding) == MemoBindingResult::EXHAUSTED);
}

TEST_CASE("CBO expression binding rejects physical and opaque roots", "[cbo][cbo_expression_binding]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto expression = memo.GetRepresentativeExpressionId(root);
	PhysicalExpressionDescriptor descriptor;
	descriptor.origin = expression;
	descriptor.implementation = PhysicalOperatorId(1);
	descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
	auto physical = memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(expression));
	SearchBudget budget(*con.context, 1000);
	auto pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	SECTION("physical root") {
		REQUIRE_THROWS(NativeBindingCursor(memo, physical->expression, pattern, budget));
	}
	SECTION("opaque root") {
		REQUIRE_THROWS(NativeBindingCursor(memo, expression, MemoPattern::CreateGroupPattern(), budget));
	}
}

TEST_CASE("CBO exploration waits for child closure before parent transformation", "[cbo][cbo_exploration_jobs]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto child = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(memo.CopyRepresentativePlan(child));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	NativeRuleRegistry registry;
	bool parent_ran = false;
	bool parent_before_child = false;
	NativeRuleDefinition parent;
	parent.name = "observe_child_closure";
	parent.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	parent.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		parent_ran = true;
		parent_before_child |= context.memo.GetLogicalGroupExpressions(child).size() != 2;
		return false;
	};
	parent.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(parent));
	registry.RegisterRule(RegistryConstantRule("child_alternative"));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 1);
	REQUIRE(memo.GetLogicalGroupExpressions(child).size() == 2);
	REQUIRE(parent_ran);
	REQUIRE_FALSE(parent_before_child);
}

TEST_CASE("CBO exploration state follows logical epochs and session ownership", "[cbo][cbo_exploration_jobs]") {
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	MemoSearchRegistry states(memo);
	MemoSearchRegistry other(memo);
	REQUIRE_THROWS(states.SetState(root, MemoState::EXPLORED));
	states.SetState(root, MemoState::EXPLORING);
	states.SetState(expression, MemoState::EXPLORING);
	states.SetState(expression, MemoState::EXPLORED);
	states.SetState(root, MemoState::EXPLORED);
	REQUIRE_THROWS(states.SetState(root, MemoState::EXPLORING));
	REQUIRE(other.GetState(root) == MemoState::UNEXPLORED);
	REQUIRE(other.GetState(expression) == MemoState::UNEXPLORED);
	PhysicalExpressionDescriptor physical;
	physical.origin = expression;
	physical.implementation = PhysicalOperatorId(1);
	physical.op = make_shared_ptr<TestPhysicalOperator>(physical.implementation);
	REQUIRE(memo.InsertPhysicalExpression(std::move(physical), memo.GetChildGroups(expression)));
	REQUIRE(states.GetState(root) == MemoState::EXPLORED);
	REQUIRE(states.GetState(expression) == MemoState::EXPLORED);
	memo.InsertEquivalentExpression(root, RuleConstantSnapshot(2, 42), memo.GetChildGroups(expression));
	REQUIRE(states.GetState(root) == MemoState::UNEXPLORED);
	REQUIRE(states.GetState(expression) == MemoState::UNEXPLORED);
	states.SetState(root, MemoState::EXPLORING);
	states.Clear();
	REQUIRE(states.GetState(root) == MemoState::UNEXPLORED);
}

TEST_CASE("CBO local exploration proof preserves only explored state across unrelated changes",
          "[cbo][cbo_exploration_jobs][cbo_local_group_completion]") {
	const bool global = GENERATE(false, true);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	MemoSearchRegistry states(memo);
	MemoSearchRegistry other(memo);
	states.SetState(root, MemoState::EXPLORING);
	states.SetState(expression, MemoState::EXPLORING);
	states.CompleteExploration(expression, global);
	states.CompleteExploration(root, global);
	for (auto state : {MemoState::IMPLEMENTING, MemoState::IMPLEMENTED}) {
		states.SetState(expression, state);
		states.SetState(root, state);
	}
	states.SetState(root, MemoState::OPTIMIZING);
	states.SetState(root, MemoState::OPTIMIZED);
	memo.InsertLogicalPlan(RuleConstant(90, 117));
	auto expected = global ? MemoState::UNEXPLORED : MemoState::EXPLORED;
	CHECK(states.GetState(root) == expected);
	CHECK(states.GetState(expression) == expected);
	CHECK(other.GetState(root) == MemoState::UNEXPLORED);
	CHECK(other.GetState(expression) == MemoState::UNEXPLORED);
	if (!global) {
		states.SetState(root, MemoState::IMPLEMENTING);
		states.SetState(expression, MemoState::IMPLEMENTING);
		CHECK(states.GetState(root) == MemoState::IMPLEMENTING);
		CHECK(states.GetState(expression) == MemoState::IMPLEMENTING);
	}
	memo.InsertEquivalentExpression(root, RuleConstantSnapshot(2, 42), memo.GetChildGroups(expression));
	CHECK(states.GetState(root) == MemoState::UNEXPLORED);
	CHECK(states.GetState(expression) == MemoState::UNEXPLORED);
	states.SetState(root, MemoState::EXPLORING);
	states.CompleteExploration(root, false);
	states.Clear();
	CHECK(states.GetState(root) == MemoState::UNEXPLORED);
	CHECK(states.GetState(expression) == MemoState::UNEXPLORED);
}

TEST_CASE("CBO logical candidate declarations cover built-in transforms regardless of registration order",
          "[cbo][cbo_root_rule_dispatch][cbo_transform_set]") {
	using namespace cbo;
	NativeRuleRegistry registry;
	RegisterNativeImplementationRules(registry);
	RegisterNativeCommonSubExpressionRules(registry);
	RegisterNativePartitionedExecutionRules(registry);
	RegisterNativeCompressionRules(registry);
	RegisterNativeFilterRules(registry);
	RegisterNativeScanRules(registry);
	RegisterNativeLimitRules(registry);
	RegisterNativeTopNRules(registry);
	RegisterNativeJoinRules(registry);
	RegisterNativeSetOperationRules(registry);
	RegisterNativeAggregateRules(registry);
	RegisterNativeRowNumberRules(registry);
	registry.Freeze();
	const auto count = registry.GetRuleCount();
	// The two ordered sample variants retain reserved IDs but share their base implementation rules.
	const auto registered = count + registry.Implementations().size();
	REQUIRE(registered + 2 == idx_t(TransformId::BUILTIN_COUNT));
	TransformSet stage;
	for (idx_t i = 0; i < idx_t(TransformId::BUILTIN_COUNT); i++) {
		stage.Include(TransformId(i));
	}
	for (idx_t t = 0; t < 256; t++) {
		const auto root = LogicalOperatorType(t);
		const auto declarations = LogicalCandidates(root);
		vector<idx_t> expected;
		for (idx_t i = 0; i < count; i++) {
			const auto &rule = registry.GetExplorationRule(RuleId(i));
			REQUIRE(rule.id);
			bool matches = false;
			for (idx_t arity = 0; arity <= 5; arity++) {
				matches |=
				    (rule.root_types.empty() || rule.root_types.count(root)) && rule.pattern.CanMatchRoot(root, arity);
			}
			if (matches) {
				expected.push_back(idx_t(*rule.id));
			}
		}
		std::sort(expected.begin(), expected.end());
		vector<idx_t> actual;
		for (auto id : registry.ExplorationCandidates(root, stage)) {
			actual.push_back(idx_t(*registry.GetExplorationRule(id).id));
		}
		CAPTURE(t);
		CHECK(actual == expected);
		for (const auto &rule : registry.Implementations()) {
			REQUIRE(rule.id);
			bool matches = false;
			for (idx_t arity = 0; arity <= 5; arity++) {
				matches |= rule.pattern.CanMatchRoot(root, arity);
			}
			if (!rule.pattern.ExactRoot()) {
				switch (rule.definition->implementation) {
				case NativePhysicalImplementation::COLUMN_DATA_SCAN:
					matches = root == LogicalOperatorType::LOGICAL_CTE_REF ||
					          root == LogicalOperatorType::LOGICAL_CHUNK_GET ||
					          root == LogicalOperatorType::LOGICAL_EXPRESSION_GET;
					break;
				case NativePhysicalImplementation::BLOCKWISE_NL_JOIN:
					matches = root == LogicalOperatorType::LOGICAL_COMPARISON_JOIN ||
					          root == LogicalOperatorType::LOGICAL_ANY_JOIN;
					break;
				default:
					FAIL("Missing wildcard transform root contract");
				}
			}
			CAPTURE(rule.name);
			CHECK(declarations.Contains(*rule.id) == matches);
		}
	}
}

TEST_CASE("CBO exploration reuses immutable root dispatch while respecting local scopes and stage masks",
          "[cbo][cbo_exploration_jobs][cbo_root_rule_dispatch]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 1));
	NativeRuleRegistry registry;
	idx_t calls = 0;
	idx_t matches = 0;
	NativeRuleDefinition matching;
	matching.name = "root_dispatch_projection";
	matching.compatible = [&](optional<cbo::TransformId>) {
		matches++;
		return true;
	};
	matching.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	matching.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                      {MemoPattern::CreateGroupPattern()});
	matching.legal = [&](const MemoBinding &, NativeRuleContext &) {
		if (!calls) {
			CHECK(matches == 1);
		}
		calls++;
		return false;
	};
	matching.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto rule = registry.RegisterRule(std::move(matching));
	for (idx_t i = 0; i < 64; i++) {
		NativeRuleDefinition other;
		other.name = "root_dispatch_filter_" + to_string(i);
		other.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		other.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
		                                                   {MemoPattern::CreateGroupPattern()});
		other.legal = [](const MemoBinding &, NativeRuleContext &) {
			return false;
		};
		other.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		};
		registry.RegisterRule(std::move(other));
	}
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(calls == 1);
	auto second = memo.InsertLogicalPlan(RuleConstant(2, 2));
	auto start = budget.GetConsumedWork(SearchWork::CONTEXT);
	REQUIRE(search.Explore(second) == SchedulerResult::COMPLETED);
	CHECK(calls == 2);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - start < registry.GetRuleCount());
	auto third = memo.InsertLogicalPlan(RuleConstant(3, 3));
	start = budget.GetConsumedWork(SearchWork::CONTEXT);
	{
		SearchBudget::WorkScope local(budget, 10000);
		REQUIRE(search.Explore(third) == SchedulerResult::COMPLETED);
	}
	CHECK(calls == 3);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - start < registry.GetRuleCount());
	auto enabled = search.GetEnabledExplorationRules();
	enabled[0] = false;
	auto &jobs = search.GetMemoSearch();
	auto sparse = jobs.SelectExplorationRules(vector<RuleId> {RuleId(0)});
	REQUIRE(sparse.size() == registry.GetRuleCount());
	CHECK(sparse[0]);
	CHECK(std::count(sparse.begin(), sparse.end(), true) == 1);
	CHECK_THROWS_MATCHES(
	    jobs.SelectExplorationRules(vector<RuleId> {RuleId(0), RuleId(0)}), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("unique exploration rule IDs")));
	CHECK_THROWS_MATCHES(
	    jobs.SelectExplorationRules(vector<RuleId> {RuleId(sparse.size())}), std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("unique exploration rule IDs")));
	jobs.Prepare(99, enabled);
	auto fourth = memo.InsertLogicalPlan(RuleConstant(4, 4));
	SearchScheduler disabled(budget);
	jobs.ScheduleExploration(disabled, fourth);
	REQUIRE(disabled.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 3);
	enabled[0] = true;
	jobs.Prepare(100, enabled);
	auto fifth = memo.InsertLogicalPlan(RuleConstant(5, 5));
	SearchScheduler reenabled(budget);
	jobs.ScheduleExploration(reenabled, fifth);
	REQUIRE(reenabled.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 4);
	// A direct application has no dispatch match to reuse.
	auto before = matches;
	auto direct = memo.InsertLogicalPlan(RuleConstant(6, 6));
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(direct), rule) == NativeRuleResult::COMPLETED);
	CHECK(matches == before + 1);
	CHECK(calls == 5);

	// A caller-supplied mask cannot enable a rule excluded by the statement policy.
	NativeRulePolicy policy;
	policy.enabled = false;
	NativeRuleSearch restricted(optimizer, memo, budget, registry, policy);
	auto &restricted_jobs = restricted.GetMemoSearch();
	restricted_jobs.Prepare(101, sparse);
	CHECK_FALSE(restricted_jobs.HasExplorationRules());
	CHECK_FALSE(restricted_jobs.GetExplorationRules()[rule.index]);
	auto excluded = memo.InsertLogicalPlan(RuleConstant(7, 7));
	SearchScheduler blocked(budget);
	restricted_jobs.ScheduleExploration(blocked, excluded);
	REQUIRE(blocked.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(restricted.ApplyRule(memo.GetRepresentativeExpressionId(excluded), rule) == NativeRuleResult::COMPLETED);
	CHECK(matches == before + 1);
	CHECK(calls == 5);
}

TEST_CASE("CBO dispatch keeps shared aggregate eligibility local to each join",
          "[cbo][cbo_exploration_jobs][cbo_root_rule_dispatch]") {
	const bool eligible_first = GENERATE(false, true);
	const bool cached = GENERATE(false, true);
	CAPTURE(eligible_first, cached);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE a(k BIGINT)"));
	con.BeginTransaction();
	const string grouped = "(SELECT k,count(*) FROM a GROUP BY k)";
	const string eligible = "SELECT l.k FROM " + grouped + " l JOIN " + grouped + " r ON l.k=r.k";
	const string plain = "SELECT l.k FROM a l JOIN a r ON l.k=r.k";
	Parser parser(*con.context);
	parser.ParseQuery(eligible_first ? eligible + " UNION ALL " + plain : plain + " UNION ALL " + eligible);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Optimizer optimizer(*planner.binder, *con.context);
	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	const auto &branches = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	REQUIRE(branches.size() == 2);
	auto join = [&](idx_t i) {
		auto project = memo.GetRepresentativeExpressionId(branches[i]);
		return memo.GetRepresentativeExpressionId(memo.GetChildGroups(project).at(0));
	};
	const auto expected = join(!eligible_first);
	REQUIRE(MemoPattern::MatchesSharedRoot(memo, expected));
	REQUIRE_FALSE(MemoPattern::MatchesSharedRoot(memo, join(eligible_first)));
	NativeRuleRegistry registry;
	NativeRuleDefinition observer;
	observer.name = "observe_shared_join";
	observer.dependency = NativeRuleDependency::BINDING_REGION;
	observer.pattern = MemoPattern::CreateSharedAggregatePattern();
	observer.root_types.insert(LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	vector<GroupExpressionId> calls;
	observer.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		calls.push_back(binding.expression);
		return false;
	};
	observer.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(observer));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (cached) {
		REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	} else {
		SearchBudget::WorkScope local(budget, 10000);
		REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	}
	REQUIRE(calls.size() == 1);
	CHECK(calls[0] == expected);
	con.Rollback();
}

TEST_CASE("CBO exploration rule dispatch resumes across stage work stops",
          "[cbo][cbo_exploration_jobs][cbo_root_rule_dispatch]") {
	const auto scenario = GENERATE(0, 1, 2, 3);
	const bool all_match = scenario != 0;
	const bool change_revision = scenario >= 2;
	const bool after_dispatch = scenario == 3;
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	vector<idx_t> calls;
	vector<idx_t> expected;
	// These match the root shape but never dispatch a transform. Revalidation must cross the entire prefix.
	if (after_dispatch) {
		for (idx_t i = 0; i < 64; i++) {
			auto rule = RegistryConstantRule("ineligible_prefix_" + to_string(i));
			rule.root_predicate = [](const LogicalOperator &) {
				return false;
			};
			registry.RegisterRule(std::move(rule));
		}
	}
	for (idx_t i = 0; i <= 80; i++) {
		auto rule = RegistryConstantRule("bounded_dispatch_" + to_string(i));
		if (after_dispatch) {
			rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		}
		if (all_match || i == 80) {
			expected.push_back(i);
			rule.legal = [&, i](const MemoBinding &, NativeRuleContext &) {
				calls.push_back(i);
				return false;
			};
		} else {
			rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
			                                                  {MemoPattern::CreateGroupPattern()});
		}
		registry.RegisterRule(std::move(rule));
	}
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	idx_t stops = 0;
	bool inserted = false;
	const idx_t max_slices = after_dispatch ? 128 : 32;
	for (idx_t i = 0; i < max_slices && result != SchedulerResult::COMPLETED; i++) {
		const idx_t slice = after_dispatch && i == 0 ? 640 : 48;
		{
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			const auto before = budget.GetConsumedWork();
			result = scheduler.ExecuteTasks();
			CHECK(budget.GetConsumedWork() - before <= slice);
			if (result == SchedulerResult::BUDGET_EXHAUSTED) {
				REQUIRE(scope.IsSearchStopped());
				stops++;
			}
		}
		if (!change_revision || inserted) {
			continue;
		}
		const auto dispatched = std::count_if(events.begin(), events.end(), [](const SearchEvent &event) {
			return event.key.type == SearchTaskType::TRANSFORM && event.type == SearchEventType::CREATED;
		});
		if (dispatched) {
			if (after_dispatch) {
				REQUIRE(idx_t(dispatched) == expected.size());
				REQUIRE_FALSE(calls.empty());
				REQUIRE(calls.size() < expected.size());
			} else {
				REQUIRE(calls.empty());
			}
			REQUIRE(memo.InsertLogicalPlan(RuleConstant(2, 99)) != root);
			inserted = true;
		}
	}
	CHECK((stops > 0) == all_match);
	CHECK(inserted == change_revision);
	REQUIRE(result == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(calls == expected);
}

TEST_CASE("CBO exploration resumes wide dependency dispatch after stage budget stops",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_wide_exploration_dispatch]") {
	const bool wide_group = GENERATE(false, true);
	const bool global = GENERATE(false, true);
	CAPTURE(wide_group, global);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const idx_t width = 65;
	GroupId root;
	if (wide_group) {
		root = memo.InsertLogicalPlan(RuleConstant(1, 42));
		const auto expression = memo.GetRepresentativeExpressionId(root);
		for (idx_t i = 1; i < width; i++) {
			auto plan = RuleConstant(i + 1, 42);
			plan->expressions[0] = BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value(string(i, '0') + "42")), LogicalType::INTEGER);
			plan->ResolveOperatorTypes();
			memo.InsertEquivalentExpression(root, NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot,
			                                memo.GetChildGroups(expression));
		}
		REQUIRE(memo.GetLogicalGroupExpressions(root).size() == width);
	} else {
		vector<unique_ptr<LogicalOperator>> children;
		for (idx_t i = 0; i < width; i++) {
			children.push_back(RuleConstant(i + 1, NumericCast<int32_t>(i)));
		}
		auto plan = make_uniq<LogicalSetOperation>(TableIndex(width + 1), 1, std::move(children),
		                                           LogicalOperatorType::LOGICAL_UNION, true);
		plan->ResolveOperatorTypes();
		root = memo.InsertLogicalPlan(std::move(plan));
		REQUIRE(memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).size() == width);
	}
	unordered_set<idx_t> visited;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("observe_wide_dispatch");
	rule.dependency = global ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_LAYOUTS;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		visited.insert(binding.expression.index);
		return false;
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	const idx_t slice = 48;
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < 100 && result != SchedulerResult::COMPLETED; i++) {
		SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		result = scheduler.ExecuteTasks();
		CHECK(budget.GetConsumedWork() - before <= slice);
		if (result == SchedulerResult::BUDGET_EXHAUSTED) {
			REQUIRE(scope.IsSearchStopped());
		}
	}
	REQUIRE(result == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(visited.size() == width);
}

TEST_CASE("CBO validates wide local exploration proofs across budget stops",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_wide_exploration_dispatch]") {
	const bool change_dependency = GENERATE(false, true);
	CAPTURE(change_dependency);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	vector<GroupId> sources;
	map<idx_t, GroupPropertyVersion> dependencies;
	for (idx_t i = 0; i < 65; i++) {
		auto source = memo.InsertLogicalPlan(RuleConstant(i + 10, NumericCast<int32_t>(i)));
		sources.push_back(source);
		dependencies.emplace(source.index, memo.GetLogicalPropertiesVersion(source));
	}
	REQUIRE(dependencies.size() == 65);
	SearchBudget budget(*con.context, 1000);
	MemoSearchRegistry states(memo, budget);
	states.SetState(root, MemoState::EXPLORING);
	states.CompleteExploration(root, false, std::move(dependencies));
	{
		SearchBudget::WorkScope scope(budget, 1);
		REQUIRE_THROWS_AS(states.GetState(root), SearchBudget::WorkLimitReached);
	}
	auto state = MemoState::UNEXPLORED;
	for (idx_t i = 0; i < 4 && state != MemoState::EXPLORED; i++) {
		{
			SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			state = states.GetState(root);
			if (i == 0) {
				REQUIRE(scope.IsSearchStopped());
			}
		}
		if (i == 0 && change_dependency) {
			const auto source = sources.front();
			const auto expression = memo.GetRepresentativeExpressionId(source);
			auto alternate = RuleConstant(500, 0);
			alternate->expressions[0] = BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value("0")), LogicalType::INTEGER);
			alternate->ResolveOperatorTypes();
			const auto before = memo.GetLogicalPropertiesVersion(source);
			memo.InsertEquivalentExpression(source,
			                                NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
			                                memo.GetChildGroups(expression));
			REQUIRE_FALSE(before == memo.GetLogicalPropertiesVersion(source));
		}
	}
	CHECK(state == (change_dependency ? MemoState::UNEXPLORED : MemoState::EXPLORED));
	if (!change_dependency) {
		map<idx_t, GroupPropertyVersion> copied;
		optional_idx next_dependency;
		bool complete = false;
		for (idx_t i = 0; i < 4 && !complete; i++) {
			SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			complete = states.AppendExplorationDependencies(root, copied, next_dependency);
			if (!complete) {
				REQUIRE(scope.IsSearchStopped());
			}
		}
		REQUIRE(complete);
		REQUIRE(copied.size() == sources.size());
		for (auto source : sources) {
			CHECK(copied.at(source.index) == memo.GetLogicalPropertiesVersion(source));
		}
	}
}

TEST_CASE("CBO rooted exploration excludes unrelated Memo groups", "[cbo][cbo_exploration_jobs]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto unrelated = memo.InsertLogicalPlan(RuleConstant(9, 99));
	NativeRuleRegistry registry;
	registry.RegisterRule(RegistryConstantRule("root_alternative"));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	REQUIRE(memo.GetLogicalGroupExpressions(unrelated).size() == 1);
	REQUIRE_FALSE(search.GetRuleTriggers().empty());
	for (auto &trigger : search.GetRuleTriggers()) {
		REQUIRE(trigger.group != unrelated);
	}
	auto triggered = search.GetRuleTriggers().size();
	auto work = budget.GetConsumedWork();
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(search.GetRuleTriggers().size() == triggered);
	REQUIRE(budget.GetConsumedWork() == work);
	REQUIRE(search.Explore(unrelated) == SchedulerResult::COMPLETED);
	REQUIRE(search.GetRuleTriggers().size() > triggered);
	bool visited_unrelated = false;
	for (auto &trigger : search.GetRuleTriggers()) {
		visited_unrelated |= trigger.group == unrelated;
	}
	REQUIRE(visited_unrelated);
}

TEST_CASE("CBO stale transformation jobs wait for the new epoch child closure", "[cbo][cbo_review_r3]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto original = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto insert = RegistryConstantRule("insert_before_observer");
	insert.dependency = NativeRuleDependency::MEMO_VERSION;
	insert.legal = [root, original](const MemoBinding &binding, NativeRuleContext &context) {
		return binding.expression == original && context.memo.GetLogicalGroupExpressions(root).size() == 1;
	};
	registry.RegisterRule(std::move(insert));
	optional_ptr<NativeRuleSearch> active;
	bool unclosed_child = false;
	auto observer = RegistryConstantRule("observe_current_epoch");
	observer.dependency = NativeRuleDependency::MEMO_VERSION;
	observer.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		if (binding.expression == original) {
			for (auto child : context.memo.GetChildGroups(original)) {
				unclosed_child |= active->GetMemoSearch().GetState(child) < MemoState::EXPLORED;
			}
		}
		return false;
	};
	auto observe_id = registry.RegisterRule(std::move(observer));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	active = search;
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	idx_t observed = 0;
	for (const auto &trigger : search.GetRuleTriggers()) {
		if (trigger.rule == observe_id && trigger.expression == original) {
			CHECK(trigger.memo_version == memo.GetVersion());
			CHECK(trigger.completed);
			observed++;
		}
	}
	CHECK(observed == 1);
	CHECK_FALSE(unclosed_child);
	REQUIRE_FALSE(budget.IsExhausted());
}

TEST_CASE("CBO expression exploration schedules only compatible rule roots", "[cbo][cbo_review_r3]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	NativeRuleRegistry registry;
	for (idx_t i = 0; i < 96; i++) {
		auto rule = RegistryConstantRule("unmatched_filter_" + std::to_string(i));
		rule.option = nullopt;
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
		                                                  {MemoPattern::CreateGroupPattern()});
		registry.RegisterRule(std::move(rule));
	}
	auto observer = RegistryConstantRule("matched_projection");
	observer.option = nullopt;
	observer.legal = [](const MemoBinding &, NativeRuleContext &) {
		return false;
	};
	auto observer_id = registry.RegisterRule(std::move(observer));
	SearchBudget budget(*con.context, 500);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE_FALSE(budget.IsExhausted());
	REQUIRE(search.GetRuleTriggers().size() == 1);
	REQUIRE(search.GetRuleTriggers()[0].rule == observer_id);
	REQUIRE(search.GetRuleTriggers()[0].expression == memo.GetRepresentativeExpressionId(root));
}

TEST_CASE("CBO native order preparation preserves order consumers and optimizer policy",
          "[cbo][cbo_normalize][cbo_a58_redundant_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rule_order(k INTEGER, v INTEGER); "
	                          "INSERT INTO rule_order VALUES (1,10),(1,20),(2,30)"));
	vector<string> queries {"SELECT DISTINCT k FROM (SELECT * FROM rule_order ORDER BY v DESC)",
	                        "SELECT DISTINCT ON(k) v FROM (SELECT * FROM rule_order ORDER BY v DESC)",
	                        "SELECT sum(v) FROM (SELECT * FROM rule_order ORDER BY v DESC)",
	                        "SELECT first(v) FROM (SELECT * FROM rule_order ORDER BY v DESC)",
	                        "SELECT DISTINCT k FROM (SELECT * FROM rule_order ORDER BY v DESC LIMIT 2)",
	                        "SELECT row_number() OVER () FROM (SELECT * FROM rule_order ORDER BY v DESC)",
	                        "SELECT k FROM (SELECT * FROM rule_order ORDER BY v DESC) ORDER BY k"};
	vector<idx_t> enabled_orders {0, 1, 0, 1, 1, 1, 1};
	for (idx_t policy = 0; policy < 3; policy++) {
		REQUIRE_NO_FAIL(con.Query(policy == 2 ? "SET enable_optimizer=false" : "SET enable_optimizer=true"));
		REQUIRE_NO_FAIL(
		    con.Query(policy == 1 ? "SET disabled_optimizers='redundant_order'" : "SET disabled_optimizers=''"));
		for (idx_t query = 0; query < queries.size(); query++) {
			INFO("policy " << policy << " query " << queries[query]);
			con.context->RunFunctionInTransaction([&]() {
				Parser parser(*con.context);
				parser.ParseQuery(queries[query]);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				planner.plan->ResolveOperatorTypes();
				auto bindings = planner.plan->GetColumnBindings();
				auto types = planner.plan->types;
				auto count_orders = [](const LogicalOperator &root) {
					idx_t count = 0;
					vector<reference<const LogicalOperator>> pending {root};
					while (!pending.empty()) {
						auto &op = pending.back().get();
						pending.pop_back();
						count += op.type == LogicalOperatorType::LOGICAL_ORDER_BY;
						for (auto &child : op.children) {
							pending.emplace_back(*child);
						}
					}
					return count;
				};
				REQUIRE(count_orders(*planner.plan) == (query == 6 ? 2 : 1));
				auto native_plan = planner.plan->Copy(*con.context);
				RemoveRedundantOrder native;
				native.Optimize(native_plan);
				REQUIRE(count_orders(*native_plan) == enabled_orders[query]);
				Optimizer optimizer(*planner.binder, *con.context);
				SearchBudget budget(*con.context, 0);
				auto normalized = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
				CHECK(count_orders(*normalized) == (policy == 0 ? enabled_orders[query] : (query == 6 ? 2 : 1)));
				REQUIRE(normalized->GetColumnBindings() == bindings);
				REQUIRE(normalized->types == types);
				REQUIRE(budget.GetConsumedWork() == 0);
				REQUIRE_FALSE(budget.IsExhausted());
			});
		}
	}
}

TEST_CASE("CBO statistics-dependent generation ignores unrelated inserts and follows nested aliases",
          "[cbo][cbo_rules][cbo_a58_statistics_dependency]") {
	auto cte = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto donor = memo.InsertLogicalPlan(RuleConstant(90, 1));
	auto plan = RuleConstant(3, 1);
	GroupId root;
	GroupId nested;
	if (cte) {
		plan->children[0] = make_uniq<LogicalCTERef>(
		    TableIndex(2), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
		auto owner = memo.InsertLogicalPlan(make_uniq<LogicalMaterializedCTE>("dependency_cte", TableIndex(77), 1,
		                                                                      RuleConstant(1, 1), std::move(plan),
		                                                                      CTEMaterialize::CTE_MATERIALIZE_ALWAYS));
		auto inputs = memo.GetChildGroups(memo.GetRepresentativeExpressionId(owner));
		nested = inputs[0];
		root = inputs[1];
	} else {
		auto middle = RuleConstant(2, 1);
		middle->children[0] = RuleConstant(1, 1);
		plan->children[0] = std::move(middle);
		root = memo.InsertLogicalPlan(std::move(plan));
		auto input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
		nested = memo.GetChildGroups(memo.GetRepresentativeExpressionId(input))[0];
	}
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	idx_t generations = 0;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("statistics_dependent_generation");
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.legal = [expression](const MemoBinding &binding, NativeRuleContext &) {
		return binding.expression == expression;
	};
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		generations++;
		auto inputs = context.memo.GetChildGroups(binding.expression);
		auto candidate = RuleConstant(4, 1);
		auto &input =
		    context.memo.GetOperatorSnapshot(context.memo.GetRepresentativeExpressionId(inputs[0])).GetOperator();
		candidate->children[0] =
		    make_uniq<LogicalEmptyResult>(input.types, context.memo.GetOriginalOutputBindings(inputs[0]));
		candidate->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(candidate)).snapshot, std::move(inputs));
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	auto initial_expressions = memo.GetExpressionCount();
	{
		SearchBudget::WorkScope scope(budget, 8);
		REQUIRE_THROWS_AS(rules.ApplyRule(expression, id), SearchBudget::WorkLimitReached);
	}
	CHECK(generations == 0);
	CHECK(memo.GetExpressionCount() == initial_expressions);
	REQUIRE(rules.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	REQUIRE(generations == 1);
	REQUIRE(rules.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 1);
	memo.InsertLogicalPlan(RuleConstant(100, 99));
	REQUIRE(rules.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 1);
	REQUIRE(memo.ResolveGroup(nested) != memo.ResolveGroup(donor));
	memo.MergeGroups(donor, nested);
	REQUIRE(memo.ResolveGroup(nested) == donor);
	REQUIRE(memo.ResolveGroup(child) == child);
	REQUIRE(rules.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 2);
	REQUIRE(rules.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(generations == 2);
	con.Rollback();
}

TEST_CASE("CBO region binding history follows changes to an opaque input operator type",
          "[cbo][cbo_rules][cbo_exploration_closure][cbo_region_binding_history]") {
	const bool changes_type = GENERATE(false, true);
	CAPTURE(changes_type);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = [](unique_ptr<LogicalOperator> child) {
		auto result = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		result->children.push_back(std::move(child));
		result->ResolveOperatorTypes();
		return result;
	};
	auto projection = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto input = memo.InsertLogicalPlan(filter(memo.CopyRepresentativePlan(projection)));
	auto parent = [&](idx_t table, GroupId child) {
		auto plan = RuleConstant(table, 42);
		plan->children[0] = memo.CopyRepresentativePlan(child);
		return memo.InsertLogicalPlan(std::move(plan));
	};
	auto root = parent(3, input);
	auto head = memo.GetRepresentativeExpressionId(root);
	REQUIRE(memo.GetChildGroups(head) == vector<GroupId> {input});
	auto donor = projection;
	if (!changes_type) {
		donor = memo.InsertLogicalPlan(filter(RuleConstant(2, 7)));
	}
	REQUIRE(donor != input);

	// This merge will also retire a duplicate expression and trigger history normalization.
	parent(4, input);
	parent(4, donor);
	vector<LogicalOperatorType> seen;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("opaque_input_root_type");
	rule.dependency = NativeRuleDependency::BINDING_REGION;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		if (binding.expression != head) {
			return false;
		}
		REQUIRE(binding.children.size() == 1);
		REQUIRE_FALSE(binding.children[0].expression.IsValid());
		auto representative = context.memo.GetRepresentativeExpressionId(binding.children[0].group);
		seen.push_back(context.memo.GetOperatorSnapshot(representative).GetOperator().type);
		return seen.back() == LogicalOperatorType::LOGICAL_PROJECTION;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto input = binding.children[0].group;
		auto candidate = RuleConstant(99, 42);
		candidate->children[0] = context.memo.CopyRepresentativePlan(input);
		candidate->ResolveOperatorTypes();
		REQUIRE(emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(candidate)).snapshot, {input}));
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	vector<LogicalOperatorType> expected {LogicalOperatorType::LOGICAL_FILTER};
	REQUIRE(seen == expected);
	memo.InsertLogicalPlan(RuleConstant(90, 117));
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(seen == expected);

	const auto normalization = memo.GetNormalizationVersion();
	memo.MergeGroups(donor, input);
	REQUIRE(memo.GetNormalizationVersion() > normalization);
	REQUIRE(memo.GetChildGroups(head) == vector<GroupId> {input});
	REQUIRE(memo.ResolveGroup(input) == donor);
	if (changes_type) {
		expected.push_back(LogicalOperatorType::LOGICAL_PROJECTION);
	}
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(seen == expected);
	REQUIRE(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == (changes_type ? 2 : 1));
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(seen == expected);
}

TEST_CASE("Completed empty rule bindings survive unrelated changes while partial generation retries",
          "[cbo][cbo_empty_rule_completion]") {
	const auto dependency = GENERATE(NativeRuleDependency::MEMO_VERSION, NativeRuleDependency::BINDING_EXPRESSIONS,
	                                 NativeRuleDependency::BINDING_REGION, NativeRuleDependency::BINDING_LAYOUTS,
	                                 NativeRuleDependency::BINDING_STATISTICS);
	const auto mode = GENERATE(idx_t(0), idx_t(1), idx_t(2));
	CAPTURE(dependency, mode);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto expression = memo.GetRepresentativeExpressionId(root);
	idx_t legal_calls = 0;
	idx_t generations = 0;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("empty_binding_completion");
	rule.dependency = dependency;
	rule.pattern = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
	rule.work_limit = 256;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		legal_calls++;
		return mode != 1;
	};
	rule.generate = [&](const MemoBinding &, NativeRuleContext &context, NativeCandidateEmitter &) {
		generations++;
		if (mode == 2 && generations == 1) {
			for (idx_t i = 0; i < 1000; i++) {
				if (!context.budget.TryConsumeWork(SearchWork::GENERATE)) {
					throw InternalException("Unexpected global budget exhaustion");
				}
			}
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch rules(optimizer, memo, budget, registry);
	for (idx_t attempt = 0; attempt < 3; attempt++) {
		CHECK(rules.ApplyRule(expression, id) ==
		      (attempt == 0 && mode == 2 ? NativeRuleResult::WORK_LIMIT : NativeRuleResult::COMPLETED));
		CHECK_FALSE(budget.IsExhausted());
		if (attempt == 0) {
			memo.InsertLogicalPlan(RuleConstant(100, 99));
		}
	}
	const auto expected = dependency == NativeRuleDependency::MEMO_VERSION ? idx_t(3) : (mode == 2 ? 2 : 1);
	CHECK(legal_calls == expected);
	CHECK(generations == (mode == 1 ? 0 : expected));
	CHECK(rules.GetCandidateRecords().empty());
	con.Rollback();
}

TEST_CASE("CBO logical member revisions remain local while properties follow children",
          "[cbo][cbo_application_dependency_lifetime]") {
	Memo memo;
	auto child = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(memo.CopyRepresentativePlan(child));
	filter->ResolveOperatorTypes();
	auto parent = memo.InsertLogicalPlan(std::move(filter));
	auto child_members = memo.GetLogicalMembersVersion(child);
	auto parent_members = memo.GetLogicalMembersVersion(parent);
	auto parent_properties = memo.GetLogicalPropertiesVersion(parent);
	auto alternate = memo.InsertLogicalPlan(RuleConstant(2, 8));
	CHECK(memo.GetLogicalMembersVersion(child) == child_members);
	CHECK(memo.GetLogicalMembersVersion(parent) == parent_members);
	memo.MergeGroups(child, alternate);
	CHECK_FALSE(memo.GetLogicalMembersVersion(child) == child_members);
	CHECK(memo.GetLogicalMembersVersion(parent) == parent_members);
	CHECK_FALSE(memo.GetLogicalPropertiesVersion(parent) == parent_properties);
	CHECK(memo.GetLogicalMembersVersion(alternate).revision == memo.GetLogicalMembersVersion(child).revision);
	CHECK(memo.GetLogicalMembersVersion(alternate).group_identity != child_members.group_identity);
}

TEST_CASE("CBO application signatures retain unrelated group dependencies without schema walks",
          "[cbo][cbo_application_dependency_lifetime]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto input = [](idx_t table) {
		auto plan = RuleConstant(table, 42);
		for (idx_t column = 1; column < 64; column++) {
			plan->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t(column))));
		}
		return plan;
	};
	auto canonical = memo.InsertLogicalPlan(input(1));
	auto alias = memo.InsertLogicalPlan(input(2));
	memo.MergeGroups(canonical, alias);
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(make_uniq<LogicalEmptyResult>(vector<LogicalType>(64, LogicalType::INTEGER),
	                                                         memo.GetOriginalOutputBindings(alias)));
	filter->ResolveOperatorTypes();
	auto root =
	    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot, {alias});
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "group_owned_application_dependencies";
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(root.expression, id) == NativeRuleResult::COMPLETED);
	// One completion check, two group observations, two binding nodes and one identity edge.
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) <= 6);
	REQUIRE(calls == 1);
	auto matches = budget.GetConsumedWork(SearchWork::MATCH);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		memo.InsertLogicalPlan(RuleConstant(90 + repeat, 117));
		auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
		REQUIRE(search.ApplyRule(root.expression, id) == NativeRuleResult::COMPLETED);
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before <= 8);
		CHECK(budget.GetConsumedWork(SearchWork::MATCH) == matches);
		CHECK(calls == 1);
	}
	con.Rollback();
}

TEST_CASE("CBO application and binding histories distinguish rolled-back source incarnations",
          "[cbo][cbo_application_dependency_lifetime]") {
	const bool completion = GENERATE(false, true);
	const bool normalize = GENERATE(false, true);
	CAPTURE(completion, normalize);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto source = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto filter = [&](bool predicate) {
		auto node = make_uniq<LogicalFilter>();
		if (predicate) {
			node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		}
		node->children.push_back(memo.CopyRepresentativePlan(source));
		node->ResolveOperatorTypes();
		return node;
	};
	NativeCandidatePlan candidate;
	auto intermediate = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(filter(false)).snapshot,
	                                            {NativeCandidateInput::ExistingGroup(source)});
	vector<unique_ptr<Expression>> values;
	values.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, memo.GetOriginalOutputBindings(source)[0]));
	auto parent = make_uniq<LogicalProjection>(TableIndex(99), std::move(values));
	parent->children.push_back(filter(false));
	parent->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
	                        {NativeCandidateInput::NewExpression(intermediate)});
	NativeRuleRegistry registry;
	idx_t calls = 0;
	idx_t generations = 0;
	NativeRuleDefinition rule;
	rule.name = "source_incarnation_history";
	rule.dependency = completion ? NativeRuleDependency::BINDING_LAYOUTS : NativeRuleDependency::BINDING_EXPRESSIONS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	if (!completion) {
		rule.pattern = MemoPattern::CreateOperatorPattern(
		    LogicalOperatorType::LOGICAL_FILTER,
		    {MemoPattern::CreateOperatorPattern(
		        LogicalOperatorType::LOGICAL_PROJECTION,
		        {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)})});
	}
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		calls++;
		return !context.memo.GetOperatorSnapshot(binding.expression).GetOperator().expressions.empty();
	};
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		generations++;
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	idx_t permits = 0;
	CHECK_FALSE(memo.InsertEquivalentPlan(source, std::move(candidate), {}, [&]() {
		if (++permits == 1) {
			return true;
		}
		REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(GroupId(groups)), id) ==
		        NativeRuleResult::COMPLETED);
		return false;
	}));
	REQUIRE(permits == 2);
	REQUIRE(calls == 1);
	REQUIRE(generations == 0);
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	auto replacement = memo.InsertLogicalPlan(filter(true));
	auto head = memo.GetRepresentativeExpressionId(replacement);
	REQUIRE(replacement.index == groups);
	REQUIRE(head.index == expressions);
	if (normalize) {
		auto left = memo.InsertLogicalPlan(RuleConstant(101, 1));
		auto right = memo.InsertLogicalPlan(RuleConstant(102, 2));
		auto parent = [&](GroupId child) {
			auto plan = RuleConstant(103, 42);
			plan->children[0] = memo.CopyRepresentativePlan(child);
			return memo.InsertLogicalPlan(std::move(plan));
		};
		auto left_parent = parent(left);
		auto right_parent = parent(right);
		auto before = memo.GetNormalizationVersion();
		memo.MergeGroups(left, right);
		REQUIRE(memo.ResolveGroup(left_parent) == memo.ResolveGroup(right_parent));
		REQUIRE(memo.GetNormalizationVersion() != before);
	}
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 2);
	CHECK(generations == 1);
	memo.InsertLogicalPlan(RuleConstant(90, 117));
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 2);
	CHECK(generations == 1);
	con.Rollback();
}

TEST_CASE("CBO completed applications are checked before transformation jobs are allocated",
          "[cbo][cbo_rules][cbo_dispatch_precheck][cbo_application_dependencies]") {
	const bool properties = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(head)[0];
	auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(input))[0];
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "dispatch_completed_application";
	rule.dependency =
	    properties ? NativeRuleDependency::BINDING_FILTER_PROPERTIES : NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
	                                       {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                                           {MemoPattern::CreateGroupPattern()})});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare(0);
	struct DispatchCounts {
		idx_t jobs = 0;
		idx_t closure = 0;
		idx_t context_work = 0;
	};
	auto run = [&]() {
		const auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
		vector<SearchEvent> events;
		SearchScheduler scheduler(budget, 100000, events);
		jobs.ScheduleExploration(scheduler, root);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		DispatchCounts counts;
		counts.context_work = budget.GetConsumedWork(SearchWork::CONTEXT) - before;
		for (auto &event : events) {
			counts.jobs += event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::TRANSFORM &&
			               event.key.object == head.index && event.key.request == id.index;
			counts.closure += event.type == SearchEventType::STATE && event.key.type == SearchTaskType::EXPLORE_GROUP &&
			                  event.key.object == memo.ResolveGroup(root).index;
		}
		return counts;
	};
	const bool bounded = GENERATE(false, true);
	DispatchCounts initial;
	if (bounded) {
		SearchBudget::WorkScope scope(budget, 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		initial = run();
	} else {
		initial = run();
	}
	REQUIRE(initial.jobs == 1);
	CHECK(initial.context_work <= (properties ? 32 : 27));
	REQUIRE(calls == 1);
	const auto matches = budget.GetConsumedWork(SearchWork::MATCH);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) == matches);
	memo.InsertLogicalPlan(RuleConstant(90, 117));
	CHECK(run().jobs == 0);
	CHECK(calls == 1);
	auto alternative = RuleConstant(2, 42);
	alternative->expressions[0] = BoundCastExpression::AddCastToType(
	    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(42)), LogicalType::INTEGER);
	alternative->ResolveOperatorTypes();
	memo.InsertEquivalentExpression(input, NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                {dummy}, {0});
	REQUIRE(memo.GetLogicalGroupExpressions(input).size() == 2);
	auto changed = run();
	CHECK(changed.jobs == 0);
	CHECK(changed.closure == 1);
	CHECK(changed.context_work <= (properties ? 40 : 35));
	CHECK(calls == 2);
	memo.InsertLogicalPlan(RuleConstant(91, 118));
	CHECK(run().jobs == 0);
	memo.InsertLogicalPlan(RuleConstant(92, 119));
	{
		SearchBudget::WorkScope scope(budget, 10000);
		auto local = run();
		CHECK(local.jobs == 0);
		CHECK(local.closure == 0);
		CHECK(calls == 2);
	}
	jobs.Prepare(99);
	CHECK(run().jobs == 1);
	CHECK(calls == 4);
	CHECK(run().jobs == 0);
	CHECK(calls == 4);
	con.Rollback();
}

TEST_CASE("CBO column lifetime copies expressions only for changed candidates",
          "[cbo][cbo_rules][cbo_column_lifetime]") {
	const bool trims = GENERATE(false, true);
	CAPTURE(trims);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE lifetime_input(k INTEGER, v INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(trims ? "SELECT k+1 FROM lifetime_input WHERE v>0"
	                        : "SELECT k+1,v FROM lifetime_input WHERE v>0");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto observe = make_shared_ptr<std::function<void()>>();
	planner.plan->expressions[0]->Cast<BoundFunctionExpression>().BindInfoMutable() =
	    make_uniq<HistoryCopyGuardData>(observe);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto input = memo.GetRepresentativeExpressionId(root);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	REQUIRE(registry.GetRuleCount() == 2);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	idx_t copies = 0;
	*observe = [&] {
		copies++;
	};
	REQUIRE(search.ApplyRule(input, RuleId(1)) == NativeRuleResult::COMPLETED);
	*observe = {};
	auto expressions = memo.GetLogicalGroupExpressions(root);
	if (!trims) {
		CHECK(expressions == vector<GroupExpressionId> {input});
		CHECK(copies == 0);
	} else {
		REQUIRE(expressions.size() == 2);
		CHECK(copies <= 4);
		for (auto expression : expressions) {
			if (expression == input) {
				continue;
			}
			auto plan = memo.CopyRepresentativePlan(expression);
			REQUIRE(plan->children.size() == 1);
			auto &filter = plan->children[0]->Cast<LogicalFilter>();
			auto &value = plan->expressions[0]->Cast<BoundFunctionExpression>();
			const auto key = value.GetChildren()[0]->Cast<BoundColumnRefExpression>().Binding();
			CHECK(filter.GetColumnBindings() == vector<ColumnBinding> {key});
		}
	}
	con.Rollback();
}

TEST_CASE("CBO column lifetime reuses unchanged expanded siblings",
          "[cbo][cbo_rules][cbo_column_lifetime][cbo_column_lifetime_subtree]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE reuse_left(k INTEGER, v INTEGER); "
	                          "CREATE TABLE reuse_right(k INTEGER, v INTEGER); "
	                          "INSERT INTO reuse_left VALUES (2, 4), (3, 0), (5, NULL); "
	                          "INSERT INTO reuse_right VALUES (11, 12), (21, 22)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT l.k, l.v, r.k, r.v, r.v+1 FROM reuse_left l CROSS JOIN reuse_right r");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	REQUIRE(plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(plan->children[0]->type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT);
	auto &inputs = plan->children[0]->children;
	REQUIRE(inputs.size() == 2);
	auto left_predicate_input = plan->expressions[1]->Copy();
	plan->expressions.erase_at(1);
	auto right_value = std::move(plan->expressions.back());
	plan->expressions.pop_back();
	auto observe = make_shared_ptr<std::function<void()>>();
	right_value->Cast<BoundFunctionExpression>().BindInfoMutable() = make_uniq<HistoryCopyGuardData>(observe);
	auto add_filter = [](unique_ptr<LogicalOperator> input, unique_ptr<Expression> probe) {
		auto filter = make_uniq<LogicalFilter>(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHAN, std::move(probe), make_uniq<BoundConstantExpression>(Value(0))));
		filter->children.push_back(std::move(input));
		return filter;
	};
	inputs[0] = add_filter(std::move(inputs[0]), std::move(left_predicate_input));
	inputs[1] = add_filter(std::move(inputs[1]), std::move(right_value));
	plan->ResolveOperatorTypes();

	Memo memo;
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto input = memo.GetRepresentativeExpressionId(root);
	const auto original_join = memo.GetRepresentativeExpressionId(memo.GetChildGroups(input)[0]);
	const auto right = memo.GetChildGroups(original_join)[1];
	Optimizer optimizer(*planner.binder, *con.context);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	idx_t generation_copies = 0;
	idx_t registration_copies = 0;
	*observe = [&] {
		// Memo registration also copies expressions when rebuilding the normalized index.
		if (budget.GetConsumedWork(SearchWork::INSERT)) {
			registration_copies++;
		} else {
			generation_copies++;
		}
	};
	REQUIRE(search.ApplyRule(input, RuleId(1)) == NativeRuleResult::COMPLETED);
	*observe = {};
	CAPTURE(generation_copies, registration_copies);
	CHECK(generation_copies == 0);
	CHECK(registration_copies < 4);
	// Only the left filter, cross product and root projection need to be submitted.
	CHECK(budget.GetConsumedWork(SearchWork::INSERT) == 3);
	const auto members = memo.GetLogicalGroupExpressions(root);
	REQUIRE(members.size() == 2);
	for (auto member : members) {
		if (member == input) {
			continue;
		}
		const auto join_group = memo.GetChildGroups(member)[0];
		const auto join = memo.GetRepresentativeExpressionId(join_group);
		CHECK(memo.ResolveGroup(memo.GetChildGroups(join)[1]) == memo.ResolveGroup(right));
		const auto left_group = memo.GetChildGroups(join)[0];
		const auto left = memo.GetRepresentativeExpressionId(left_group);
		CHECK(memo.GetOperatorSnapshot(left).GetOperator().Cast<LogicalFilter>().projection_map ==
		      vector<ProjectionIndex> {ProjectionIndex(0)});
		auto extracted = memo.CopyRepresentativePlan(member);
		CHECK(extracted->types ==
		      vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::INTEGER});
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto result = con.Query(make_uniq<LogicalPlanStatement>(std::move(extracted)));
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == 2);
		vector<string> actual;
		for (idx_t row = 0; row < rows.Count(); row++) {
			actual.push_back(rows.GetValue(0, row).ToString() + "," + rows.GetValue(1, row).ToString() + "," +
			                 rows.GetValue(2, row).ToString());
		}
		std::sort(actual.begin(), actual.end());
		CHECK(actual == vector<string> {"2,11,12", "2,21,22"});
	}
	con.Rollback();
}

TEST_CASE("CBO emits typed column lifetime candidates for reordered input groups",
          "[cbo][cbo_rules][cbo_column_lifetime]") {
	const idx_t width = GENERATE(2, 65);
	const bool reverse = GENERATE(false, true);
	const bool sliced = GENERATE(false, true);
	CAPTURE(width, reverse, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	const auto text_type = LogicalType::VARCHAR_COLLATION("nocase");
	const auto first_columns = LogicalOperator::GenerateColumnBindings(TableIndex(1), width);
	const auto swapped_columns = LogicalOperator::GenerateColumnBindings(TableIndex(2), width);
	vector<LogicalType> types(width, LogicalType::INTEGER);
	types[0] = text_type;
	vector<idx_t> mapping;
	for (idx_t i = 0; i < width; i++) {
		mapping.push_back(width - 1 - i);
	}
	auto filter = make_uniq<LogicalFilter>();
	filter->projection_map = {ProjectionIndex(1), ProjectionIndex(0)};
	filter->children.push_back(make_uniq<LogicalEmptyResult>(types, first_columns));
	vector<unique_ptr<Expression>> outputs;
	outputs.push_back(make_uniq<BoundColumnRefExpression>(text_type, first_columns[0]));
	auto projection = make_uniq<LogicalProjection>(TableIndex(3), std::move(outputs));
	projection->children.push_back(std::move(filter));

	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto original_filter = memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression)[0]);
	auto original_input = memo.GetChildGroups(original_filter)[0];
	std::reverse(types.begin(), types.end());
	auto swapped_input = memo.InsertLogicalPlan(make_uniq<LogicalEmptyResult>(types, swapped_columns));
	memo.MergeGroups(reverse ? swapped_input : original_input, reverse ? original_input : swapped_input, mapping);
	REQUIRE_FALSE(memo.HasSameOutputCoordinates(original_input, swapped_input));

	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	if (sliced) {
		auto &jobs = search.GetMemoSearch();
		jobs.Prepare(0, jobs.SelectExplorationRules(vector<RuleId> {RuleId(1)}));
		SearchScheduler scheduler(budget);
		jobs.ScheduleExploration(scheduler, root);
		auto status = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 4096 && status != SchedulerResult::COMPLETED; i++) {
			const auto before = budget.GetConsumedWork();
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			status = scheduler.ExecuteTasks();
			REQUIRE(budget.GetConsumedWork() - before <= 1);
		}
		REQUIRE(status == SchedulerResult::COMPLETED);
	} else {
		REQUIRE(search.ApplyRule(expression, RuleId(1)) == NativeRuleResult::COMPLETED);
	}
	idx_t source_triggers = 0;
	for (const auto &trigger : search.GetRuleTriggers()) {
		REQUIRE(trigger.completed);
		if (trigger.expression == expression) {
			source_triggers++;
			CHECK(trigger.legal);
			CHECK(trigger.candidates == 1);
		} else {
			// Scheduled exploration also visits the pruned projections.
			CHECK(sliced);
			CHECK(trigger.candidates == 0);
		}
	}
	REQUIRE(source_triggers == 2);
	REQUIRE(search.GetCandidateRecords().size() == 2);
	idx_t candidates = 0;
	for (auto candidate : memo.GetLogicalGroupExpressions(root)) {
		if (candidate == expression) {
			continue;
		}
		auto &root_snapshot = memo.GetOperatorSnapshot(candidate);
		CHECK(root_snapshot.GetOperator().types[0].EqualsIncludingCollation(text_type));
		auto child_group = memo.GetChildGroups(candidate)[0];
		auto &child = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(child_group));
		REQUIRE(child.GetOutputBindings().size() == 1);
		CHECK(child.GetOperator().types[0].EqualsIncludingCollation(text_type));
		auto &reference = root_snapshot.GetOperator().expressions[0]->Cast<BoundColumnRefExpression>();
		CHECK(reference.Binding() == memo.GetOriginalOutputBindings(child_group)[0]);
		candidates++;
	}
	CHECK(candidates > 0);
}

TEST_CASE("CBO column lifetime budgets scans of borrowed input layouts", "[cbo][cbo_rules][cbo_column_lifetime]") {
	const idx_t width = GENERATE(2, 1024);
	CAPTURE(width);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto bindings = LogicalOperator::GenerateColumnBindings(TableIndex(1), width);
	vector<unique_ptr<Expression>> values;
	values.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
	auto projection = make_uniq<LogicalProjection>(TableIndex(2), std::move(values));
	auto filter = make_uniq<LogicalFilter>();
	filter->projection_map = {ProjectionIndex(0)};
	filter->children.push_back(
	    make_uniq<LogicalEmptyResult>(vector<LogicalType>(width, LogicalType::INTEGER), std::move(bindings)));
	projection->children.push_back(std::move(filter));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(projection));
	auto expression = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	REQUIRE(registry.GetRuleCount() == 2);
	SearchBudget budget(*con.context, 128);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto expected = width == 2 ? NativeRuleResult::COMPLETED : NativeRuleResult::BUDGET_EXHAUSTED;
	CHECK(search.ApplyRule(expression, RuleId(1)) == expected);
	CHECK(memo.GetLogicalGroupExpressions(root) == vector<GroupExpressionId> {expression});
}

TEST_CASE("CBO column lifetime dispatch excludes non-consumer roots while exploring their children",
          "[cbo][cbo_rules][cbo_dispatch_precheck]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetRepresentativeExpressionId(memo.GetChildGroups(head)[0]);
	NativeRuleRegistry registry;
	RegisterNativeFilterRules(registry);
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare(0);
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, events);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	bool root_job = false;
	bool child_job = false;
	for (auto &event : events) {
		if (event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::TRANSFORM) {
			root_job |= event.key.object == head.index;
			child_job |= event.key.object == child.index;
		}
	}
	CHECK_FALSE(root_job);
	CHECK(child_job);
}

TEST_CASE("CBO application checkpoints charge permutations and skip identity slot arrays",
          "[cbo][cbo_application_dependencies][cbo_application_slots]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	constexpr idx_t width = 65;
	auto measure = [&](bool alias, bool reverse) {
		Memo memo;
		auto wide = [&](idx_t table) {
			auto projection = RuleConstant(table, 0);
			for (idx_t i = 1; i < width; i++) {
				projection->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
			}
			projection->ResolveOperatorTypes();
			return projection;
		};
		auto filter = make_uniq<LogicalFilter>();
		filter->children.push_back(wide(1));
		auto root = memo.InsertLogicalPlan(std::move(filter));
		auto head = memo.GetRepresentativeExpressionId(root);
		auto child = memo.GetChildGroups(head)[0];
		if (alias) {
			auto owner = memo.InsertLogicalPlan(wide(2));
			vector<idx_t> slots;
			for (idx_t i = 0; i < width; i++) {
				slots.push_back(reverse ? width - 1 - i : i);
			}
			memo.MergeGroups(owner, child, std::move(slots));
			REQUIRE(memo.ResolveGroup(child) == owner);
		}
		if (alias) {
			SearchBudget read_budget(*con.context, 10000);
			Memo::SlotMappingProgress progress;
			idx_t first = 0;
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto start = read_budget.GetConsumedWork();
				optional<MemoSlotMapping> result;
				for (idx_t attempt = 0; attempt < 6 * width && !result; attempt++) {
					SearchBudget::WorkScope scope(read_budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
					result = memo.TryGetSlotMapping(child, memo.ResolveGroup(child), progress, read_budget,
					                                SearchWork::CONTEXT);
					REQUIRE((result || scope.IsSearchStopped()));
				}
				REQUIRE(result);
				CHECK(result->IsIdentity() == !reverse);
				for (idx_t i = 0; i < width; i++) {
					REQUIRE(result->GetTarget(i) == (reverse ? width - 1 - i : i));
				}
				auto consumed = read_budget.GetConsumedWork() - start;
				if (repeat == 0) {
					first = consumed;
					CHECK(first > 0);
				} else {
					CHECK(consumed == first);
				}
			}
		}
		NativeRuleRegistry registry;
		NativeRuleDefinition rule;
		rule.name = "observe_checkpoint_slots";
		rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		rule.pattern = MemoPattern::CreateOperatorPattern(
		    LogicalOperatorType::LOGICAL_FILTER,
		    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
		                                        {MemoPattern::CreateGroupPattern()})});
		rule.legal = [](const MemoBinding &, NativeRuleContext &) {
			FAIL("Projection matched a filter");
			return false;
		};
		rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		};
		auto id = registry.RegisterRule(std::move(rule));
		SearchBudget budget(*con.context, 10000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
		auto work = budget.GetConsumedWork(SearchWork::CONTEXT);
		auto matches = budget.GetConsumedWork(SearchWork::MATCH);
		REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
		CHECK(budget.GetConsumedWork(SearchWork::MATCH) == matches);
		return work;
	};
	const auto direct = measure(false, false);
	const auto identity = measure(true, false);
	const auto reversed = measure(true, true);
	CHECK(identity <= direct + 6);
	CHECK(reversed >= identity + 2 * width);
}

TEST_CASE("CBO rule application checkpoints avoid rematching unchanged layout and filter dependencies",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	const bool layouts = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_input_property_dependencies";
	rule.dependency = layouts ? NativeRuleDependency::BINDING_LAYOUTS : NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	REQUIRE(calls == 1);
	auto matches = budget.GetConsumedWork(SearchWork::MATCH);
	auto start = budget.GetConsumedWork();
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork() - start <= 6);
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) == matches);
	CHECK(calls == 1);
	con.Interrupt();
	REQUIRE_THROWS_WITH(search.ApplyRule(head, id), Catch::Contains("Interrupted!"));
	con.context->ClearInterrupt();
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 1);
	memo.InsertLogicalPlan(RuleConstant(91, 117));
	start = budget.GetConsumedWork(SearchWork::CONTEXT);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - start == 1);
	CHECK(calls == 1);
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) == matches);
}

TEST_CASE("CBO application dependencies revisit failed matches and new opaque input facts",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	const idx_t variant = GENERATE(0, 1, 2);
	const bool properties_only = variant == 1;
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(head)[0];
	NativeRuleRegistry registry;
	idx_t calls = 0;
	idx_t facts = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_new_dependency";
	rule.dependency =
	    variant == 2 ? NativeRuleDependency::BINDING_LAYOUTS : NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	auto child = properties_only ? MemoPattern::CreateGroupPattern()
	                             : MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
	                                                                  {MemoPattern::CreateGroupPattern()});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {child});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		calls++;
		if (properties_only) {
			auto group = binding.children[0].group;
			BoundColumnRefExpression column(LogicalType::INTEGER, context.memo.GetOriginalOutputBindings(group)[0]);
			vector<unique_ptr<Expression>> filters;
			REQUIRE(context.filter_properties->CollectGuaranteedFilters(group, column, filters));
			facts += filters.size();
		}
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == (properties_only ? 1 : 0));
	CHECK(facts == 0);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	auto other = memo.InsertLogicalPlan(RuleConstant(2, 42));
	auto alternative = make_uniq<LogicalFilter>();
	if (properties_only) {
		alternative->expressions.push_back(BoundComparisonExpression::Create(
		    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
		    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(2), ProjectionIndex(0))),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(8))));
	}
	alternative->children.push_back(RuleConstant(2, 42));
	alternative->ResolveOperatorTypes();
	auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot;
	memo.InsertEquivalentExpression(input, std::move(snapshot), {other}, {0});
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == (properties_only ? 2 : 1));
	if (properties_only) {
		CHECK(facts > 0);
	}
	auto matches = budget.GetConsumedWork(SearchWork::MATCH);
	search.GetMemoSearch().Prepare(17);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) > matches);
	auto prior = calls;
	NativeRuleSearch isolated(optimizer, memo, budget, registry);
	REQUIRE(isolated.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == prior + 1);
	con.Rollback();
}

TEST_CASE("CBO application prechecks preserve new binding progress under outer local limits",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	const bool layouts = GENERATE(false, true);
	const bool stop = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto earlier = memo.InsertLogicalPlan(RuleConstant(900, 42));
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto input = memo.GetChildGroups(head)[0];
	auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(input))[0];
	for (idx_t table = 10; table < 74; table++) {
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(RuleConstant(table, 42)).snapshot;
		memo.InsertEquivalentExpression(input, std::move(snapshot), {dummy}, {0});
	}
	REQUIRE(memo.GetLogicalGroupExpressions(input).size() >= 64);
	NativeRuleRegistry registry;
	idx_t new_calls = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_new_first_member";
	rule.dependency = layouts ? NativeRuleDependency::BINDING_LAYOUTS : NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
	                                       {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                                           {MemoPattern::CreateGroupPattern()})});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		auto expression = binding.children[0].expression;
		if (context.memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalProjection>().table_index ==
		    TableIndex(900)) {
			new_calls++;
		}
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(new_calls == 0);
	memo.MergeGroups(earlier, input, {0});
	{
		SearchBudget::WorkScope scope(budget, 25,
		                              stop ? SearchBudget::WorkScope::LimitMode::STOP_SEARCH
		                                   : SearchBudget::WorkScope::LimitMode::THROW);
		if (stop) {
			CHECK(search.ApplyRule(head, id) == NativeRuleResult::BUDGET_EXHAUSTED);
		} else {
			CHECK_THROWS_AS(search.ApplyRule(head, id), SearchBudget::WorkLimitReached);
		}
	}
	CHECK(new_calls == 1);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(new_calls == 2);
}

TEST_CASE("CBO application completion is not published on generation or insertion failure",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	const bool layouts = GENERATE(false, true);
	const idx_t kind = GENERATE(0, 1, 2);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	idx_t calls = 0;
	bool fail = true;
	NativeRuleDefinition rule;
	rule.name = "retry_failed_application";
	rule.dependency = layouts ? NativeRuleDependency::BINDING_LAYOUTS : NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	rule.generate = [&](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		calls++;
		auto children = fail && kind == 2 ? vector<GroupId> {} : context.memo.GetChildGroups(binding.expression);
		auto candidate = context.memo.GetOperatorSnapshot(binding.expression).CopyOperatorWithoutChildren();
		candidate->children.push_back(RuleConstant(1, 42));
		candidate->ResolveOperatorTypes();
		auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(candidate)).snapshot;
		REQUIRE(emit.EmitCandidate(std::move(snapshot), std::move(children), {0}));
		if (fail && kind == 0) {
			throw InternalException("application generation failed");
		}
		if (fail && kind == 1) {
			con.Interrupt();
			context.budget.CheckInterrupt();
		}
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	REQUIRE_THROWS(search.ApplyRule(head, id));
	if (kind == 1) {
		con.context->ClearInterrupt();
	}
	CHECK(calls == 1);
	CHECK(memo.GetGroupCount() == groups);
	CHECK(memo.GetExpressionCount() == expressions);
	CHECK(search.GetCandidateRecords().empty());
	fail = false;
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 2);
	REQUIRE(search.GetCandidateRecords().size() == 1);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 2);
}

TEST_CASE("CBO binding read observers cannot modify the Memo or publish stale bindings",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	const idx_t kind = GENERATE(0, 1, 2);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto head = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 1000);
	bool modified = false;
	NativeBindingCursor cursor(memo, head,
	                           MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                              {MemoPattern::CreateGroupPattern()}),
	                           budget, 1000, [&](GroupId, bool) {
		                           if (modified) {
			                           return;
		                           }
		                           modified = true;
		                           if (kind == 1) {
			                           PhysicalExpressionDescriptor descriptor;
			                           descriptor.origin = head;
			                           descriptor.implementation = PhysicalOperatorId(17);
			                           descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			                           REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(head)));
		                           } else {
			                           memo.InsertLogicalPlan(RuleConstant(99, 117));
		                           }
		                           if (kind == 2) {
			                           for (idx_t step = 0; step < 16; step++) {
				                           budget.TryConsumeWork(SearchWork::CONTEXT);
			                           }
		                           }
	                           });
	MemoBinding binding {GroupId(91), GroupExpressionId(92), 93, {}};
	{
		SearchBudget::WorkScope scope(budget, 8);
		REQUIRE_THROWS_WITH(cursor.Next(binding), Catch::Contains("Memo changed during native rule matching"));
	}
	CHECK(binding.group == GroupId(91));
	CHECK(binding.expression == GroupExpressionId(92));
	CHECK(binding.memo_version == 93);
	CHECK(binding.children.empty());
}

TEST_CASE("CBO binding read observation resumes after a local search stop",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto head = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 1000);
	NativeBindingCursor cursor(memo, head,
	                           MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                              {MemoPattern::CreateGroupPattern()}),
	                           budget, 1000, [&](GroupId, bool) { budget.TryConsumeWork(SearchWork::CONTEXT); });
	MemoBinding binding {GroupId(91), GroupExpressionId(92), 93, {}};
	{
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(cursor.Next(binding) == MemoBindingResult::BUDGET_EXHAUSTED);
	}
	CHECK(binding.group == GroupId(91));
	CHECK(binding.expression == GroupExpressionId(92));
	CHECK(binding.memo_version == 93);
	REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
	CHECK(binding.expression == head);
	CHECK(binding.memo_version == memo.GetVersion());
}

TEST_CASE("CBO binding observation preserves the Cartesian cursor across a local stop",
          "[cbo][cbo_rules][cbo_application_dependencies]") {
	const idx_t prefix = GENERATE(0, 1, 3);
	const idx_t allowance = GENERATE(1, 3, 6, 12, 20, 40);
	CAPTURE(prefix, allowance);
	DuckDB db(nullptr);
	Connection con(db);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 42), RuleConstant(2, 99)));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto inputs = memo.GetChildGroups(head);
	auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(inputs[0]))[0];
	for (idx_t side = 0; side < 2; side++) {
		memo.InsertEquivalentExpression(inputs[side], RuleConstantSnapshot(side ? 20 : 10, side ? 99 : 42), {dummy},
		                                {0});
	}
	auto input_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                        {MemoPattern::CreateGroupPattern()});
	auto pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {input_pattern, input_pattern});
	vector<pair<idx_t, idx_t>> expected;
	SearchBudget reference_budget(*con.context, 100000);
	REQUIRE(
	    NativeRuleAdapter::EnumerateBindings(memo, head, pattern, reference_budget, [&](const MemoBinding &binding) {
		    expected.emplace_back(binding.children[0].expression.index, binding.children[1].expression.index);
		    return true;
	    }) == MemoMatchResult::COMPLETED);
	REQUIRE(expected.size() == 4);
	SearchBudget budget(*con.context, 100000);
	NativeBindingCursor cursor(memo, head, pattern, budget, 1000,
	                           [&](GroupId, bool) { budget.TryConsumeWork(SearchWork::CONTEXT); });
	MemoBinding binding {GroupId(91), GroupExpressionId(92), 93, {}};
	vector<pair<idx_t, idx_t>> actual;
	auto record = [&]() {
		REQUIRE(binding.children.size() == 2);
		actual.emplace_back(binding.children[0].expression.index, binding.children[1].expression.index);
		REQUIRE(actual.size() <= expected.size());
	};
	for (idx_t i = 0; i < prefix; i++) {
		REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
		record();
	}
	auto previous = binding;
	MemoBindingResult result;
	{
		SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		result = cursor.Next(binding);
	}
	REQUIRE(result != MemoBindingResult::EXHAUSTED);
	if (result == MemoBindingResult::MATCHED) {
		record();
	} else {
		CHECK(binding.group == previous.group);
		CHECK(binding.expression == previous.expression);
		CHECK(binding.memo_version == previous.memo_version);
		CHECK(binding.children.size() == previous.children.size());
	}
	for (;;) {
		auto next = cursor.Next(binding);
		if (next == MemoBindingResult::EXHAUSTED) {
			break;
		}
		REQUIRE(next == MemoBindingResult::MATCHED);
		record();
	}
	CHECK(actual == expected);
}

TEST_CASE("CBO filter dependency reads only scale with the opaque binding leaves",
          "[cbo][cbo_rules][cbo_application_dependencies][cbo_binding_filter_walk]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	vector<idx_t> property_work;
	for (idx_t depth : {idx_t(0), idx_t(8)}) {
		CAPTURE(depth);
		Memo memo;
		auto left = RuleConstant(1, 42);
		auto left_pattern = MemoPattern::CreateGroupPattern();
		for (idx_t i = 0; i < depth; i++) {
			auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
			filter->children.push_back(std::move(left));
			filter->ResolveOperatorTypes();
			left = std::move(filter);
			left_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {left_pattern});
		}
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(std::move(left), RuleConstant(2, 17)));
		auto head = memo.GetRepresentativeExpressionId(root);
		const auto &children = memo.GetChildGroups(head);
		auto left_leaf = children[0];
		const auto right_leaf = children[1];
		for (idx_t i = 0; i < depth; i++) {
			left_leaf = memo.GetChildGroups(memo.GetRepresentativeExpressionId(left_leaf))[0];
		}
		vector<idx_t> work;
		for (auto dependency :
		     {NativeRuleDependency::BINDING_LAYOUTS, NativeRuleDependency::BINDING_FILTER_PROPERTIES}) {
			SearchBudget budget(*con.context, 100000);
			idx_t calls = 0;
			NativeRuleDefinition rule;
			rule.name = "observe_binding_walk_context_work";
			rule.dependency = dependency;
			if (dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES) {
				rule.filter_input_parent_type = LogicalOperatorType::LOGICAL_FILTER;
			}
			rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT,
			                                                  {left_pattern, MemoPattern::CreateGroupPattern()});
			rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
				if (!calls++) {
					work.push_back(budget.GetConsumedWork(SearchWork::CONTEXT));
				}
				return false;
			};
			rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
			};
			NativeRuleRegistry registry;
			auto id = registry.RegisterRule(std::move(rule));
			NativeRuleSearch search(optimizer, memo, budget, registry);
			REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
			REQUIRE(calls == 1);
			if (dependency == NativeRuleDependency::BINDING_FILTER_PROPERTIES) {
				for (auto leaf : {right_leaf, left_leaf}) {
					const bool right = leaf == right_leaf;
					auto child = memo.InsertLogicalPlan(RuleConstant(right ? 101 : 102, right ? 17 : 42));
					auto alternative =
					    make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
					alternative->children.push_back(memo.CopyRepresentativePlan(child));
					alternative->ResolveOperatorTypes();
					memo.InsertEquivalentExpression(
					    leaf, NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot, {child}, {0});
					const auto previous = calls;
					REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
					CHECK(calls == previous + 1);
					REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
					CHECK(calls == previous + 1);
				}
			}
		}
		REQUIRE(work.size() == 2);
		REQUIRE(work[1] >= work[0]);
		property_work.push_back(work[1] - work[0]);
	}
	CHECK(property_work[0] == property_work[1]);
	con.Rollback();
}

TEST_CASE("CBO declared filter fact inputs invalidate matched expression completion records",
          "[cbo][cbo_rules][cbo_application_dependencies][cbo_filter_join_properties]") {
	const bool external = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(RuleConstant(1, 42));
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto input = external ? memo.InsertLogicalPlan(RuleConstant(71, 17)) : memo.GetChildGroups(head)[0];
	auto predicate = BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, memo.GetOriginalOutputBindings(input)[0]),
	    make_uniq<BoundConstantExpression>(Value::INTEGER(8)));
	NativeRuleRegistry registry;
	idx_t calls = 0;
	idx_t proofs = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_matched_input_facts";
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER,
	                                       {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                                           {MemoPattern::CreateGroupPattern()})});
	if (external) {
		rule.filter_inputs = [input](const MemoBinding &, const Memo &) {
			return vector<GroupId> {input};
		};
	} else {
		rule.filter_input_parent_type = LogicalOperatorType::LOGICAL_FILTER;
	}
	rule.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		calls++;
		proofs += context.filter_properties->IsFilterImplied(input, *predicate);
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 1);
	CHECK(proofs == 0);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
	memo.InsertLogicalPlan(RuleConstant(91, 117));
	CHECK((search.GetMemoSearch().GetState(root) == MemoState::EXPLORED) == !external);
	const auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	if (!external) {
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before == 1);
	}
	CHECK(calls == 1);
	const auto source_properties = memo.GetLogicalPropertiesVersion(root);
	auto other = memo.InsertLogicalPlan(RuleConstant(2, external ? 17 : 42));
	auto alternative = make_uniq<LogicalFilter>();
	alternative->expressions.push_back(BoundComparisonExpression::Create(
	    ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, memo.GetOriginalOutputBindings(other)[0]),
	    make_uniq<BoundConstantExpression>(Value::INTEGER(8))));
	alternative->children.push_back(memo.CopyRepresentativePlan(other));
	alternative->ResolveOperatorTypes();
	memo.InsertEquivalentExpression(input, NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                {other}, {0});
	CHECK((source_properties == memo.GetLogicalPropertiesVersion(root)) == external);
	CHECK(search.GetMemoSearch().GetState(root) == MemoState::UNEXPLORED);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 2);
	CHECK(proofs == 1);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(calls == 2);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
	search.GetMemoSearch().Prepare(17);
	CHECK(search.GetMemoSearch().GetState(root) == MemoState::UNEXPLORED);
	const auto before_stage = budget.GetConsumedWork(SearchWork::MATCH);
	REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) > before_stage);
	con.Rollback();
}

TEST_CASE("CBO late binding closure preserves explored child jobs while retrying global rules",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_stage_binding_history]") {
	const auto dependency = GENERATE(NativeRuleDependency::BINDING_LAYOUTS, NativeRuleDependency::MEMO_VERSION);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto child = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto child_expression = memo.GetRepresentativeExpressionId(child);
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(memo.CopyRepresentativePlan(child));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_late_binding_closure";
	rule.dependency = dependency;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	idx_t child_promises = 0;
	idx_t child_calls = 0;
	NativeRuleDefinition global_child;
	global_child.name = "observe_global_child_dependency";
	global_child.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                          {MemoPattern::CreateGroupPattern()});
	global_child.promise = [&](GroupExpressionId source, NativeRuleContext &) {
		CHECK(source == child_expression);
		child_promises++;
		return child_promises > 1;
	};
	global_child.legal = [&](const MemoBinding &, NativeRuleContext &) {
		child_calls++;
		return false;
	};
	global_child.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(global_child));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 1);
	CHECK(child_promises == 1);
	CHECK(child_calls == 0);
	auto boundary = events.size();
	auto unrelated = memo.InsertLogicalPlan(RuleConstant(9, 99));
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == (dependency == NativeRuleDependency::MEMO_VERSION ? 2 : 1));
	CHECK(child_promises == 2);
	CHECK(child_calls == 1);
	for (idx_t i = boundary; i < events.size(); i++) {
		auto &event = events[i];
		CHECK_FALSE((event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_EXPRESSION &&
		             event.key.object == child_expression.index));
	}
	for (auto &trigger : search.GetRuleTriggers()) {
		CHECK(trigger.group != unrelated);
	}
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 1);
	CHECK(memo.GetLogicalGroupExpressions(child).size() == 1);
	CHECK(memo.GetLogicalGroupExpressions(unrelated).size() == 1);
	jobs.Prepare(1);
	vector<SearchEvent> next_events;
	SearchScheduler next_stage(budget, 100000, &next_events, 1);
	jobs.ScheduleExploration(next_stage, root);
	REQUIRE(next_stage.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == (dependency == NativeRuleDependency::MEMO_VERSION ? 3 : 2));
	CHECK(child_promises == 3);
	CHECK(child_calls == 2);
	bool child_explored_again = false;
	for (auto &event : next_events) {
		child_explored_again |= event.type == SearchEventType::CREATED &&
		                        event.key.type == SearchTaskType::EXPLORE_EXPRESSION &&
		                        event.key.object == child_expression.index;
	}
	CHECK(child_explored_again);
	const auto stage_calls = calls;
	jobs.Prepare(1);
	SearchScheduler same_stage(budget, 100000, nullptr, 1);
	jobs.ScheduleExploration(same_stage, root);
	REQUIRE(same_stage.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == stage_calls);

	jobs.Prepare(0);
	SearchScheduler first_stage(budget);
	jobs.ScheduleExploration(first_stage, root);
	REQUIRE(first_stage.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == stage_calls + (dependency == NativeRuleDependency::MEMO_VERSION ? 1 : 0));
}

TEST_CASE("CBO unchanged local exploration closures survive unrelated Memo insertions",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_local_group_completion]") {
	const auto dependency =
	    GENERATE(NativeRuleDependency::BINDING_LAYOUTS, NativeRuleDependency::BINDING_FILTER_PROPERTIES);
	const bool capped = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	unique_ptr<LogicalOperator> plan = RuleConstant(1, 42);
	for (idx_t i = 0; i < 8; i++) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(std::move(plan));
		filter->ResolveOperatorTypes();
		plan = std::move(filter);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "unchanged_local_group_closure";
	rule.dependency = dependency;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	if (capped) {
		rule.work_limit = 1000;
	}
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 8);
	auto properties = memo.GetLogicalPropertiesVersion(root);
	memo.InsertLogicalPlan(RuleConstant(99, 7));
	REQUIRE(properties == memo.GetLogicalPropertiesVersion(root));
	auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 8);
	if (capped) {
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before > 8);
	} else {
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before <= 8);
	}
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
}

TEST_CASE("CBO exploration drains initial transformation jobs before completing late bindings",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto original = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto late = RegistryConstantRule("initial_round_late_alternative", 3);
	late.legal = [root](const MemoBinding &, NativeRuleContext &context) {
		return context.memo.GetLogicalGroupExpressions(root).size() > 1;
	};
	registry.RegisterRule(std::move(late));
	registry.RegisterRule(RegistryConstantRule("initial_round_first_alternative", 2));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(memo.GetLogicalGroupExpressions(root).size() == 3);
	idx_t initial_jobs = 0;
	for (auto &event : events) {
		initial_jobs += event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::TRANSFORM &&
		                event.key.object == original.index;
	}
	CHECK(initial_jobs == registry.GetRuleCount());
	bool completed_late_binding = false;
	for (auto &trigger : search.GetRuleTriggers()) {
		completed_late_binding |= trigger.rule == RuleId(0) && trigger.legal && trigger.candidates > 0;
	}
	CHECK(completed_late_binding);
}

TEST_CASE("CBO exploration closure matches serial rule saturation across rule orders",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_closure_oracle]") {
	const idx_t permutation = GENERATE(0, 1, 2, 3, 4, 5);
	const bool rooted = GENERATE(false, true);
	const idx_t slice = GENERATE(0, 10000, 96, 24, 16);
	const bool dynamic_promise = GENERATE(false, true);
	CAPTURE(permutation, rooted, slice, dynamic_promise);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	const vector<vector<idx_t>> orders {{2, 3, 4}, {2, 4, 3}, {3, 2, 4}, {3, 4, 2}, {4, 2, 3}, {4, 3, 2}};
	auto close = [&](bool scheduled) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
		NativeRuleRegistry registry;
		const auto original = memo.GetRepresentativeExpressionId(root);
		for (auto target : orders[permutation]) {
			auto rule = RegistryConstantRule("closure_oracle_" + to_string(target), target);
			const auto required = target == 4 ? idx_t(1) : target;
			if (dynamic_promise) {
				// New alternatives must not hide a missed retry on the original expression.
				rule.promise = [original, required, root](GroupExpressionId expression, NativeRuleContext &context) {
					return expression == original && context.memo.GetLogicalGroupExpressions(root).size() >= required;
				};
			} else {
				rule.legal = [required](const MemoBinding &binding, NativeRuleContext &context) {
					return context.memo.GetLogicalGroupExpressions(binding.group).size() >= required;
				};
			}
			registry.RegisterRule(std::move(rule));
		}
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		if (scheduled) {
			const auto limit = slice == 0 ? nullopt : optional<idx_t>(slice);
			idx_t stops = 0;
			while (true) {
				SearchBudget::WorkScope stage(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				const auto before = budget.GetConsumedWork();
				auto result = search.Explore(rooted ? optional<GroupId>(root) : nullopt);
				if (limit) {
					CHECK(budget.GetConsumedWork() - before <= *limit);
				}
				if (result == SchedulerResult::COMPLETED) {
					CHECK_FALSE(stage.IsSearchStopped());
					break;
				}
				REQUIRE(result == SchedulerResult::BUDGET_EXHAUSTED);
				REQUIRE(stage.IsSearchStopped());
				REQUIRE(++stops < 128);
			}
			CHECK((stops > 0) == (slice && slice <= 96));
			CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
		} else {
			idx_t iterations = 0;
			idx_t before;
			do {
				REQUIRE(iterations++ < 16);
				before = memo.GetVersion();
				for (auto expression : memo.GetLogicalGroupExpressions(root)) {
					for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
						REQUIRE(search.ApplyRule(expression, RuleId(i)) == NativeRuleResult::COMPLETED);
					}
				}
			} while (before != memo.GetVersion());
		}
		set<idx_t> tables;
		for (auto expression : memo.GetLogicalGroupExpressions(root)) {
			auto &op = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalProjection>();
			REQUIRE(op.expressions.size() == 1);
			CHECK(op.expressions[0]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
			tables.insert(op.table_index.index);
			auto &children = memo.GetChildGroups(expression);
			REQUIRE(children.size() == 1);
			CHECK(memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(children[0])).GetOperator().type ==
			      LogicalOperatorType::LOGICAL_DUMMY_SCAN);
		}
		return tables;
	};
	const set<idx_t> expected {1, 2, 3, 4};
	auto serial = close(false);
	auto scheduled = close(true);
	CHECK(serial == expected);
	CHECK(scheduled == serial);
}

static NativeRuleDefinition LateChildProductRule() {
	NativeRuleDefinition rule;
	rule.name = "late_child_product";
	rule.dependency = NativeRuleDependency::BINDING_EXPRESSIONS;
	auto projection = MemoPattern::CreateOperatorPattern(
	    LogicalOperatorType::LOGICAL_PROJECTION,
	    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_DUMMY_SCAN)});
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT, {projection, projection});
	rule.legal = [](const MemoBinding &, NativeRuleContext &) {
		return true;
	};
	rule.generate = [](const MemoBinding &binding, NativeRuleContext &context, NativeCandidateEmitter &emit) {
		auto table = [&](idx_t i) {
			return context.memo.GetOperatorSnapshot(binding.children[i].expression)
			    .GetOperator()
			    .Cast<LogicalProjection>()
			    .table_index.index;
		};
		// Encode the exact binding pair in an equivalent two-column projection.
		auto plan = RuleConstant(10 * table(0) + table(1), 7);
		plan->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(9)));
		plan->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot,
		                   context.memo.GetChildGroups(binding.children[0].expression));
	};
	return rule;
}

TEST_CASE("CBO closes every late child product across successive group merges",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_product_closure]") {
	const auto order = GENERATE("LLRR", "LRLR", "LRRL", "RLLR", "RLRL", "RRLL");
	const bool rooted = GENERATE(false, true);
	const idx_t slice = GENERATE(0, 1, 16, 24);
	CAPTURE(order, rooted, slice);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto close = [&](bool scheduled, idx_t directions) {
		CAPTURE(scheduled, directions);
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(4, 9)));
		auto source = memo.GetRepresentativeExpressionId(root);
		auto children = memo.GetChildGroups(source);
		NativeRuleRegistry registry;
		auto id = registry.RegisterRule(LateChildProductRule());
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		idx_t left = 1;
		idx_t right = 4;
		vector<set<idx_t>> history;
		for (idx_t step = 0; step <= 4; step++) {
			CAPTURE(step);
			if (step) {
				const bool add_left = order[step - 1] == 'L';
				auto extra = memo.InsertLogicalPlan(add_left ? RuleConstant(++left, 7) : RuleConstant(++right, 9));
				auto previous = memo.ResolveGroup(children[add_left ? 0 : 1]);
				const bool reverse = (directions & (idx_t(1) << (step - 1))) != 0;
				memo.MergeGroups(reverse ? extra : previous, reverse ? previous : extra);
			}
			if (scheduled) {
				auto status = SchedulerResult::BUDGET_EXHAUSTED;
				for (idx_t attempt = 0; attempt < (slice == 1 ? 4096 : 256) && status != SchedulerResult::COMPLETED;
				     attempt++) {
					const auto before = budget.GetConsumedWork();
					SearchBudget::WorkScope stage(budget, slice ? optional<idx_t>(slice) : nullopt,
					                              SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
					status = search.Explore(rooted ? optional<GroupId>(root) : nullopt);
					REQUIRE((!slice || budget.GetConsumedWork() - before <= slice));
					REQUIRE(stage.IsSearchStopped() == (status == SchedulerResult::BUDGET_EXHAUSTED));
				}
				REQUIRE(status == SchedulerResult::COMPLETED);
				CHECK(search.GetMemoSearch().GetState(root) == MemoState::EXPLORED);
				for (auto child : children) {
					CHECK(search.GetMemoSearch().GetState(memo.ResolveGroup(child)) == MemoState::EXPLORED);
				}
			} else {
				REQUIRE(search.ApplyRule(source, id) == NativeRuleResult::COMPLETED);
			}
			set<idx_t> expected;
			for (idx_t l = 1; l <= left; l++) {
				for (idx_t r = 4; r <= right; r++) {
					expected.insert(10 * l + r);
				}
			}
			set<idx_t> actual;
			for (auto expression : memo.GetLogicalGroupExpressions(root)) {
				if (expression == source) {
					continue;
				}
				auto &op = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalProjection>();
				REQUIRE(op.expressions.size() == 2);
				REQUIRE(actual.insert(op.table_index.index).second);
			}
			REQUIRE(actual == expected);
			REQUIRE(search.GetCandidateRecords().size() == expected.size());
			idx_t completed = 0;
			for (auto &trigger : search.GetRuleTriggers()) {
				if (trigger.completed) {
					REQUIRE(trigger.expression == source);
					REQUIRE(trigger.candidates == 1);
					completed++;
				}
			}
			REQUIRE(completed == expected.size());
			history.push_back(std::move(actual));
		}
		return history;
	};
	// Each of the four merges may independently replace the representative.
	for (idx_t directions = 0; directions < 16; directions++) {
		const auto serial = close(false, directions);
		CHECK(close(true, directions) == serial);
	}
}

TEST_CASE("CBO prices all late child products after alternating representative changes",
          "[cbo][cbo_exploration_closure][cbo_product_pricing]") {
	const bool start_left = GENERATE(false, true);
	const idx_t slice = GENERATE(1, 10000);
	CAPTURE(start_left, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto price = [&](bool pruning) {
		CAPTURE(pruning);
		Memo memo;
		const auto root =
		    memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 7), RuleConstant(4, 9)));
		const auto source = memo.GetRepresentativeExpressionId(root);
		const auto children = memo.GetChildGroups(source);
		NativeRuleRegistry registry;
		const auto rule = registry.RegisterRule(LateChildProductRule());
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		SearchEngine engine(memo, statistics, budget, provider, pruning, 10000, &rules, true);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		vector<pair<idx_t, double>> winners;
		idx_t left = 1, right = 4;
		for (idx_t step = 0; step <= 4; step++) {
			CAPTURE(step);
			if (step) {
				const bool add_left = (step % 2 == 1) == start_left;
				const auto extra =
				    memo.InsertLogicalPlan(add_left ? RuleConstant(++left, 7) : RuleConstant(++right, 9));
				const auto previous = memo.ResolveGroup(children[add_left ? 0 : 1]);
				if (step <= 2) {
					memo.MergeGroups(extra, previous);
				} else {
					memo.MergeGroups(previous, extra);
				}
			}
			SearchResult result;
			for (idx_t attempt = 0; attempt < 4096; attempt++) {
				const auto before = budget.GetConsumedWork();
				result = engine.OptimizeStages(root, required, {{SearchStageId(0), vector<RuleId> {rule}, slice}});
				REQUIRE(budget.GetConsumedWork() - before <= slice);
				REQUIRE(result.best);
				REQUIRE(result.best->IsExecutable());
				REQUIRE(result.best->key->statistics == statistics.GetVersion());
				if (result.outcome == SearchOutcome::COMPLETED) {
					break;
				}
				REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			}
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			const auto &context = engine.GetOptimizationContext(result.best->context);
			REQUIRE(context.state == OptimizationContextState::OPTIMIZED);
			set<idx_t> expected, priced;
			for (idx_t l = 1; l <= left; l++) {
				for (idx_t r = 4; r <= right; r++) {
					expected.insert(10 * l + r);
				}
			}
			REQUIRE(memo.GetLogicalGroupExpressions(root).size() == expected.size() + 1);
			auto table = [&](GroupExpressionId expression) {
				return memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalProjection>().table_index.index;
			};
			REQUIRE(result.best->expression != source);
			const auto winner = table(result.best->expression);
			REQUIRE(expected.count(winner));
			bool priced_source = false;
			for (auto &cost : context.cost_contexts) {
				if (!cost->IsExecutable()) {
					continue;
				}
				CHECK(cost->cost.total >= result.best->cost.total);
				if (cost->expression == source) {
					priced_source = true;
				} else {
					priced.insert(table(cost->expression));
					CHECK(cost->cost.total == result.best->cost.total);
				}
			}
			if (!pruning) {
				CHECK(priced_source);
				CHECK(priced == expected);
			}
			winners.emplace_back(winner, result.best->cost.total);
		}
		return winners;
	};
	auto reference = price(false);
	CHECK(price(true) == reference);
	con.Rollback();
}

TEST_CASE("CBO exploration retries original expressions after a masked merge stage",
          "[cbo][cbo_exploration_jobs][cbo_stage_merge_closure]") {
	const bool reverse = GENERATE(false, true);
	const bool rooted = GENERATE(false, true);
	const bool sliced = GENERATE(false, true);
	CAPTURE(reverse, rooted, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	idx_t merge_work = 0;
	auto close = [&](bool scheduled, optional<idx_t> cut = nullopt) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(
		    make_uniq<LogicalCrossProduct>(RuleConstant(reverse ? 2 : 1, 42), RuleConstant(reverse ? 1 : 2, 42)));
		auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
		REQUIRE(children.size() == 2);
		auto original = memo.GetRepresentativeExpressionId(children[reverse ? 0 : 1]);
		NativeRuleRegistry registry;
		auto late = RegistryConstantRule("retry_after_merge", 3);
		late.promise = [&](GroupExpressionId expression, NativeRuleContext &context) {
			return expression == original &&
			       context.memo.ResolveGroup(children[0]) == context.memo.ResolveGroup(children[1]);
		};
		auto retry = registry.RegisterRule(std::move(late));
		auto merge = RegistryConstantRule("merge_in_middle_stage", 1);
		merge.legal = [original](const MemoBinding &binding, NativeRuleContext &) {
			return binding.expression == original;
		};
		auto join_groups = registry.RegisterRule(std::move(merge));
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		vector<set<idx_t>> history;
		idx_t stops = 0;
		auto stage = [&](RuleId rule, optional<idx_t> limit = nullopt) {
			const auto before_stage = budget.GetConsumedWork();
			jobs.Prepare(history.size(), jobs.SelectExplorationRules(vector<RuleId> {rule}));
			if (scheduled) {
				SearchScheduler scheduler(budget);
				if (rooted) {
					jobs.ScheduleExploration(scheduler, root);
				} else {
					jobs.ScheduleAllExploration(scheduler);
				}
				while (true) {
					SearchBudget::WorkScope scope(budget, limit.value_or(sliced ? 48 : 10000),
					                              SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
					auto result = scheduler.ExecuteTasks();
					if (result == SchedulerResult::COMPLETED) {
						REQUIRE_FALSE(limit);
						break;
					}
					REQUIRE(result == SchedulerResult::BUDGET_EXHAUSTED);
					REQUIRE(scope.IsSearchStopped());
					REQUIRE(++stops < 128);
					if (limit) {
						CHECK(budget.GetConsumedWork() - before_stage == *limit);
						break;
					}
				}
				if (!limit) {
					CHECK(jobs.GetState(root) == MemoState::EXPLORED);
				}
				if (rule == join_groups && !cut) {
					merge_work = budget.GetConsumedWork() - before_stage;
				}
			} else {
				idx_t iterations = 0;
				idx_t before;
				do {
					REQUIRE(++iterations < 16);
					before = memo.GetVersion();
					for (auto child : children) {
						for (auto expression : memo.GetLogicalGroupExpressions(child)) {
							REQUIRE(search.ApplyRule(expression, rule) == NativeRuleResult::COMPLETED);
						}
					}
				} while (before != memo.GetVersion());
			}
			CHECK_FALSE(budget.IsExhausted());
			const bool merged = memo.ResolveGroup(children[0]) == memo.ResolveGroup(children[1]);
			set<idx_t> tables;
			for (auto child : children) {
				auto members = memo.GetLogicalGroupExpressions(child);
				REQUIRE(members.size() == (merged ? (rule == retry ? 3 : 2) : 1));
				for (auto expression : members) {
					auto &op = memo.GetOperatorSnapshot(expression).GetOperator().Cast<LogicalProjection>();
					tables.insert(op.table_index.index);
				}
			}
			history.push_back(std::move(tables));
			return merged;
		};
		REQUIRE_FALSE(stage(retry));
		const auto published = stage(join_groups, cut);
		if (!published) {
			REQUIRE(cut);
			// Discard the suspended jobs. The retry-only stage must not finish a pending merge.
			REQUIRE_FALSE(stage(retry));
			REQUIRE(history.back() == history.front());
			REQUIRE(stage(join_groups));
		}
		REQUIRE(stage(retry));
		CHECK((stops > 0) == (scheduled && (sliced || cut)));
		return history;
	};
	const vector<set<idx_t>> expected {{1, 2}, {1, 2}, {1, 2, 3}};
	auto serial = close(false);
	CHECK(serial == expected);
	CHECK(close(true) == serial);
	if (!sliced) {
		REQUIRE(merge_work > 0);
		REQUIRE(merge_work < 10000);
		idx_t before_publication = 0;
		idx_t after_publication = 0;
		for (idx_t cut = 0; cut < merge_work; cut++) {
			CAPTURE(cut, merge_work);
			auto trace = close(true, cut);
			if (trace.size() == 5) {
				before_publication++;
				CHECK(trace[1] == serial[0]);
				CHECK(trace[2] == serial[0]);
			} else {
				REQUIRE(trace.size() == 3);
				after_publication++;
			}
			CHECK(trace.front() == serial.front());
			CHECK(trace[trace.size() - 2] == serial[1]);
			CHECK(trace.back() == serial.back());
		}
		CHECK(before_publication > 0);
		CHECK(after_publication > 0);
	}
}

TEST_CASE("CBO resumed binding history preserves opaque and expanded inputs across a reordered merge",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_alias_merge_closure]") {
	const bool expand_left = GENERATE(false, true);
	const bool expand_right = GENERATE(false, true);
	const bool reverse = GENERATE(false, true);
	const bool publish = GENERATE(false, true);
	CAPTURE(expand_left, expand_right, reverse, publish);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto input = [](idx_t table, bool swap) {
		auto plan = RuleConstant(table, 42);
		plan->expressions.push_back(make_uniq<BoundConstantExpression>(Value("alias")));
		if (swap) {
			std::swap(plan->expressions[0], plan->expressions[1]);
		}
		plan->ResolveOperatorTypes();
		return plan;
	};
	auto pattern = [](bool expand) {
		return expand ? MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
		                                                   {MemoPattern::CreateGroupPattern()})
		              : MemoPattern::CreateGroupPattern();
	};
	using Pair = pair<idx_t, idx_t>;
	auto run = [&](bool scheduled, bool bounded, optional_idx cut = optional_idx()) {
		Memo memo;
		auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(input(1, false), input(2, true)));
		const auto expression = memo.GetRepresentativeExpressionId(root);
		const auto children = memo.GetChildGroups(expression);
		vector<Pair> seen, rejected;
		auto table = [](Pair binding) {
			return 100 + 3 * binding.first + binding.second;
		};
		auto verify = [&]() {
			vector<idx_t> expected_tables, actual;
			if (publish) {
				for (auto entry : seen) {
					expected_tables.push_back(table(entry));
				}
			}
			for (auto member : memo.GetLogicalGroupExpressions(root)) {
				if (member == expression) {
					continue;
				}
				const auto &op = memo.GetOperatorSnapshot(member).GetOperator().Cast<LogicalProjection>();
				actual.push_back(op.table_index.index);
				auto mapping = memo.GetGroupSlotMapping(root, memo.GetExpressionGroup(member));
				REQUIRE(mapping == vector<idx_t> {1, 0, 3, 2});
				for (idx_t slot = 0; slot < 4; slot++) {
					auto value = slot == 0 || slot == 3 ? Value::INTEGER(42) : Value("alias");
					CHECK(op.expressions[mapping[slot]]->Cast<BoundConstantExpression>().GetValue() == value);
				}
			}
			std::sort(expected_tables.begin(), expected_tables.end());
			std::sort(actual.begin(), actual.end());
			REQUIRE(actual == expected_tables);
		};
		NativeRuleRegistry registry;
		NativeRuleDefinition rule;
		rule.name = "observe_reordered_merge";
		rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
		rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_CROSS_PRODUCT,
		                                                  {pattern(expand_left), pattern(expand_right)});
		rule.legal = [](const MemoBinding &, NativeRuleContext &) {
			return true;
		};
		rule.generate = [&](const MemoBinding &binding, NativeRuleContext &, NativeCandidateEmitter &emit) {
			REQUIRE(binding.children.size() == 2);
			auto observe = [&](idx_t side, bool expand) -> idx_t {
				const auto &child = binding.children[side];
				REQUIRE(child.group == children[side]);
				REQUIRE(child.expression.IsValid() == expand);
				if (!expand) {
					REQUIRE(child.children.empty());
					return 0;
				}
				const auto owner = memo.GetExpressionGroup(child.expression);
				const auto mapping = memo.GetGroupSlotMapping(child.group, owner);
				const auto &op = memo.GetOperatorSnapshot(child.expression).GetOperator().Cast<LogicalProjection>();
				REQUIRE(mapping.size() == 2);
				CHECK(op.expressions[mapping[side]]->Cast<BoundConstantExpression>().GetValue() == Value::INTEGER(42));
				CHECK(op.expressions[mapping[1 - side]]->Cast<BoundConstantExpression>().GetValue() == Value("alias"));
				return op.table_index.index;
			};
			Pair entry {observe(0, expand_left), observe(1, expand_right)};
			if (publish) {
				auto alt = input(table(entry), true);
				alt->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
				alt->expressions.push_back(make_uniq<BoundConstantExpression>(Value("alias")));
				alt->ResolveOperatorTypes();
				auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(children[0])).at(0);
				if (!emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(alt)).snapshot, {dummy},
				                        {1, 0, 3, 2})) {
					rejected.push_back(entry);
					return;
				}
			}
			seen.push_back(entry);
		};
		auto id = registry.RegisterRule(std::move(rule));
		SearchBudget budget(*con.context, 100000);
		NativeRuleSearch search(optimizer, memo, budget, registry);
		auto &jobs = search.GetMemoSearch();
		auto explore = [&](idx_t stage, optional_idx stop) {
			jobs.Prepare(stage, jobs.SelectExplorationRules(vector<RuleId> {id}));
			if (!scheduled) {
				REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
				verify();
				return;
			}
			SearchScheduler scheduler(budget);
			jobs.ScheduleExploration(scheduler, root);
			if (stop.IsValid()) {
				const auto before_stop = budget.GetConsumedWork();
				SearchBudget::WorkScope scope(budget, stop.GetIndex(), SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
				REQUIRE(scope.IsSearchStopped());
				REQUIRE(budget.GetConsumedWork() - before_stop == stop.GetIndex());
			}
			const optional<idx_t> limit = bounded ? optional<idx_t>(10000) : nullopt;
			SearchBudget::WorkScope resume(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
			REQUIRE(jobs.GetState(root) == MemoState::EXPLORED);
			verify();
		};
		explore(0, optional_idx());
		REQUIRE(seen == vector<Pair> {{expand_left ? 1U : 0U, expand_right ? 2U : 0U}});
		memo.MergeGroups(children[reverse ? 1 : 0], children[reverse ? 0 : 1], {1, 0});
		REQUIRE_FALSE(memo.HasSameOutputCoordinates(children[0], children[1]));
		const auto before = budget.GetConsumedWork();
		explore(0, cut);
		const auto work = budget.GetConsumedWork() - before;
		REQUIRE(rejected.size() <= (cut.IsValid() ? 1U : 0U));
		if (!rejected.empty()) {
			REQUIRE(std::count(seen.begin(), seen.end(), rejected.front()) == 1);
			rejected.clear();
		}
		const auto first = seen;
		explore(0, optional_idx());
		CHECK(seen == first);
		seen.clear();
		explore(1, optional_idx());
		auto sorted = first;
		std::sort(sorted.begin(), sorted.end());
		std::sort(seen.begin(), seen.end());
		CHECK(sorted == seen);
		CHECK_FALSE(budget.IsExhausted());
		CHECK(rejected.empty());
		return make_pair(work, sorted);
	};
	vector<Pair> expected;
	for (idx_t left = 0; left < (expand_left ? 2 : 1); left++) {
		for (idx_t right = 0; right < (expand_right ? 2 : 1); right++) {
			expected.emplace_back(expand_left ? left + 1 : 0, expand_right ? right + 1 : 0);
		}
	}
	REQUIRE(run(false, false).second == expected);
	REQUIRE(run(true, false).second == expected);
	// Local limits enable resumable binding cursors, so measure cutoffs on that same path.
	auto full = run(true, true);
	REQUIRE(full.second == expected);
	REQUIRE(full.first > 0);
	REQUIRE(full.first < 10000);
	for (idx_t cut = 0; cut < full.first; cut++) {
		CAPTURE(cut);
		auto resumed = run(true, true, cut);
		REQUIRE(resumed.second == expected);
	}
}

TEST_CASE("CBO partition covers verify scan repeatability without copying bind data",
          "[cbo][cbo_partition_read_handle]") {
	auto copies = make_shared_ptr<idx_t>(0);
	auto input = RuleScan(5, copies);
	auto &get = input->Cast<LogicalGet>();
	get.function.stability = FunctionStability::CONSISTENT;
	bool repeatable = true;
	SECTION("stable scan") {
	}
	SECTION("non-repeatable sample") {
		auto sample = make_uniq<SampleOptions>();
		sample->sample_size = Value::DOUBLE(50);
		sample->is_percentage = true;
		sample->method = SampleMethod::SYSTEM_SAMPLE;
		get.extra_info.sample_options = std::move(sample);
		repeatable = false;
	}
	SECTION("volatile scan") {
		get.function.stability = FunctionStability::VOLATILE;
		repeatable = false;
	}
	vector<BoundOrderByNode> orders;
	orders.emplace_back(
	    OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(5), ProjectionIndex(0))));
	auto order = make_uniq<LogicalOrder>(std::move(orders));
	order->children.push_back(std::move(input));
	order->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(order));
	auto source = memo.GetRepresentativeExpressionId(root);
	const auto before = *copies;
	auto split = [&]() {
		return NativeCandidatePlan::CreatePartitionedOrder(memo, source, {Value::INTEGER(1)}, TableIndex(10));
	};
	if (repeatable) {
		REQUIRE_NOTHROW(split());
	} else {
		REQUIRE_THROWS_WITH(split(), Catch::Contains("repeatable leaf scan"));
	}
	CHECK(*copies == before);
}

TEST_CASE("CBO partition metadata reads do not copy bound scalar state", "[cbo][cbo_partition_read_handle]") {
	const auto aliased = GENERATE(false, true);
	CAPTURE(aliased);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	auto copies = make_shared_ptr<idx_t>(0);
	auto input = RuleScan(5, copies);
	auto &get = input->Cast<LogicalGet>();
	auto observation = make_shared_ptr<PartitionReadObservation>();
	get.bind_data = cow_ptr<FunctionData>(make_uniq<PartitionReadBindData>(observation));
	get.function.stability = FunctionStability::CONSISTENT;
	get.function.cardinality = [](ClientContext &, const FunctionData *) {
		return make_uniq<NodeStatistics>(5000000);
	};
	get.function.statistics = [](ClientContext &, const FunctionData *data, column_t column) {
		auto &observation = *data->Cast<PartitionReadBindData>().observation;
		if (observation.armed) {
			observation.columns.push_back(column);
		}
		auto result = make_uniq<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
		result->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		NumericStats::SetMin(*result, Value::INTEGER(0));
		NumericStats::SetMax(*result, Value::INTEGER(4999999));
		return result;
	};
	get.function.get_partition_stats = [](ClientContext &, GetPartitionStatsInput &input) {
		auto &observation = *input.bind_data->Cast<PartitionReadBindData>().observation;
		if (observation.armed) {
			observation.partition_calls++;
		}
		return vector<PartitionStatistics>();
	};
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 1+2");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto observe = make_shared_ptr<std::function<void()>>();
	auto guarded = std::move(planner.plan->expressions[0]);
	guarded->Cast<BoundFunctionExpression>().BindInfoMutable() = make_uniq<HistoryCopyGuardData>(observe);
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(5), ProjectionIndex(0))));
	expressions.push_back(std::move(guarded));
	auto projection = make_uniq<LogicalProjection>(TableIndex(10), std::move(expressions));
	projection->children.push_back(std::move(input));
	vector<BoundOrderByNode> orders;
	orders.emplace_back(
	    OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, ColumnBinding(TableIndex(10), ProjectionIndex(0))));
	auto order = make_uniq<LogicalOrder>(std::move(orders));
	order->children.push_back(std::move(projection));
	order->ResolveOperatorTypes();
	unique_ptr<LogicalOperator> tree = std::move(order);
	tree->SetEstimatedCardinality(5000000);
	observation->armed = true;
	PartitionedExecution native(optimizer, tree);
	CHECK(native.GetRangePartitions(*tree).boundaries.empty());
	CHECK(observation->columns == vector<column_t> {0});
	CHECK(observation->partition_calls == 1);
	observation->armed = false;
	observation->columns.clear();
	observation->partition_calls = 0;
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(tree));
	if (aliased) {
		auto projection = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
		auto expression = memo.GetRepresentativeExpressionId(projection);
		auto children = memo.GetChildGroups(expression);
		auto other = memo.GetOperatorSnapshot(expression).CopyOperatorWithoutChildren();
		other->Cast<LogicalProjection>().table_index = TableIndex(20);
		std::swap(other->expressions[0], other->expressions[1]);
		other->children.push_back(memo.CopyRepresentativePlan(children[0]));
		other->ResolveOperatorTypes();
		auto alias = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(other)).snapshot,
		                                        std::move(children));
		memo.MergeGroups(alias.group, projection, {1, 0});
		CHECK_FALSE(memo.HasSameOutputCoordinates(alias.group, projection));
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	REQUIRE(statistics.GetGroupStatistics(root).GetEstimatedRows() == 5000000);
	observation->armed = true;
	idx_t scalar_copies = 0;
	*observe = [&]() {
		scalar_copies++;
	};
	NativeRuleRegistry registry;
	RegisterNativePartitionedExecutionRules(registry);
	NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, statistics);
	REQUIRE(search.ApplyRule(memo.GetRepresentativeExpressionId(root), RuleId(0)) == NativeRuleResult::COMPLETED);
	const idx_t bindings = aliased ? 2 : 1;
	CHECK(search.GetRuleTriggers().size() == bindings);
	for (auto &trigger : search.GetRuleTriggers()) {
		CHECK(trigger.legal);
	}
	CHECK(observation->columns == vector<column_t>(bindings, 0));
	CHECK(observation->partition_calls == bindings);
	CHECK(scalar_copies == 0);
	CHECK(search.GetCandidateRecords().empty());
	*observe = {};
	con.Rollback();
}

TEST_CASE("CBO statistics histories distinguish rolled-back implicit CTE producer instances",
          "[cbo][cbo_rules][cbo_statistics_history_incarnation]") {
	const bool throws = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(99, 42));
	auto dummy = memo.GetChildGroups(memo.GetRepresentativeExpressionId(target))[0];
	auto plan = RuleConstant(3, 1);
	plan->children[0] = make_uniq<LogicalCTERef>(TableIndex(2), TableIndex(77),
	                                             vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto consumer = memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression)[0]);
	idx_t legal_calls = 0;
	vector<Value> observed_values;
	GroupId provisional;
	GroupExpressionId provisional_expression;
	idx_t provisional_identity = 0;
	optional_ptr<NativeStatisticsProvider> provider;
	shared_ptr<const NativeStatisticsDependencies> proof;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("implicit_producer_instance");
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		legal_calls++;
		if (!proof) {
			provider = context.GetStatistics();
			proof = provider->GetDependencies(root);
			REQUIRE(proof);
		}
		provisional = context.GetStatistics().GetCTEProducerGroup(consumer);
		provisional_expression = context.memo.GetRepresentativeExpressionId(provisional);
		provisional_identity = context.memo.GetLogicalMembersVersion(provisional).group_identity;
		auto view = context.GetStatistics().GetGroupStatistics(provisional);
		REQUIRE(view.columns[0].statistics);
		observed_values.push_back(NumericStats::Min(*view.columns[0].statistics));
		return false;
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto candidate = [&](int32_t value) {
		NativeCandidatePlan result;
		auto producer =
		    result.AddExpression(RuleConstantSnapshot(55, value), {NativeCandidateInput::ExistingGroup(dummy)});
		auto cte = make_uniq<LogicalMaterializedCTE>("history_cte", TableIndex(77), 1, RuleConstant(55, value),
		                                             memo.CopyRepresentativePlan(root),
		                                             CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		cte->ResolveOperatorTypes();
		auto definition = result.AddExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(cte)).snapshot,
		    {NativeCandidateInput::NewExpression(producer), NativeCandidateInput::ExistingGroup(root)});
		auto parent = RuleConstant(88, 42);
		parent->children[0] = memo.CopyRepresentativePlan(root);
		parent->ResolveOperatorTypes();
		result.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
		                     {NativeCandidateInput::NewExpression(definition)});
		return result;
	};
	auto groups = memo.GetGroupCount();
	auto expressions = memo.GetExpressionCount();
	idx_t permits = 0;
	auto permit = [&]() {
		if (++permits < 3) {
			return true;
		}
		REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
		REQUIRE(legal_calls == 1);
		if (throws) {
			throw InvalidInputException("discard provisional CTE history fixture");
		}
		return false;
	};
	if (throws) {
		CHECK_THROWS_WITH(memo.InsertEquivalentPlan(target, candidate(7), {}, permit),
		                  Catch::Contains("discard provisional CTE history fixture"));
	} else {
		CHECK_FALSE(memo.InsertEquivalentPlan(target, candidate(7), {}, permit));
	}
	REQUIRE(permits == 3);
	REQUIRE(memo.GetGroupCount() == groups);
	REQUIRE(memo.GetExpressionCount() == expressions);
	REQUIRE(provisional.IsValid());
	CHECK_THROWS_WITH(search.ApplyRule(expression, id), Catch::Contains("producer definition"));
	REQUIRE(memo.InsertEquivalentPlan(target, candidate(9)));
	auto live = provider->DependenciesAreLive(*proof);
	REQUIRE(live);
	CHECK_FALSE(*live);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto current = statistics.GetCTEProducerGroup(consumer);
	REQUIRE(current == provisional);
	REQUIRE(memo.GetRepresentativeExpressionId(current) == provisional_expression);
	CHECK(memo.GetLogicalMembersVersion(current).group_identity != provisional_identity);
	auto fresh = statistics.GetGroupStatistics(current);
	REQUIRE(fresh.columns[0].statistics);
	CHECK(NumericStats::Min(*fresh.columns[0].statistics) == Value::INTEGER(9));
	REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(legal_calls == 2);
	REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	CHECK(legal_calls == 2);
	vector<Value> expected_values {Value::INTEGER(7), Value::INTEGER(9)};
	CHECK(observed_values == expected_values);
	con.Rollback();
}

TEST_CASE("CBO statistics histories borrow query dependency proofs after unrelated changes",
          "[cbo][cbo_rules][cbo_statistics_dependency_handles]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	for (idx_t table = 2; table <= 16; table++) {
		auto parent = RuleConstant(table, 42);
		parent->children[0] = std::move(plan);
		parent->ResolveOperatorTypes();
		plan = std::move(parent);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	idx_t calls = 0;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("query_dependency_proof");
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	for (idx_t step = 0; step < 2; step++) {
		if (step) {
			memo.InsertLogicalPlan(RuleConstant(100, 99));
		}
		auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
		REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before <= 12);
		CHECK(calls == 1);
	}
	con.Rollback();
}

TEST_CASE("CBO statistics dependency collection reuses the structural binding walk",
          "[cbo][cbo_rules][cbo_application_dependencies][cbo_binding_statistics_walk]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalCrossProduct>(RuleConstant(1, 42), RuleConstant(2, 17)));
	auto head = memo.GetRepresentativeExpressionId(root);
	const auto &children = memo.GetChildGroups(head);
	auto left_expression = memo.GetRepresentativeExpressionId(children[0]);
	const vector<GroupId> groups {root, children[1], children[0], memo.GetChildGroups(left_expression)[0]};
	vector<idx_t> work;
	for (auto dependency : {NativeRuleDependency::BINDING_LAYOUTS, NativeRuleDependency::BINDING_STATISTICS}) {
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		for (auto group : groups) {
			REQUIRE(statistics.GetDependencies(group));
		}
		const auto start = budget.GetConsumedWork(SearchWork::CONTEXT);
		idx_t calls = 0;
		NativeRuleDefinition rule;
		rule.name = "observe_statistics_binding_work";
		rule.dependency = dependency;
		rule.pattern = MemoPattern::CreateOperatorPattern(
		    LogicalOperatorType::LOGICAL_CROSS_PRODUCT,
		    {MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
		                                        {MemoPattern::CreateGroupPattern()}),
		     MemoPattern::CreateGroupPattern()});
		rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
			calls++;
			work.push_back(budget.GetConsumedWork(SearchWork::CONTEXT) - start);
			return false;
		};
		rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
		};
		NativeRuleRegistry registry;
		auto id = registry.RegisterRule(std::move(rule));
		NativeRuleSearch search(optimizer, memo, budget, registry, nullopt, statistics);
		REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
		REQUIRE(search.ApplyRule(head, id) == NativeRuleResult::COMPLETED);
		CHECK(calls == 1);
	}
	REQUIRE(work.size() == 2);
	CHECK(work[1] == work[0] + groups.size());
	con.Rollback();
}

namespace {
pair<GroupId, GroupId> InsertStatisticsCTEInputs(Memo &memo, idx_t count) {
	vector<unique_ptr<LogicalOperator>> inputs;
	for (idx_t i = 0; i < count; i++) {
		inputs.push_back(make_uniq<LogicalCTERef>(TableIndex(10 + i), TableIndex(100 + i),
		                                          vector<LogicalType> {LogicalType::INTEGER},
		                                          vector<Identifier> {"v"}));
	}
	unique_ptr<LogicalOperator> plan =
	    make_uniq<LogicalSetOperation>(TableIndex(200), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	for (idx_t i = 0; i < count; i++) {
		auto definition =
		    make_uniq<LogicalMaterializedCTE>("validation", TableIndex(100 + i), 1, RuleConstant(300 + i, 7),
		                                      std::move(plan), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		definition->ResolveOperatorTypes();
		plan = std::move(definition);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto producer = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	for (idx_t i = 0; i < count; i++) {
		root = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[1];
	}
	return {root, producer};
}
} // namespace

TEST_CASE("CBO statistics proofs check liveness in one step and resume auxiliary validation",
          "[cbo][cbo_rules][cbo_statistics_dependency_handles]") {
	const bool replace_producer = GENERATE(false, true);
	const auto slice = GENERATE(idx_t(1), idx_t(7));
	CAPTURE(replace_producer, slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const auto inputs = InsertStatisticsCTEInputs(memo, 24);
	const auto root = inputs.first;
	const auto producer = inputs.second;
	const auto root_version = memo.GetLogicalPropertiesVersion(root);
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto first = statistics.GetDependencies(root);
	REQUIRE(first);
	memo.InsertLogicalPlan(RuleConstant(500, 99));
	{
		SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto live = statistics.DependenciesAreLive(*first);
		REQUIRE(live);
		CHECK(*live);
	}
	shared_ptr<const NativeStatisticsDependencies> current;
	for (idx_t attempt = 0; attempt < 512; attempt++) {
		{
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			const auto before = budget.GetConsumedWork();
			current = statistics.GetDependencies(root);
			CHECK(budget.GetConsumedWork() - before <= slice);
			if (current) {
				break;
			}
			REQUIRE(scope.IsSearchStopped());
		}
		if (attempt == 0 && replace_producer) {
			const auto replacement = memo.InsertLogicalPlan(RuleConstant(501, 7));
			memo.MergeGroups(replacement, producer);
			REQUIRE(memo.ResolveGroup(producer) == replacement);
			REQUIRE(memo.GetLogicalPropertiesVersion(root) == root_version);
		}
	}
	REQUIRE(current);
	CHECK((current != first) == replace_producer);
	CHECK(statistics.GetDependencies(root) == current);
	con.Rollback();
}

TEST_CASE("CBO statistics proof budgets include alias composition and child registration",
          "[cbo][cbo_rules][cbo_statistics_proof_layout]") {
	const auto slice = GENERATE(idx_t(1), idx_t(7), idx_t(2000));
	CAPTURE(slice);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 65;
	auto wide = [&](idx_t table) {
		auto projection = RuleConstant(table, 0);
		for (idx_t i = 1; i < width; i++) {
			projection->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
		}
		projection->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(projection));
	};
	auto alias = wide(100);
	auto owner = wide(101);
	vector<idx_t> reversed;
	vector<unique_ptr<LogicalOperator>> inputs;
	for (idx_t i = 0; i < width; i++) {
		reversed.push_back(width - 1 - i);
		inputs.push_back(RuleConstant(i + 1, NumericCast<int32_t>(i)));
	}
	memo.MergeGroups(owner, alias, std::move(reversed));
	REQUIRE(memo.ResolveGroup(alias) == owner);
	auto plan =
	    make_uniq<LogicalSetOperation>(TableIndex(102), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto measure = [&](GroupId group) {
		const auto start = budget.GetConsumedWork();
		shared_ptr<const NativeStatisticsDependencies> proof;
		for (idx_t attempt = 0; attempt < 2000 && !proof; attempt++) {
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			const auto before = budget.GetConsumedWork();
			proof = statistics.GetDependencies(group);
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE((proof || scope.IsSearchStopped()));
		}
		REQUIRE(proof);
		const auto work = budget.GetConsumedWork() - start;
		CHECK(statistics.GetDependencies(group) == proof);
		return work;
	};
	const auto direct = measure(owner);
	const auto mapped = measure(alias);
	CHECK(mapped >= direct + width);
	const auto branches = measure(root);
	// Each projection and its dummy input require a visit, an output slot and an incoming edge.
	CHECK(branches >= 6 * width);
	SearchBudget serial_budget(*con.context, 20000);
	NativeStatisticsProvider serial(*con.context, memo, serial_budget);
	const auto start = serial_budget.GetConsumedWork();
	REQUIRE(serial.GetDependencies(owner));
	REQUIRE(serial.GetDependencies(alias));
	REQUIRE(serial.GetDependencies(root));
	CHECK(serial_budget.GetConsumedWork() - start == direct + mapped + branches);
	con.Rollback();
}

TEST_CASE("CBO statistics dependency proofs resume traversal and output slots",
          "[cbo][cbo_rules][cbo_statistics_dependency_handles]") {
	const bool change_revision = GENERATE(false, true);
	CAPTURE(change_revision);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 65;
	vector<unique_ptr<LogicalOperator>> inputs;
	for (idx_t i = 0; i < width; i++) {
		inputs.push_back(RuleConstant(i + 1, NumericCast<int32_t>(i)));
	}
	auto union_plan =
	    make_uniq<LogicalSetOperation>(TableIndex(100), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	union_plan->ResolveOperatorTypes();
	const auto many_inputs = memo.InsertLogicalPlan(std::move(union_plan));
	auto wide_projection = [&](idx_t table) {
		auto projection = RuleConstant(table, 42);
		for (idx_t i = 1; i < width; i++) {
			projection->expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
		}
		projection->ResolveOperatorTypes();
		return memo.InsertLogicalPlan(std::move(projection));
	};
	const auto many_slots = wide_projection(101);
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto read = [&](GroupId group) {
		SearchBudget::WorkScope scope(budget, 7, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		auto result = statistics.GetDependencies(group);
		CHECK(budget.GetConsumedWork() - before <= 7);
		if (!result) {
			REQUIRE(scope.IsSearchStopped());
		}
		return result;
	};
	shared_ptr<const NativeStatisticsDependencies> input_proof;
	shared_ptr<const NativeStatisticsDependencies> slot_proof;
	for (idx_t i = 0; i < 128 && (!input_proof || !slot_proof); i++) {
		if (!input_proof) {
			input_proof = read(many_inputs);
		}
		if (!slot_proof) {
			slot_proof = read(many_slots);
		}
		if (change_revision && i == 0) {
			REQUIRE_FALSE(input_proof);
			REQUIRE_FALSE(slot_proof);
			vector<idx_t> reversed;
			for (idx_t slot = width; slot > 0; slot--) {
				reversed.push_back(slot - 1);
			}
			const auto replacement = wide_projection(102);
			memo.MergeGroups(replacement, many_slots, std::move(reversed));
			REQUIRE(memo.ResolveGroup(many_slots) == replacement);
			REQUIRE(memo.GetOutputSlotMapping(many_slots).front() == width - 1);
		}
	}
	REQUIRE(input_proof);
	REQUIRE(slot_proof);
	CHECK(input_proof != slot_proof);
	CHECK(statistics.GetDependencies(many_inputs) == input_proof);
	CHECK(statistics.GetDependencies(many_slots) == slot_proof);
	const auto owner = memo.ResolveGroup(many_slots);
	memo.MergeGroups(owner, wide_projection(103));
	CHECK(statistics.GetDependencies(many_slots) == slot_proof);
	con.Rollback();
}

TEST_CASE("CBO statistics dependency proofs keep query scope and exact logical reads",
          "[cbo][cbo_rules][cbo_statistics_dependency_handles]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	{
		SearchBudget::WorkScope scope(budget, 1);
		CHECK_THROWS_AS(statistics.GetDependencies(root), SearchBudget::WorkLimitReached);
	}
	auto first = statistics.GetDependencies(root);
	REQUIRE(first);
	CHECK(statistics.GetDependencies(root) == first);
	auto alternative = RuleConstant(100, 42);
	alternative->expressions[0] = BoundCastExpression::AddCastToType(
	    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(42)), LogicalType::INTEGER);
	alternative->ResolveOperatorTypes();
	memo.InsertEquivalentExpression(root, NativeOperatorSnapshot::CaptureOperator(std::move(alternative)).snapshot,
	                                memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)));
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == 2);
	CHECK(statistics.GetDependencies(root) == first);
	NativeStatisticsProvider peer(*con.context, memo, budget);
	CHECK_THROWS_WITH(peer.DependenciesAreLive(*first), Catch::Contains("Foreign CBO statistics dependency proof"));
	con.Rollback();
	CHECK_THROWS_WITH(statistics.GetDependencies(root), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO statistics exploration completion survives unrelated logical changes",
          "[cbo][cbo_rules][cbo_statistics_exploration_completion]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	unique_ptr<LogicalOperator> plan = RuleConstant(1, 42);
	for (idx_t i = 0; i < 8; i++) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(std::move(plan));
		filter->ResolveOperatorTypes();
		plan = std::move(filter);
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "statistics_completion_dependencies";
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 8);
	auto properties = memo.GetLogicalPropertiesVersion(root);
	memo.InsertLogicalPlan(RuleConstant(99, 7));
	REQUIRE(properties == memo.GetLogicalPropertiesVersion(root));
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before <= 8);
	CHECK(calls == 8);
	con.Rollback();
	CHECK_THROWS_WITH(jobs.ScheduleExploration(scheduler, root), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO exploration completion resumes collecting auxiliary statistics from a published application",
          "[cbo][cbo_rules][cbo_statistics_exploration_completion]") {
	const bool wide_application = GENERATE(false, true);
	CAPTURE(wide_application);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const idx_t inputs = 24;
	const auto ctes = InsertStatisticsCTEInputs(memo, inputs);
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(memo.CopyRepresentativePlan(ctes.first));
	filter->ResolveOperatorTypes();
	const auto root = memo.InsertLogicalPlan(std::move(filter));
	const auto expression = memo.GetRepresentativeExpressionId(root);

	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("wide_auxiliary_completion");
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	auto child_pattern = MemoPattern::CreateGroupPattern();
	if (wide_application) {
		vector<MemoPattern> children(inputs, MemoPattern::CreateGroupPattern());
		child_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_UNION, std::move(children));
	}
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {std::move(child_pattern)});
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	const auto id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 20000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	REQUIRE(search.ApplyRule(expression, id) == NativeRuleResult::COMPLETED);
	REQUIRE(calls == 1);
	if (wide_application) {
		memo.InsertLogicalPlan(RuleConstant(602, 99));
	}

	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t attempt = 0; attempt < 128 && result == SchedulerResult::BUDGET_EXHAUSTED; attempt++) {
		SearchBudget::WorkScope scope(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		result = search.Explore(root);
		CHECK(budget.GetConsumedWork() - before <= 24);
		if (result == SchedulerResult::BUDGET_EXHAUSTED) {
			REQUIRE(scope.IsSearchStopped());
		}
	}
	REQUIRE(result == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(calls == 1);
	memo.InsertLogicalPlan(RuleConstant(600, 99));
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	auto properties = memo.GetLogicalPropertiesVersion(root);
	auto producer = memo.InsertLogicalPlan(RuleConstant(601, 7));
	memo.MergeGroups(producer, ctes.second);
	CHECK(memo.GetLogicalPropertiesVersion(root) == properties);
	CHECK(jobs.GetState(root) == MemoState::UNEXPLORED);
	con.Rollback();
}

TEST_CASE("CBO revisits selected filter inputs when an implicit CTE producer merges",
          "[cbo][cbo_application_dependencies][cbo_exploration_closure][cbo_external_selection]") {
	const bool empty = GENERATE(false, true);
	const bool sliced = GENERATE(false, true);
	CAPTURE(empty, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto peer = memo.InsertLogicalPlan(RuleConstant(66, 7));
	auto fallback = memo.InsertLogicalPlan(RuleConstant(88, 7));
	auto query = RuleConstant(3, 42);
	query->children[0] = make_uniq<LogicalCTERef>(TableIndex(2), TableIndex(77),
	                                              vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(std::move(query));
	auto definition = make_uniq<LogicalMaterializedCTE>("external_selection", TableIndex(77), 1, RuleConstant(55, 7),
	                                                    std::move(filter), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	definition->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(definition));
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto producer = children[0];
	auto parent = children[1];
	auto target = memo.GetChildGroups(memo.GetRepresentativeExpressionId(parent))[0];
	auto head = memo.GetRepresentativeExpressionId(target);
	auto input = memo.GetChildGroups(head)[0];
	auto consumer = memo.GetRepresentativeExpressionId(input);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("external_selection");
	rule.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalProjection>().table_index == TableIndex(3);
	};
	rule.dependency = NativeRuleDependency::BINDING_FILTER_PROPERTIES;
	rule.filter_inputs = [&](const MemoBinding &, const Memo &current) {
		if (current.ResolveGroup(producer) == peer) {
			return vector<GroupId> {peer};
		}
		return empty ? vector<GroupId> {} : vector<GroupId> {fallback};
	};
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return memo.ResolveGroup(producer) == peer;
	};
	rule.generate = [&](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &emit) {
		auto plan = RuleConstant(99, 42);
		plan->children[0] = memo.CopyRepresentativePlan(input);
		plan->ResolveOperatorTypes();
		emit.EmitCandidate(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot, {input});
	};
	registry.RegisterRule(std::move(rule));
	auto statistics = RegistryConstantRule("external_selection_statistics");
	statistics.root_predicate = [](const LogicalOperator &op) {
		return op.Cast<LogicalProjection>().table_index == TableIndex(3);
	};
	statistics.dependency = NativeRuleDependency::BINDING_STATISTICS;
	statistics.statistics_boundary_type = LogicalOperatorType::LOGICAL_CTE_REF;
	vector<GroupId> sources;
	statistics.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		sources.push_back(memo.ResolveGroup(context.GetStatistics().GetCTEProducerGroup(consumer)));
		return false;
	};
	registry.RegisterRule(std::move(statistics));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto explore = [&]() {
		if (!sliced) {
			REQUIRE(search.Explore(parent) == SchedulerResult::COMPLETED);
		} else {
			auto result = SchedulerResult::BUDGET_EXHAUSTED;
			for (idx_t i = 0; i < 4096 && result == SchedulerResult::BUDGET_EXHAUSTED; i++) {
				SearchBudget::WorkScope scope(budget, 8, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				const auto before = budget.GetConsumedWork();
				result = search.Explore(parent);
				REQUIRE(budget.GetConsumedWork() - before <= 8);
			}
			REQUIRE(result == SchedulerResult::COMPLETED);
		}
		CHECK(search.GetMemoSearch().GetState(parent) == MemoState::EXPLORED);
	};
	explore();
	REQUIRE(calls == 1);
	REQUIRE(sources == vector<GroupId> {producer});
	auto version = memo.GetLogicalPropertiesVersion(parent);
	memo.InsertLogicalPlan(RuleConstant(91, 9));
	explore();
	REQUIRE(calls == 1);
	REQUIRE(sources == vector<GroupId> {producer});
	REQUIRE(search.GetCandidateRecords().empty());
	memo.MergeGroups(peer, producer, {0});
	REQUIRE(version == memo.GetLogicalPropertiesVersion(parent));
	explore();
	CHECK(sources == vector<GroupId> {producer, peer});
	CHECK(calls == 2);
	CHECK(search.GetCandidateRecords().size() == 1);
	CHECK(memo.GetLogicalGroupExpressions(target).size() == 2);
	explore();
	CHECK(calls == 2);
	CHECK(search.GetCandidateRecords().size() == 1);
	con.Rollback();
}

TEST_CASE("CBO statistics exploration completion tracks implicit CTE producers through parents",
          "[cbo][cbo_rules][cbo_statistics_exploration_completion]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto peer = memo.InsertLogicalPlan(RuleConstant(66, 7));
	auto query = RuleConstant(3, 1);
	query->children[0] = make_uniq<LogicalCTERef>(TableIndex(2), TableIndex(77),
	                                              vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
	for (idx_t i = 0; i < 2; i++) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->children.push_back(std::move(query));
		query = std::move(filter);
	}
	auto definition = make_uniq<LogicalMaterializedCTE>("completion_cte", TableIndex(77), 1, RuleConstant(55, 7),
	                                                    std::move(query), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
	definition->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(definition));
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	auto producer = children[0];
	auto parent = children[1];
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "implicit_statistics_completion_dependencies";
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &context) {
		calls++;
		auto view = context.GetStatistics().GetGroupStatistics(binding.group);
		REQUIRE(view.columns[0].statistics);
		CHECK(NumericStats::Min(*view.columns[0].statistics) == Value::INTEGER(1));
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	jobs.ScheduleExploration(scheduler, parent);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(calls == 2);
	auto properties = memo.GetLogicalPropertiesVersion(parent);
	memo.InsertLogicalPlan(RuleConstant(99, 9));
	{
		SearchBudget::WorkScope scope(budget, 0);
		CHECK_THROWS_AS(jobs.GetState(parent), SearchBudget::WorkLimitReached);
	}
	CHECK(jobs.GetState(parent) == MemoState::EXPLORED);
	jobs.ScheduleExploration(scheduler, parent);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 2);
	memo.MergeGroups(peer, producer, {0});
	REQUIRE(properties == memo.GetLogicalPropertiesVersion(parent));
	REQUIRE(memo.ResolveGroup(producer) != producer);
	CHECK(jobs.GetState(parent) == MemoState::UNEXPLORED);
	jobs.ScheduleExploration(scheduler, parent);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 4);
	CHECK(jobs.GetState(parent) == MemoState::EXPLORED);
	con.Rollback();
}

TEST_CASE("CBO statistics completion rejects replaced definitions with surviving producers",
          "[cbo][cbo_rules][cbo_statistics_definition_completion]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto first = memo.InsertLogicalPlan(RuleConstant(55, 7));
	auto second = memo.InsertLogicalPlan(RuleConstant(66, 9));
	REQUIRE(first != second);
	auto target = memo.InsertLogicalPlan(RuleConstant(99, 42));
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(make_uniq<LogicalCTERef>(
	    TableIndex(2), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"}));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto consumer =
	    memo.GetRepresentativeExpressionId(memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0]);
	NativeRuleRegistry registry;
	idx_t calls = 0;
	vector<GroupId> observed;
	vector<Value> values;
	NativeRuleDefinition rule;
	rule.name = "definition_owner_completion";
	rule.dependency = NativeRuleDependency::BINDING_STATISTICS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	const bool read_in_promise = GENERATE(false, true);
	auto observe = [&](NativeRuleContext &context) {
		calls++;
		auto source = context.GetStatistics().GetCTEProducerGroup(consumer);
		observed.push_back(source);
		auto view = context.GetStatistics().GetGroupStatistics(source);
		REQUIRE(view.columns[0].statistics);
		values.push_back(NumericStats::Min(*view.columns[0].statistics));
	};
	if (read_in_promise) {
		rule.promise = [&](GroupExpressionId, NativeRuleContext &context) {
			observe(context);
			return true;
		};
	}
	rule.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		if (!read_in_promise) {
			observe(context);
		}
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	auto candidate = [&](GroupId producer) {
		NativeCandidatePlan result;
		auto definition = make_uniq<LogicalMaterializedCTE>(
		    "definition_owner", TableIndex(77), 1, memo.CopyRepresentativePlan(producer),
		    memo.CopyRepresentativePlan(root), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		definition->ResolveOperatorTypes();
		auto cte = result.AddExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(definition)).snapshot,
		    {NativeCandidateInput::ExistingGroup(producer), NativeCandidateInput::ExistingGroup(root)});
		auto parent = RuleConstant(88, 42);
		parent->children[0] = memo.CopyRepresentativePlan(root);
		parent->ResolveOperatorTypes();
		result.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
		                     {NativeCandidateInput::NewExpression(cte)});
		return result;
	};
	auto properties = memo.GetLogicalPropertiesVersion(root);
	auto first_version = memo.GetLogicalPropertiesVersion(first);
	idx_t permits = 0;
	auto permit = [&]() {
		if (++permits < 2) {
			return true;
		}
		jobs.ScheduleExploration(scheduler, root);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		REQUIRE(calls == 1);
		return false;
	};
	CHECK_FALSE(memo.InsertEquivalentPlan(target, candidate(first), {}, permit));
	REQUIRE(permits == 2);
	REQUIRE(memo.InsertEquivalentPlan(target, candidate(second)));
	REQUIRE(properties == memo.GetLogicalPropertiesVersion(root));
	REQUIRE(first_version == memo.GetLogicalPropertiesVersion(first));
	NativeStatisticsProvider fresh(*con.context, memo, budget);
	REQUIRE(fresh.GetCTEProducerGroup(consumer) == second);
	auto current = fresh.GetGroupStatistics(second);
	REQUIRE(current.columns[0].statistics);
	REQUIRE(NumericStats::Min(*current.columns[0].statistics) == Value::INTEGER(9));
	CHECK(jobs.GetState(root) == MemoState::UNEXPLORED);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 2);
	vector<GroupId> expected {first, second};
	CHECK(observed == expected);
	vector<Value> expected_values {Value::INTEGER(7), Value::INTEGER(9)};
	CHECK(values == expected_values);
	con.Rollback();
}

TEST_CASE("CBO exploration distinguishes equal Memo versions after candidate rollback",
          "[cbo][cbo_rules][cbo_revision_identity]") {
	const bool global = GENERATE(false, true);
	CAPTURE(global);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto first = memo.InsertLogicalPlan(RuleConstant(55, 7));
	auto second = memo.InsertLogicalPlan(RuleConstant(66, 9));
	auto target = memo.InsertLogicalPlan(RuleConstant(99, 42));
	auto projection = RuleConstant(90, 42);
	projection->children[0] = make_uniq<LogicalCTERef>(
	    TableIndex(2), TableIndex(77), vector<LogicalType> {LogicalType::INTEGER}, vector<Identifier> {"k"});
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(std::move(projection));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto projected = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	auto consumer =
	    memo.GetRepresentativeExpressionId(memo.GetChildGroups(memo.GetRepresentativeExpressionId(projected))[0]);
	NativeRuleRegistry registry;
	vector<Value> values;
	NativeRuleDefinition rule;
	rule.name = "rollback_revision_identity";
	rule.dependency = global ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_STATISTICS;
	rule.pattern =
	    MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &context) {
		auto source = context.GetStatistics().GetCTEProducerGroup(consumer);
		auto view = context.GetStatistics().GetGroupStatistics(source);
		REQUIRE(view.columns[0].statistics);
		values.push_back(NumericStats::Min(*view.columns[0].statistics));
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	SearchScheduler scheduler(budget);
	MemoRequestRegistry requests(memo);
	shared_ptr<const NativeStatisticsSnapshot> retained;
	auto candidate = [&](GroupId producer, bool provisional) {
		NativeCandidatePlan result;
		auto definition = make_uniq<LogicalMaterializedCTE>(
		    "revision_owner", TableIndex(77), 1, memo.CopyRepresentativePlan(producer),
		    memo.CopyRepresentativePlan(root), CTEMaterialize::CTE_MATERIALIZE_ALWAYS);
		definition->ResolveOperatorTypes();
		auto last = result.AddExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(definition)).snapshot,
		    {NativeCandidateInput::ExistingGroup(producer), NativeCandidateInput::ExistingGroup(root)});
		if (provisional) {
			for (idx_t table : {idx_t(88), idx_t(89)}) {
				auto parent = RuleConstant(table, 42);
				parent->children[0] = memo.CopyRepresentativePlan(root);
				parent->ResolveOperatorTypes();
				last = result.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
				                            {NativeCandidateInput::NewExpression(last)});
			}
		}
		return result;
	};
	auto properties = memo.GetLogicalPropertiesVersion(root);
	auto first_version = memo.GetLogicalPropertiesVersion(first);
	idx_t permits = 0;
	auto original_revision = memo.GetRevision();
	idx_t provisional_version = DConstants::INVALID_INDEX;
	idx_t provisional_revision = DConstants::INVALID_INDEX;
	auto permit = [&]() {
		if (++permits < 3) {
			return true;
		}
		provisional_version = memo.GetVersion();
		provisional_revision = memo.GetRevision();
		jobs.ScheduleExploration(scheduler, root);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		REQUIRE(values == vector<Value> {Value::INTEGER(7)});
		NativeStatisticsProvider snapshots(*con.context, memo, budget);
		retained = snapshots.GetGroupStatisticsSnapshot(root);
		REQUIRE(retained->HasCurrentGroup(memo, budget));
		requests.Insert(root, 17, OptimizationContextId(5));
		REQUIRE(requests.Lookup(root, 17).size() == 1);
		return false;
	};
	CHECK_FALSE(memo.InsertEquivalentPlan(target, candidate(first, true), {}, permit));
	REQUIRE(permits == 3);
	REQUIRE(memo.GetRevision() == original_revision);
	REQUIRE(memo.InsertEquivalentPlan(target, candidate(second, false)));
	REQUIRE(memo.GetVersion() == provisional_version);
	REQUIRE(memo.GetRevision() != provisional_revision);
	REQUIRE(properties == memo.GetLogicalPropertiesVersion(root));
	REQUIRE(first_version == memo.GetLogicalPropertiesVersion(first));
	NativeStatisticsProvider fresh(*con.context, memo, budget);
	REQUIRE(fresh.GetCTEProducerGroup(consumer) == second);
	CHECK(requests.Lookup(root, 17).empty());
	CHECK(memo.GetOptimizationContextCount(root) == 0);
	REQUIRE(retained);
	CHECK_FALSE(retained->HasCurrentGroup(memo, budget));
	CHECK(jobs.GetState(root) == MemoState::UNEXPLORED);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	vector<Value> expected {Value::INTEGER(7), Value::INTEGER(9)};
	CHECK(values == expected);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	requests.Insert(root, 17, OptimizationContextId(6));
	vector<OptimizationContextId> expected_requests {OptimizationContextId(6)};
	CHECK(requests.Lookup(root, 17) == expected_requests);
	CHECK(memo.GetOptimizationContextCount(root) == 1);
	con.Rollback();
}

TEST_CASE("CBO queued exploration expires with a rolled back group",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_queued_group_rollback]") {
	const bool reuse_slot = GENERATE(false, true);
	const bool queue_expression = GENERATE(false, true);
	CAPTURE(reuse_slot, queue_expression);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto target = memo.InsertLogicalPlan(RuleConstant(10, 42));
	auto input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(target))[0];
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "queued_group_rollback";
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	NativeCandidatePlan candidate;
	auto child = candidate.AddExpression(RuleConstantSnapshot(20, 7), {NativeCandidateInput::ExistingGroup(input)});
	auto parent = RuleConstant(21, 42);
	parent->children[0] = RuleConstant(20, 7);
	parent->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
	                        {NativeCandidateInput::NewExpression(child)});
	auto provisional = GroupId(memo.GetGroupCount());
	GroupExpressionId provisional_expression;
	idx_t provisional_identity = DConstants::INVALID_INDEX;
	idx_t permits = 0;
	REQUIRE_FALSE(memo.InsertEquivalentPlan(target, std::move(candidate), {}, [&]() {
		if (++permits == 1) {
			return true;
		}
		REQUIRE(provisional.index < memo.GetGroupCount());
		provisional_identity = memo.GetLogicalMembersVersion(provisional).group_identity;
		provisional_expression = memo.GetRepresentativeExpressionId(provisional);
		jobs.ScheduleExploration(scheduler, provisional);
		if (queue_expression) {
			SearchBudget::WorkScope scope(budget, 3, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
			idx_t created = 0;
			for (auto &event : events) {
				if (event.key.type == SearchTaskType::EXPLORE_EXPRESSION) {
					REQUIRE(event.key.object == provisional_expression.index);
					REQUIRE(event.type != SearchEventType::STARTED);
					created += event.type == SearchEventType::CREATED;
				}
			}
			REQUIRE(created == 1);
		}
		return false;
	}));
	REQUIRE(permits == 2);
	REQUIRE(provisional.index == memo.GetGroupCount());
	if (reuse_slot) {
		auto replacement = memo.InsertLogicalPlan(RuleConstant(30, 9));
		REQUIRE(replacement == provisional);
		REQUIRE(memo.GetRepresentativeExpressionId(replacement) == provisional_expression);
		REQUIRE(memo.GetLogicalMembersVersion(replacement).group_identity != provisional_identity);
	} else {
		REQUIRE(memo.GetExpressionCount() == provisional_expression.index);
	}
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(calls == 0);
	if (reuse_slot) {
		CHECK(jobs.GetState(provisional) == MemoState::UNEXPLORED);
		jobs.ScheduleExploration(scheduler, provisional);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		CHECK(calls == 1);
		CHECK(jobs.GetState(provisional) == MemoState::EXPLORED);
	}
}

namespace {
class InterleaveSearchTask : public SearchJob {
public:
	InterleaveSearchTask(const vector<SearchEvent> &events, SearchEventType event_type, SearchTaskType task_type,
	                     idx_t object, std::function<void()> interleave)
	    : events(events), event_type(event_type), task_type(task_type), object(object),
	      interleave(std::move(interleave)) {
	}

	SearchJobResult Execute() override {
		while (next_event < events.size()) {
			auto &event = events[next_event++];
			if (event.type == event_type && event.key.type == task_type && event.key.object == object) {
				interleave();
				return SearchJobResult::COMPLETED;
			}
		}
		return SearchJobResult::YIELD;
	}

private:
	const vector<SearchEvent> &events;
	SearchEventType event_type;
	SearchTaskType task_type;
	idx_t object;
	std::function<void()> interleave;
	idx_t next_event = 0;
};
} // namespace

TEST_CASE("CBO queued transforms recheck a newly published application before matching",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_dispatch_precheck]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const auto root = memo.InsertLogicalPlan(RuleConstant(1, 42));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("observe_application_published_after_dispatch");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	const auto rule_id = registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, events);
	jobs.ScheduleExploration(scheduler, root);
	optional_idx matching_after_publication;
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(
	                          events, SearchEventType::CREATED, SearchTaskType::TRANSFORM, expression.index, [&] {
		                          REQUIRE(calls == 0);
		                          REQUIRE(search.ApplyRule(expression, rule_id) == NativeRuleResult::COMPLETED);
		                          REQUIRE(calls == 1);
		                          matching_after_publication = optional_idx(budget.GetConsumedWork(SearchWork::MATCH));
	                          }));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(matching_after_publication.IsValid());
	CHECK(budget.GetConsumedWork(SearchWork::MATCH) == matching_after_publication.GetIndex());
	CHECK(calls == 1);
}

TEST_CASE("CBO pending exploration requests share only unchanged group dependencies",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_pending_group_exploration]") {
	const bool change_child = GENERATE(false, true);
	CAPTURE(change_child);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	plan->children[0] = RuleConstant(3, 7);
	plan->ResolveOperatorTypes();
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	const auto child = memo.GetChildGroups(expression)[0];

	auto child_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                        {MemoPattern::CreateGroupPattern()});
	NativeRuleDefinition observer;
	observer.name = "observe_pending_group_requests";
	observer.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	observer.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {child_pattern});
	unordered_set<idx_t> observed_children;
	observer.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		observed_children.insert(binding.children[0].expression.index);
		return false;
	};
	observer.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	NativeRuleRegistry registry;
	registry.RegisterRule(std::move(observer));

	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	const auto first = jobs.ScheduleExploration(scheduler, root);
	SearchTaskId second;
	bool interleaved = false;
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(
	                          events, SearchEventType::YIELDED, SearchTaskType::EXPLORE_GROUP, root.index, [&] {
		                          const auto properties = memo.GetLogicalPropertiesVersion(root);
		                          REQUIRE(observed_children.empty());
		                          if (change_child) {
			                          auto alternate = RuleConstant(51, 7);
			                          alternate->expressions[0] = BoundCastExpression::AddCastToType(
			                              *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(7)),
			                              LogicalType::INTEGER);
			                          alternate->ResolveOperatorTypes();
			                          const auto original = memo.GetRepresentativeExpressionId(child);
			                          memo.InsertEquivalentExpression(
			                              child, NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
			                              memo.GetChildGroups(original), {0});
		                          } else {
			                          REQUIRE(memo.InsertLogicalPlan(RuleConstant(50, 99)) != root);
		                          }
		                          REQUIRE((memo.GetLogicalPropertiesVersion(root) == properties) == !change_child);
		                          second = jobs.ScheduleExploration(scheduler, root);
		                          CHECK((second == first) == !change_child);
		                          interleaved = true;
	                          }));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(interleaved);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(jobs.GetState(child) == MemoState::EXPLORED);
	const auto members = memo.GetLogicalGroupExpressions(child);
	REQUIRE(members.size() == (change_child ? 2 : 1));
	for (auto member : members) {
		CHECK(observed_children.count(member.index) == 1);
	}
	const auto root_jobs = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == root.index;
	});
	CHECK(root_jobs == (change_child ? 2 : 1));
	REQUIRE(memo.InsertLogicalPlan(RuleConstant(60, 100)) != root);
	CHECK(jobs.ScheduleExploration(scheduler, root) != second);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
}

TEST_CASE("CBO logical cursors resume between members separated by retired implementations",
          "[cbo][cbo_logical_cursor][cbo_exploration_jobs][cbo_binding_cursor]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	auto first = memo.GetRepresentativeExpressionId(root);
	constexpr idx_t width = 65;
	auto implement = [&](GroupExpressionId source) {
		for (idx_t i = 0; i < width; i++) {
			PhysicalExpressionDescriptor descriptor;
			descriptor.origin = source;
			descriptor.implementation = PhysicalOperatorId(i);
			descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
			REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(source)));
		}
	};
	SearchBudget scan(*con.context, 1000);
	idx_t position = 0;
	auto member = memo.NextLogicalGroupExpression(root, position, scan, SearchWork::MATCH);
	REQUIRE(member);
	REQUIRE(*member == first);
	implement(first);
	const auto scan_work = scan.GetConsumedWork();
	CHECK(!memo.NextLogicalGroupExpression(root, position, scan, SearchWork::MATCH));
	CHECK(scan.GetConsumedWork() == scan_work);

	auto other = memo.InsertLogicalPlan(RuleConstant(2, 7));
	auto second = memo.GetRepresentativeExpressionId(other);
	memo.MergeGroups(root, other);
	implement(second);
	const vector<GroupExpressionId> expected {first, second};
	REQUIRE(memo.GetLogicalGroupExpressions(root) == expected);
	SearchBudget budget(*con.context, 10000);
	auto rule = RegistryConstantRule("logical_member_order");
	SECTION("group binding") {
		NativeBindingCursor cursor(memo, root, rule.pattern, budget);
		MemoBinding binding;
		REQUIRE(cursor.Next(binding) == MemoBindingResult::MATCHED);
		CHECK(binding.expression == first);
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) == 0);
		for (auto next : {MemoBindingResult::MATCHED, MemoBindingResult::EXHAUSTED}) {
			const auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
			auto result = MemoBindingResult::BUDGET_EXHAUSTED;
			for (idx_t i = 0; i < width + 10 && result == MemoBindingResult::BUDGET_EXHAUSTED; i++) {
				SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				result = cursor.Next(binding);
			}
			REQUIRE(result == next);
			CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before == width);
			if (result == MemoBindingResult::MATCHED) {
				CHECK(binding.expression == second);
			}
		}
	}
	SECTION("initial exploration") {
		vector<GroupExpressionId> seen;
		rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
			seen.push_back(binding.expression);
			return false;
		};
		NativeRuleRegistry registry;
		registry.RegisterRule(std::move(rule));
		NativeRuleSearch rules(optimizer, memo, budget, registry);
		auto &jobs = rules.GetMemoSearch();
		jobs.Prepare();
		vector<SearchEvent> events;
		SearchScheduler scheduler(budget, 10000, &events);
		jobs.ScheduleExploration(scheduler, root);
		{
			SearchBudget::WorkScope scope(budget, 8, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		}
		auto scheduled = [&](GroupExpressionId id) {
			return std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
				return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_EXPRESSION &&
				       event.key.object == id.index;
			});
		};
		CHECK(scheduled(first) == 1);
		CHECK(scheduled(second) == 0);
		auto result = SchedulerResult::BUDGET_EXHAUSTED;
		for (idx_t i = 0; i < 512 && result == SchedulerResult::BUDGET_EXHAUSTED; i++) {
			SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = scheduler.ExecuteTasks();
		}
		REQUIRE(result == SchedulerResult::COMPLETED);
		CHECK(jobs.GetState(root) == MemoState::EXPLORED);
		CHECK(scheduled(first) == 1);
		CHECK(scheduled(second) == 1);
		CHECK(seen == expected);
	}
}

TEST_CASE("CBO all-group exploration charges aliases without rescheduling their owner",
          "[cbo][cbo_logical_cursor][cbo_all_exploration_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto root = memo.InsertLogicalPlan(RuleConstant(1, 7));
	for (idx_t i = 2; i <= 65; i++) {
		memo.MergeGroups(root, memo.InsertLogicalPlan(RuleConstant(i, 7)));
	}
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("alias_frontier");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	const auto before = budget.GetConsumedWork(SearchWork::CONTEXT);
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 10000, &events);
	search.GetMemoSearch().ScheduleAllExploration(scheduler);
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < memo.GetGroupCount() + 4 && result == SchedulerResult::BUDGET_EXHAUSTED; i++) {
		SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		result = scheduler.ExecuteTasks();
	}
	REQUIRE(result == SchedulerResult::COMPLETED);
	CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - before == memo.GetGroupCount());
	for (auto &event : events) {
		CHECK(event.key.type != SearchTaskType::EXPLORE_GROUP);
	}
}

TEST_CASE("CBO all-group exploration resumes a partially dispatched frontier",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_all_exploration_resume]") {
	const auto allowance = GENERATE(idx_t(2), idx_t(3));
	CAPTURE(allowance);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto first = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto second = memo.InsertLogicalPlan(RuleConstant(2, 99));
	const auto revision = memo.GetRevision();
	vector<GroupId> seen;
	auto observer = RegistryConstantRule("observe_all_exploration_resume");
	observer.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		seen.push_back(binding.group);
		return false;
	};
	NativeRuleRegistry registry;
	registry.RegisterRule(std::move(observer));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleAllExploration(scheduler);
	{
		SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		REQUIRE(scope.IsSearchStopped());
	}
	auto group_created = [](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP;
	};
	REQUIRE(std::count_if(events.begin(), events.end(), group_created) == 1);
	REQUIRE(seen.empty());
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(memo.GetRevision() == revision);
	CHECK(jobs.GetState(first) == MemoState::EXPLORED);
	CHECK(jobs.GetState(second) == MemoState::EXPLORED);
	CHECK(std::count(seen.begin(), seen.end(), first) == 1);
	CHECK(std::count(seen.begin(), seen.end(), second) == 1);
	CHECK(std::count_if(events.begin(), events.end(), group_created) == memo.GetGroupCount());
}

TEST_CASE("CBO all-group exploration revisits stale groups after a late insertion",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_all_exploration_resume]") {
	const bool global = GENERATE(false, true);
	CAPTURE(global);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto first = memo.InsertLogicalPlan(RuleConstant(1, 42));
	auto second = memo.InsertLogicalPlan(RuleConstant(2, 99));
	const auto revision = memo.GetRevision();
	vector<GroupId> seen;
	auto observer = RegistryConstantRule("observe_all_exploration_late_group");
	observer.dependency = global ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_LAYOUTS;
	observer.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		seen.push_back(binding.group);
		return false;
	};
	NativeRuleRegistry registry;
	registry.RegisterRule(std::move(observer));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleAllExploration(scheduler);
	optional<GroupId> late;
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(
	                          events, SearchEventType::COMPLETED, SearchTaskType::EXPLORE_GROUP, second.index, [&] {
		                          REQUIRE(jobs.GetState(first) == MemoState::EXPLORED);
		                          REQUIRE(jobs.GetState(second) == MemoState::EXPLORED);
		                          late = memo.InsertLogicalPlan(RuleConstant(3, 7));
		                          REQUIRE(memo.GetRevision() != revision);
		                          REQUIRE((jobs.GetState(first) < MemoState::EXPLORED) == global);
	                          }));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(late);
	auto count_jobs = [&](GroupId group) {
		return std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
			return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
			       event.key.object == group.index;
		});
	};
	for (auto group : {first, second, *late}) {
		CHECK(jobs.GetState(group) == MemoState::EXPLORED);
		const auto expected = global && group != *late ? 2 : 1;
		CHECK(count_jobs(group) == expected);
		CHECK(std::count(seen.begin(), seen.end(), group) == expected);
	}
}

TEST_CASE("CBO parent exploration reuses completed child groups before scheduling",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_child_continuation]") {
	const auto mode = GENERATE(0, 1, 2);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(RuleConstant(1, 42));
	filter->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(filter));
	auto head = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(head)[0];
	NativeRuleDefinition rule;
	rule.name = "observe_exploration_child_reuse";
	rule.dependency = mode == 1 ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	NativeRuleRegistry registry;
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(child) == SchedulerResult::COMPLETED);
	REQUIRE(calls == 1);
	memo.InsertLogicalPlan(RuleConstant(91, 117));
	auto &jobs = search.GetMemoSearch();
	REQUIRE((jobs.GetState(child) == MemoState::EXPLORED) == (mode != 1));
	SearchBudget::WorkScope local(budget, mode == 2 ? optional<idx_t>(50000) : nullopt);
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	const auto child_jobs = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == child.index;
	});
	CHECK(child_jobs == (mode == 0 ? 0 : 1));
	CHECK(calls == (mode == 1 ? 2 : 1));
}

TEST_CASE("CBO expression exploration retains current children before queuing transforms",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_child_continuation]") {
	const auto scenario = GENERATE(0, 1, 2, 3, 4);
	const bool global = scenario == 1 || scenario == 3;
	const bool changed_child = scenario == 2;
	const bool global_child = scenario == 3;
	const bool local_limit = scenario == 4;
	const bool reuse_child = !changed_child && !global_child;
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	if (changed_child || global_child) {
		plan->children[0] = RuleConstant(3, 7);
		plan->ResolveOperatorTypes();
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto properties = memo.GetLogicalPropertiesVersion(root);
	NativeRuleRegistry registry;
	idx_t parent_calls = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_child_continuation";
	rule.dependency = global ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		parent_calls += binding.expression == expression;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	SearchBudget::WorkScope stage_scope(budget, local_limit ? optional<idx_t>(50000) : nullopt,
	                                    SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	auto parent_transform = [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::TRANSFORM &&
		       event.key.object == expression.index;
	};
	bool inserted = false;
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(
	                          events, SearchEventType::COMPLETED, SearchTaskType::EXPLORE_GROUP, child.index, [&] {
		                          REQUIRE(jobs.GetState(child) == MemoState::EXPLORED);
		                          REQUIRE(std::none_of(events.begin(), events.end(), parent_transform));
		                          auto revision = memo.GetRevision();
		                          if (changed_child) {
			                          auto alternate = RuleConstant(51, 7);
			                          alternate->expressions[0] = BoundCastExpression::AddCastToType(
			                              *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(7)),
			                              LogicalType::INTEGER);
			                          alternate->ResolveOperatorTypes();
			                          auto member = memo.GetRepresentativeExpressionId(child);
			                          memo.InsertEquivalentExpression(
			                              child, NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
			                              memo.GetChildGroups(member), {0});
		                          } else {
			                          REQUIRE(memo.InsertLogicalPlan(RuleConstant(50, 99)) != root);
		                          }
		                          REQUIRE(memo.GetRevision() != revision);
		                          REQUIRE((memo.GetLogicalPropertiesVersion(root) == properties) == !changed_child);
		                          REQUIRE((jobs.GetState(child) == MemoState::EXPLORED) == reuse_child);
		                          inserted = true;
	                          }));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(inserted);
	CHECK(parent_calls == 1);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(std::count_if(events.begin(), events.end(), parent_transform) == 1);
	const auto child_jobs = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == child.index;
	});
	CHECK(child_jobs == (reuse_child ? 1 : 2));
}

TEST_CASE("CBO queued local transforms survive an unrelated Memo insertion",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_transform_dependencies]") {
	const auto scenario = GENERATE(0, 1, 2, 3, 4);
	const bool global = scenario == 1;
	const bool changed_child = scenario == 2;
	const bool statistics = scenario == 3;
	const bool capped = scenario == 4;
	CAPTURE(global, changed_child, statistics, capped);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	if (changed_child) {
		plan->children[0] = RuleConstant(3, 7);
		plan->ResolveOperatorTypes();
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto properties = memo.GetLogicalPropertiesVersion(root);
	NativeRuleRegistry registry;
	idx_t calls = 0;
	NativeRuleDefinition rule;
	rule.name = "observe_transform_dependency";
	rule.dependency = statistics ? NativeRuleDependency::BINDING_STATISTICS
	                  : global   ? NativeRuleDependency::MEMO_VERSION
	                             : NativeRuleDependency::BINDING_LAYOUTS;
	if (capped) {
		rule.work_limit = 1000;
	}
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                  {MemoPattern::CreateGroupPattern()});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		calls += binding.expression == expression;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 10000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	bool inserted = false;
	auto interleave = [&] {
		REQUIRE(calls == 0);
		auto revision = memo.GetRevision();
		if (changed_child) {
			auto child = memo.GetChildGroups(expression)[0];
			auto alternate = RuleConstant(51, 7);
			alternate->expressions[0] = BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(7)), LogicalType::INTEGER);
			alternate->ResolveOperatorTypes();
			auto member = memo.GetRepresentativeExpressionId(child);
			memo.InsertEquivalentExpression(child,
			                                NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
			                                memo.GetChildGroups(member), {0});
		} else {
			REQUIRE(memo.InsertLogicalPlan(RuleConstant(50, 99)) != root);
		}
		REQUIRE(memo.GetRevision() != revision);
		REQUIRE((memo.GetLogicalPropertiesVersion(root) == properties) == !changed_child);
		REQUIRE((jobs.GetState(memo.GetChildGroups(expression)[0]) == MemoState::EXPLORED) == !changed_child);
		inserted = true;
	};
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(events, SearchEventType::CREATED, SearchTaskType::TRANSFORM,
	                                                      expression.index, interleave));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(inserted);
	CHECK(calls == 1);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	idx_t transformed = 0;
	for (auto &event : events) {
		transformed += event.type == SearchEventType::STATE && event.key.type == SearchTaskType::TRANSFORM &&
		               event.key.object == expression.index;
	}
	CHECK(transformed == idx_t(scenario == 0));
	const auto child = memo.ResolveGroup(memo.GetChildGroups(expression)[0]);
	const auto child_jobs = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == child.index;
	});
	CHECK(child_jobs == (changed_child ? 2 : 1));
	con.Rollback();
}

TEST_CASE("CBO wide queued transforms resume input validation across short stages",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_wide_job_resume]") {
	const auto scenario = GENERATE(0, 1, 2, 3, 4, 5);
	const bool sliced = scenario != 0;
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	const idx_t width = 64;
	vector<unique_ptr<LogicalOperator>> inputs;
	vector<MemoPattern> patterns;
	for (idx_t i = 0; i < width; i++) {
		inputs.push_back(RuleConstant(i + 1, int32_t(i)));
		patterns.push_back(MemoPattern::CreateGroupPattern());
	}
	auto plan =
	    make_uniq<LogicalSetOperation>(TableIndex(100), 1, std::move(inputs), LogicalOperatorType::LOGICAL_UNION, true);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	NativeRuleDefinition rule;
	rule.name = "wide_transform";
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_UNION, std::move(patterns));
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		REQUIRE(binding.children.size() == width);
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	bool inserted = false;
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(
	                          events, SearchEventType::CREATED, SearchTaskType::TRANSFORM, expression.index, [&] {
		                          REQUIRE(calls == 0);
		                          auto properties = memo.GetLogicalPropertiesVersion(root);
		                          REQUIRE(memo.InsertLogicalPlan(RuleConstant(101, 101)) != root);
		                          REQUIRE(memo.GetLogicalPropertiesVersion(root) == properties);
		                          inserted = true;
		                          while (budget.GetRemainingWork()) {
			                          REQUIRE(budget.TryConsumeWork(SearchWork::CONTEXT));
		                          }
	                          }));
	{
		SearchBudget::WorkScope stage(budget, 10000, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::BUDGET_EXHAUSTED);
		REQUIRE(inserted);
	}
	const bool tiny = scenario >= 4;
	auto validation_start = budget.GetConsumedWork(SearchWork::CONTEXT);
	bool validated = false;
	idx_t stops = 0;
	bool changed_input = false;
	bool late_insert = false;
	optional_idx restart_work;
	for (;;) {
		const idx_t limit = tiny && !validated ? 2 : (sliced ? 32 : 10000);
		SearchBudget::WorkScope stage(budget, limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		auto before = budget.GetConsumedWork();
		auto matches = budget.GetConsumedWork(SearchWork::MATCH);
		auto result = scheduler.ExecuteTasks();
		CHECK(budget.GetConsumedWork() - before <= limit);
		if (result == SchedulerResult::COMPLETED) {
			break;
		}
		REQUIRE(stage.IsSearchStopped());
		if (scenario == 2 && calls == 1 && !changed_input) {
			// Invalidate the completed match before interrupting the late binding pass.
			auto child = memo.GetChildGroups(expression).front();
			auto source = memo.GetRepresentativeExpressionId(child);
			auto properties = memo.GetLogicalPropertiesVersion(root);
			auto alternate = RuleConstant(104, 0);
			alternate->expressions[0] = BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(0)), LogicalType::INTEGER);
			alternate->ResolveOperatorTypes();
			memo.InsertEquivalentExpression(child,
			                                NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
			                                memo.GetChildGroups(source), {0});
			REQUIRE_FALSE(memo.GetLogicalPropertiesVersion(root) == properties);
			changed_input = true;
		} else if (scenario == 2 && !late_insert && calls == 1 &&
		           events.back().key.type == SearchTaskType::EXPLORE_GROUP &&
		           budget.GetConsumedWork(SearchWork::MATCH) > matches) {
			REQUIRE(memo.InsertLogicalPlan(RuleConstant(102, 102)) != root);
			late_insert = true;
		}
		if (tiny && !validated && budget.GetConsumedWork(SearchWork::MATCH) > matches) {
			REQUIRE(budget.GetConsumedWork(SearchWork::CONTEXT) - validation_start == width + 1);
			validated = true;
		}
		if ((scenario == 3 && !stops) || (scenario == 5 && stops == 31)) {
			REQUIRE(calls == 0);
			REQUIRE(budget.GetConsumedWork(SearchWork::MATCH) == matches);
			REQUIRE(memo.InsertLogicalPlan(RuleConstant(103, 103)) != root);
			restart_work = budget.GetConsumedWork(SearchWork::CONTEXT);
			validation_start = restart_work.GetIndex();
		}
		if (restart_work.IsValid() && budget.GetConsumedWork(SearchWork::MATCH) > matches) {
			CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - restart_work.GetIndex() >= width);
			restart_work = optional_idx();
		}
		INFO(late_insert);
		INFO(calls);
		REQUIRE(++stops < 128);
	}
	CHECK_FALSE(restart_work.IsValid());
	CHECK(validated == tiny);
	CHECK(changed_input == (scenario == 2));
	CHECK(late_insert == (scenario == 2));
	CHECK((stops > 0) == sliced);
	CHECK(calls == 1);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
}

TEST_CASE("CBO group close retains completed initial members after unrelated insertion",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_group_continuation]") {
	const auto scenario = GENERATE(0, 1, 2);
	const bool global = scenario == 1;
	const bool changed_child = scenario == 2;
	CAPTURE(global, changed_child);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	if (changed_child) {
		plan->children[0] = RuleConstant(3, 7);
		plan->ResolveOperatorTypes();
	}
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	auto child = memo.GetChildGroups(expression)[0];
	auto properties = memo.GetLogicalPropertiesVersion(root);
	NativeRuleRegistry registry;
	NativeRuleDefinition rule;
	rule.name = "observe_group_continuation";
	rule.dependency = global ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_LAYOUTS;
	auto child_pattern = MemoPattern::CreateGroupPattern();
	if (changed_child) {
		child_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
		                                                   {MemoPattern::CreateGroupPattern()});
	}
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {child_pattern});
	idx_t calls = 0;
	rule.legal = [&](const MemoBinding &, NativeRuleContext &) {
		calls++;
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	bool inserted = false;
	scheduler.ScheduleJob(
	    {SearchTaskType::MAIN, 0, 0, 0},
	    make_uniq<InterleaveSearchTask>(
	        events, SearchEventType::COMPLETED, SearchTaskType::EXPLORE_EXPRESSION, expression.index, [&] {
		        REQUIRE(jobs.GetState(root) == MemoState::EXPLORING);
		        REQUIRE(calls == 1);
		        if (changed_child) {
			        auto alternate = RuleConstant(51, 7);
			        alternate->expressions[0] = BoundCastExpression::AddCastToType(
			            *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(7)), LogicalType::INTEGER);
			        alternate->ResolveOperatorTypes();
			        auto member = memo.GetRepresentativeExpressionId(child);
			        memo.InsertEquivalentExpression(
			            child, NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
			            memo.GetChildGroups(member), {0});
		        } else {
			        REQUIRE(memo.InsertLogicalPlan(RuleConstant(50, 99)) != root);
		        }
		        REQUIRE((memo.GetLogicalPropertiesVersion(root) == properties) == !changed_child);
		        REQUIRE((jobs.GetState(child) == MemoState::EXPLORED) == !changed_child);
		        inserted = true;
	        }));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(inserted);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	idx_t child_jobs = 0;
	idx_t root_starts = 0;
	for (auto &event : events) {
		root_starts += event.type == SearchEventType::STARTED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		               event.key.object == root.index;
		child_jobs += event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		              event.key.object == child.index;
	}
	if (!global && !changed_child) {
		CHECK(root_starts == 2);
	} else {
		CHECK(root_starts > 2);
	}
	CHECK(child_jobs == (changed_child ? 2 : 1));
	CHECK(calls == ((global || changed_child) ? 2 : 1));
}

TEST_CASE("CBO late binding work resumes across unrelated insertions around its child barrier",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_exploration_closure][cbo_late_binding_resume]") {
	const auto scenario = GENERATE(0, 1, 2, 3, 4);
	const bool stage_limited = GENERATE(false, true);
	const bool changed_child = scenario == 1;
	const bool global_child = scenario == 2;
	const bool aliased_root = scenario == 3;
	const bool before_child_barrier = scenario == 4;
	const bool stop_after_insertion = stage_limited && scenario == 0;
	CAPTURE(changed_child, global_child, aliased_root, before_child_barrier, stage_limited, stop_after_insertion);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	plan->children[0] = RuleConstant(3, 7);
	plan->ResolveOperatorTypes();
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto expression = memo.GetRepresentativeExpressionId(root);
	const auto child = memo.GetChildGroups(expression)[0];
	if (aliased_root) {
		auto alternate = RuleConstant(53, 42);
		alternate->children[0] = memo.CopyRepresentativePlan(child);
		alternate->expressions[0] = BoundCastExpression::AddCastToType(
		    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(42)), LogicalType::INTEGER);
		alternate->ResolveOperatorTypes();
		auto inserted = memo.InsertEquivalentExpression(
		    root, NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
		    memo.GetChildGroups(expression), {0});
		const auto owner = memo.GetExpressionGroup(inserted.expression);
		REQUIRE(owner != root);
		REQUIRE(memo.ResolveGroup(owner) == root);
	}
	const auto members = memo.GetLogicalGroupExpressions(root).size();
	REQUIRE(members == (aliased_root ? 2 : 1));

	NativeRuleRegistry registry;
	NativeRuleDefinition parent;
	parent.name = "observe_late_binding_resume";
	parent.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	auto child_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                        {MemoPattern::CreateGroupPattern()});
	parent.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {child_pattern});
	idx_t bindings = 0;
	parent.legal = [&](const MemoBinding &, NativeRuleContext &) {
		bindings++;
		return false;
	};
	parent.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(parent));
	idx_t global_calls = 0;
	idx_t global_calls_at_insertion = 0;
	if (global_child) {
		auto rule = RegistryConstantRule("global_child_observer");
		rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
			global_calls += memo.ResolveGroup(memo.GetExpressionGroup(binding.expression)) == memo.ResolveGroup(child);
			return false;
		};
		registry.RegisterRule(std::move(rule));
	}

	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(bindings == members);
	auto add_child_member = [&](idx_t table, const Value &value) {
		auto alternate = RuleConstant(table, 7);
		alternate->expressions[0] = BoundCastExpression::AddCastToType(
		    *con.context, make_uniq<BoundConstantExpression>(value), LogicalType::INTEGER);
		alternate->ResolveOperatorTypes();
		auto member = memo.GetRepresentativeExpressionId(child);
		memo.InsertEquivalentExpression(child, NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
		                                memo.GetChildGroups(member), {0});
	};
	add_child_member(51, Value::BIGINT(7));
	REQUIRE(memo.GetLogicalGroupExpressions(child).size() == 2);

	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	bool inserted = false;
	const auto event = before_child_barrier ? SearchEventType::YIELDED : SearchEventType::COMPLETED;
	const auto observed_group = before_child_barrier ? root : child;
	const optional<idx_t> stage_limit = stage_limited ? optional<idx_t>(10000) : nullopt;
	scheduler.ScheduleJob(
	    {SearchTaskType::MAIN, 0, 0, 0},
	    make_uniq<InterleaveSearchTask>(events, event, SearchTaskType::EXPLORE_GROUP, observed_group.index, [&] {
		    REQUIRE(bindings == members);
		    REQUIRE((jobs.GetState(child) == MemoState::EXPLORED) == !before_child_barrier);
		    global_calls_at_insertion = global_calls;
		    const auto properties = memo.GetLogicalPropertiesVersion(root);
		    if (changed_child) {
			    add_child_member(52, Value::SMALLINT(7));
			    REQUIRE(memo.GetLogicalGroupExpressions(child).size() == 3);
		    } else {
			    REQUIRE(memo.InsertLogicalPlan(RuleConstant(50, 99)) != root);
		    }
		    REQUIRE((memo.GetLogicalPropertiesVersion(root) == properties) == !changed_child);
		    REQUIRE((jobs.GetState(child) == MemoState::EXPLORED) ==
		            (!before_child_barrier && !changed_child && !global_child));
		    inserted = true;
		    if (stop_after_insertion) {
			    while (budget.GetRemainingWork()) {
				    REQUIRE(budget.TryConsumeWork(SearchWork::CONTEXT));
			    }
		    }
	    }));
	{
		SearchBudget::WorkScope stage(budget, stage_limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork();
		const auto result = scheduler.ExecuteTasks();
		if (stop_after_insertion) {
			REQUIRE(result == SchedulerResult::BUDGET_EXHAUSTED);
			REQUIRE(stage.IsSearchStopped());
			CHECK(budget.GetConsumedWork() - before == *stage_limit);
			CHECK(bindings == members);
		} else {
			REQUIRE(result == SchedulerResult::COMPLETED);
			CHECK_FALSE(stage.IsSearchStopped());
		}
	}
	if (stop_after_insertion) {
		SearchBudget::WorkScope stage(budget, stage_limit, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
		CHECK_FALSE(stage.IsSearchStopped());
	}
	REQUIRE(inserted);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(bindings == members * (changed_child ? 3 : 2));
	const auto root_starts = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::STARTED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == root.index;
	});
	const auto child_jobs = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == child.index;
	});
	if (!changed_child && !global_child) {
		CHECK(root_starts == 3);
		CHECK(child_jobs == 1);
	} else {
		CHECK(root_starts > 3);
		CHECK(child_jobs == 2);
	}
	if (global_child) {
		CAPTURE(global_calls_at_insertion);
		CHECK(global_calls == global_calls_at_insertion + 2);
	}
}

TEST_CASE("CBO late binding rechecks wide groups across successive revisions",
          "[cbo][cbo_exploration_jobs][cbo_exploration_closure][cbo_wide_late]") {
	const bool change_parent = GENERATE(false, true);
	const bool change_child = GENERATE(false, true);
	const bool public_entry = GENERATE(false, true);
	const idx_t slice = GENERATE(1, 16, 24, 32, 48);
	CAPTURE(change_parent, change_child, public_entry, slice);
	DuckDB db(nullptr);
	Connection con(db);
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = RuleConstant(1, 42);
	plan->children[0] = RuleConstant(2, 7);
	plan->ResolveOperatorTypes();
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto child = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	auto add_member = [&](GroupId group, idx_t table, idx_t zeros, const string &value) {
		auto member = RuleConstant(table, 0);
		if (group == root) {
			member->children[0] = memo.CopyRepresentativePlan(child);
		}
		member->expressions[0] = BoundCastExpression::AddCastToType(
		    *con.context, make_uniq<BoundConstantExpression>(Value(string(zeros, '0') + value)), LogicalType::INTEGER);
		member->ResolveOperatorTypes();
		const auto source = memo.GetRepresentativeExpressionId(group);
		memo.InsertEquivalentExpression(group, NativeOperatorSnapshot::CaptureOperator(std::move(member)).snapshot,
		                                memo.GetChildGroups(source), {0});
	};
	const idx_t width = 65;
	for (idx_t i = 1; i < width; i++) {
		add_member(root, 10 + i, i, "42");
	}
	REQUIRE(memo.GetLogicalGroupExpressions(root).size() == width);
	set<pair<idx_t, idx_t>> seen;
	NativeRuleRegistry registry;
	auto rule = RegistryConstantRule("observe_wide_late_binding");
	rule.dependency = NativeRuleDependency::BINDING_LAYOUTS;
	auto projection = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                     {MemoPattern::CreateGroupPattern()});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION, {projection});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		REQUIRE(seen.emplace(binding.expression.index, binding.children[0].expression.index).second);
		return false;
	};
	registry.RegisterRule(std::move(rule));
	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	REQUIRE(search.Explore(root) == SchedulerResult::COMPLETED);
	REQUIRE(seen.size() == width);
	add_member(child, 100, 1, "7");
	auto &jobs = search.GetMemoSearch();
	SearchScheduler scheduler(budget);
	if (!public_entry) {
		jobs.Prepare();
		jobs.ScheduleExploration(scheduler, root);
	}
	idx_t revisions = 0;
	auto result = SchedulerResult::BUDGET_EXHAUSTED;
	for (idx_t i = 0; i < (8192 + slice - 1) / slice && result != SchedulerResult::COMPLETED; i++) {
		const auto before = budget.GetConsumedWork();
		{
			SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			result = public_entry ? search.Explore(root) : scheduler.ExecuteTasks();
			REQUIRE(budget.GetConsumedWork() - before <= slice);
			REQUIRE(scope.IsSearchStopped() == (result == SchedulerResult::BUDGET_EXHAUSTED));
		}
		if (seen.size() > width && revisions < 2) {
			REQUIRE(seen.size() < width * 2);
			const auto revision = memo.GetRevision();
			const auto properties = memo.GetLogicalPropertiesVersion(root);
			const bool owner_added = revisions == 0 && change_parent;
			if (owner_added) {
				add_member(root, 102, width, "42");
			} else if (revisions == 1 && change_child) {
				add_member(child, 101, 2, "7");
			} else {
				REQUIRE(memo.InsertLogicalPlan(RuleConstant(200 + revisions, NumericCast<int32_t>(99 + revisions))) !=
				        root);
			}
			REQUIRE(memo.GetRevision() != revision);
			REQUIRE((memo.GetLogicalPropertiesVersion(root) == properties) ==
			        !(owner_added || (revisions == 1 && change_child)));
			revisions++;
		}
	}
	CAPTURE(revisions, seen.size());
	REQUIRE(revisions == 2);
	REQUIRE(result == SchedulerResult::COMPLETED);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	const auto parents = memo.GetLogicalGroupExpressions(root);
	REQUIRE(parents.size() == width + (change_parent ? 1 : 0));
	const auto children = memo.GetLogicalGroupExpressions(child);
	REQUIRE(children.size() == (change_child ? 3 : 2));
	REQUIRE(seen.size() == parents.size() * children.size());
	for (auto parent : parents) {
		for (auto input : children) {
			CHECK(seen.count({parent.index, input.index}) == 1);
		}
	}
}

TEST_CASE("CBO expression dispatch reuses explored children across owner membership changes",
          "[cbo][cbo_rules][cbo_exploration_jobs][cbo_expression_child_barrier]") {
	const bool changed_child = GENERATE(false, true);
	const bool global_rule = GENERATE(false, true);
	CAPTURE(changed_child, global_rule);

	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto binder = Binder::CreateBinder(*con.context);
	Optimizer optimizer(*binder, *con.context);
	Memo memo;
	auto plan = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	plan->children.push_back(RuleConstant(3, 7));
	plan->ResolveOperatorTypes();
	const auto root = memo.InsertLogicalPlan(std::move(plan));
	const auto expression = memo.GetRepresentativeExpressionId(root);
	const auto child = memo.GetChildGroups(expression)[0];

	bool inserted = false;
	idx_t original_bindings = 0;
	idx_t alternate_bindings = 0;
	NativeRuleRegistry registry;
	NativeRuleDefinition rule;
	rule.name = "observe_expression_child_barrier";
	rule.dependency = global_rule ? NativeRuleDependency::MEMO_VERSION : NativeRuleDependency::BINDING_LAYOUTS;
	const auto child_pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_PROJECTION,
	                                                              {MemoPattern::CreateGroupPattern()});
	rule.pattern = MemoPattern::CreateOperatorPattern(LogicalOperatorType::LOGICAL_FILTER, {child_pattern});
	rule.legal = [&](const MemoBinding &binding, NativeRuleContext &) {
		REQUIRE(inserted);
		if (binding.expression == expression) {
			original_bindings++;
		} else {
			alternate_bindings++;
		}
		return false;
	};
	rule.generate = [](const MemoBinding &, NativeRuleContext &, NativeCandidateEmitter &) {
	};
	registry.RegisterRule(std::move(rule));

	SearchBudget budget(*con.context, 100000);
	NativeRuleSearch search(optimizer, memo, budget, registry);
	auto &jobs = search.GetMemoSearch();
	jobs.Prepare();
	vector<SearchEvent> events;
	SearchScheduler scheduler(budget, 100000, &events);
	jobs.ScheduleExploration(scheduler, root);
	auto interleave = [&] {
		REQUIRE(jobs.GetState(child) == MemoState::EXPLORED);
		const auto source = changed_child ? child : root;
		const auto source_expression = memo.GetRepresentativeExpressionId(source);
		const auto owner_before = memo.GetLogicalPropertiesVersion(root);
		unique_ptr<LogicalOperator> alternate;
		if (changed_child) {
			alternate = RuleConstant(50, 7);
			alternate->children.clear();
			alternate->expressions[0] = BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value::BIGINT(7)), LogicalType::INTEGER);
		} else {
			alternate = make_uniq<LogicalFilter>(BoundCastExpression::AddCastToType(
			    *con.context, make_uniq<BoundConstantExpression>(Value::INTEGER(1)), LogicalType::BOOLEAN));
		}
		alternate->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(source_expression)[0]));
		alternate->ResolveOperatorTypes();
		memo.InsertEquivalentExpression(source, NativeOperatorSnapshot::CaptureOperator(std::move(alternate)).snapshot,
		                                memo.GetChildGroups(source_expression), {0});
		REQUIRE(memo.GetLogicalGroupExpressions(source).size() == 2);
		REQUIRE_FALSE(memo.GetLogicalPropertiesVersion(root) == owner_before);
		REQUIRE((jobs.GetState(child) == MemoState::EXPLORED) == !changed_child);
		inserted = true;
	};
	scheduler.ScheduleJob({SearchTaskType::MAIN, 0, 0, 0},
	                      make_uniq<InterleaveSearchTask>(events, SearchEventType::COMPLETED,
	                                                      SearchTaskType::EXPLORE_GROUP, child.index, interleave));
	REQUIRE(scheduler.ExecuteTasks() == SchedulerResult::COMPLETED);
	REQUIRE(inserted);
	CHECK(jobs.GetState(root) == MemoState::EXPLORED);
	CHECK(original_bindings == (changed_child ? 2 : 1));
	CHECK(alternate_bindings == (changed_child ? 0 : 1));
	const auto expression_starts = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::STARTED && event.key.type == SearchTaskType::EXPLORE_EXPRESSION &&
		       event.key.object == expression.index;
	});
	const auto child_jobs = std::count_if(events.begin(), events.end(), [&](const SearchEvent &event) {
		return event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::EXPLORE_GROUP &&
		       event.key.object == child.index;
	});
	CHECK(expression_starts == (changed_child ? 4 : 3));
	CHECK(child_jobs == (changed_child ? 2 : 1));
}
