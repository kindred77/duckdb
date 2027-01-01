#include "cbo_request_fixture.hpp"
#include "duckdb/optimizer/cbo/cost/cost_preparation.hpp"
#include "duckdb/optimizer/cbo/operators/physical_join.hpp"
#include "cbo_test_operator.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/optimizer/cbo/operators/physical_scope.hpp"
#include "duckdb/optimizer/cbo/operators/physical_pipeline.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/optimizer/cbo/operators/physical_expression.hpp"
#include "duckdb/optimizer/cbo/operators/native_relational.hpp"
#include "duckdb/function/table_scan_work.hpp"
#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/transaction/local_storage.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/execution/projection_plan.hpp"
#include "duckdb/planner/operator/logical_limit.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "cbo_table_in_out_helpers.hpp"
#include "cbo_cost_graph.hpp"
#include "cbo_test_helpers.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/storage/statistics/node_statistics.hpp"
#include "duckdb/storage/statistics/string_stats.hpp"
#include "duckdb/function/scalar/string_functions.hpp"
#include "duckdb/parser/parsed_data/create_scalar_function_info.hpp"
#include "duckdb/storage/statistics/list_stats.hpp"
#include "duckdb/execution/execution_context.hpp"
#include "duckdb/execution/executor.hpp"
#include "duckdb/execution/progress_data.hpp"
#include "duckdb/execution/operator/helper/physical_streaming_limit.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/execution/radix_ht_memory.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/storage/table/scan_state.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/optimizer/sampling_pushdown.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/optimizer/cbo/xforms/native_candidate_plan.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/common/random_engine.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/function/function_binder.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/execution/set_operation_plan.hpp"
#include "duckdb/execution/sample_plan.hpp"
#include "duckdb/execution/radix_partitioned_hashtable.hpp"
#include "duckdb/execution/aggregate_state_spilling.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/join_filter_pushdown_optimizer.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_window_expression.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/planner/logical_plan_verifier.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/partition_info.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/function/partition_stats.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_operator_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/optimizer/relation_properties.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_cross_product.hpp"
#include "duckdb/planner/operator/logical_set_operation.hpp"
#include "duckdb/planner/operator/logical_window.hpp"
#include "catch.hpp"
#include <cmath>
#include <chrono>
#include <condition_variable>
#include <map>
#include <mutex>
#include <thread>
#include "test_helpers.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_top_n.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/common/sorting/hashed_sort.hpp"
#include "duckdb/common/types/row/tuple_data_layout.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics_helper.hpp"

using namespace duckdb;

namespace {
class NativeInputAlternatives : public PhysicalSearchSession {
public:
	NativeInputAlternatives(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics)
	    : PhysicalSearchSession(context, memo, statistics) {
	}

	static void UseWideSourceStatistics(LogicalOperator &plan) {
		vector<reference<LogicalOperator>> nodes {plan};
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				get.function.statistics_extended = nullptr;
				get.function.statistics = [](ClientContext &, const FunctionData *, column_t) {
					auto column = make_uniq<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
					column->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
					column->SetDistinctCount(10000);
					NumericStats::SetMin(*column, Value::INTEGER(0));
					NumericStats::SetMax(*column, Value::INTEGER(1000000));
					return column;
				};
				get.function.cardinality = [](ClientContext &, const FunctionData *) {
					return make_uniq<NodeStatistics>(10000);
				};
			}
			for (auto &child : node.children) {
				nodes.push_back(*child);
			}
		}
	}

	static void UseUnknownSourceStatistics(LogicalOperator &plan) {
		vector<reference<LogicalOperator>> nodes {plan};
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				get.function.statistics = nullptr;
				get.function.statistics_extended = nullptr;
				get.function.cardinality = [](ClientContext &, const FunctionData *) {
					return make_uniq<NodeStatistics>();
				};
			}
			for (auto &child : node.children) {
				nodes.push_back(*child);
			}
		}
	}

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		return Expand(PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous));
	}

	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		auto batch = PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
		batch.candidates = Expand(std::move(batch.candidates));
		return batch;
	}

private:
	vector<SearchCandidate> Expand(vector<SearchCandidate> candidates) {
		vector<SearchCandidate> result;
		for (auto &candidate : candidates) {
			if (GetParameters(candidate).implementation != NativePhysicalImplementation::TABLE_SCAN) {
				result.push_back(std::move(candidate));
				continue;
			}
			struct Profile {
				idx_t rows;
				int32_t maximum;
				idx_t distinct;
			};
			const vector<Profile> profiles {{128, 1000000, 128}, {8, 3, 4}, {64, 3, 4}};
			for (idx_t i = 0; i < profiles.size(); i++) {
				auto alternative = candidate;
				alternative.optimization_request = i;
				auto finalize = alternative.pricing;
				auto profile = profiles[i];
				alternative.pricing = cbo::MakeFixturePrice([finalize, profile](const CostContext &owner,
				                                                                SearchBudget &budget, bool initial) {
					auto view = owner.statistics->CopyStatistics(budget);
					REQUIRE(view.columns.size() == 1);
					// All ranges contain the actual keys; cardinalities are estimates, not hard bounds.
					view.relation.max_cardinality = optional_idx();
					RelationStatisticsHelper::ApplyCardinality(view.relation, profile.rows);
					view.rows = view.GetEstimatedRows();
					auto column = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
					column->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
					column->SetDistinctCount(profile.distinct);
					NumericStats::SetMin(*column, Value::INTEGER(0));
					NumericStats::SetMax(*column, Value::INTEGER(profile.maximum));
					view.columns[0].statistics = column;
					view.columns[0].distinct_count = profile.distinct;
					view.relation.columns[0].base_stats = column;
					view.relation.columns[0].value_bounds = column;
					view.relation.columns[0].total_domain =
					    DistinctCount(profile.distinct, DistinctCountSource::CARDINALITY);
					view.relation.columns[0].current_domain = view.relation.columns[0].total_domain;
					auto current = make_shared_ptr<const NativeStatisticsSnapshot>(
					    owner.key->statistics, owner.key->group, view, budget, owner.statistics->group_version,
					    owner.statistics->dependencies);
					PlanStatistics pair {current, owner.baseline_statistics};
					auto refined = owner;
					refined.RefineStatistics(pair, budget);
					auto result = finalize.Evaluate(refined, budget, initial);
					if (result) {
						result->statistics = pair;
					}
					return result;
				});
				result.push_back(std::move(alternative));
			}
		}
		return result;
	}
};

struct NativeWindowMetadataRows : ClientContextState {
	vector<idx_t> rows;

	static unique_ptr<BaseStatistics> Statistics(ClientContext &context, BoundAggregateExpression &,
	                                             AggregateStatisticsInput &input) {
		auto state = context.GetContext().GetRegisteredState().Get<NativeWindowMetadataRows>("cbo-window-rows");
		REQUIRE(state);
		REQUIRE(input.node_stats);
		REQUIRE(input.node_stats->has_estimated_cardinality);
		state->rows.push_back(input.node_stats->estimated_cardinality);
		return nullptr;
	}
};

struct NativeAggregateMetadataFailure : ClientContextState {
	bool interrupt = false;
	idx_t selected_callbacks = 0;

	static unique_ptr<BaseStatistics> Statistics(ClientContext &context, BoundAggregateExpression &,
	                                             AggregateStatisticsInput &input) {
		if (input.child_stats.size() != 1 || !NumericStats::HasMinMax(input.child_stats[0]) ||
		    NumericStats::Max(input.child_stats[0]) != Value::INTEGER(3)) {
			return nullptr;
		}
		auto state = context.GetContext().GetRegisteredState().Get<NativeAggregateMetadataFailure>(
		    "cbo-aggregate-selected-failure");
		REQUIRE(state);
		state->selected_callbacks++;
		if (state->selected_callbacks == 2) {
			if (state->interrupt) {
				context.Interrupt();
				context.InterruptCheck();
			}
			throw InvalidInputException("native aggregate selected metadata failure");
		}
		return nullptr;
	}
};

struct NativeFunctionMetadataBudget : ClientContextState {
	idx_t callbacks = 0;

	static unique_ptr<BaseStatistics> Statistics(ClientContext &context, BoundAggregateExpression &,
	                                             AggregateStatisticsInput &) {
		auto state =
		    context.GetContext().GetRegisteredState().Get<NativeFunctionMetadataBudget>("cbo-function-metadata-budget");
		REQUIRE(state);
		state->callbacks++;
		return nullptr;
	}
};
} // namespace

TEST_CASE("CBO native search places physical expressions in the owning Memo group", "[cbo][cbo_physical_memo]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto logical_count = memo.GetGroupExpressions(root).size();
	auto version = memo.GetVersion();
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	auto statistics_version = statistics.GetVersion();
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, RequiredProperties());
	REQUIRE(result.best);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(memo.GetGroupExpressions(root).size() > logical_count);
	REQUIRE(result.best->physical_expression.IsValid());
	auto &physical = memo.GetPhysicalExpression(result.best->physical_expression);
	REQUIRE(physical.origin == result.best->expression);
	REQUIRE(physical.implementation == provider.GetParameters(*result.best).physical_operator);
	REQUIRE(memo.GetChildGroups(result.best->physical_expression).empty());
	REQUIRE(memo.GetVersion() == version);
	REQUIRE(statistics.GetVersion() == statistics_version);
	con.Rollback();
}

namespace {
GroupId BindCandidateQuery(Connection &con, Memo &memo, const string &sql, bool push_filter = false) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (push_filter) {
		Optimizer optimizer(*planner.binder, *con.context);
		FilterPushdown pushdown(optimizer);
		planner.plan = pushdown.Rewrite(std::move(planner.plan));
		planner.plan->ResolveOperatorTypes();
	}
	return memo.InsertLogicalPlan(std::move(planner.plan));
}

TEST_CASE("CBO implementation rules freeze independently of exploration and emit typed inputs",
          "[cbo][cbo_physical_memo]") {
	NativeRuleRegistry registry;
	REQUIRE_THROWS(registry.Implementations());
	LogicalDummyScan leaf(TableIndex(1));
	REQUIRE_THROWS(registry.CanImplement(leaf));
	NativeRuleRegistry empty;
	empty.Freeze();
	REQUIRE_FALSE(empty.CanImplement(leaf));
	REQUIRE_THROWS(registry.RegisterImplementation({}));
	RegisterNativeImplementationRules(registry);
	REQUIRE_THROWS(RegisterNativeImplementationRules(registry));
	registry.Freeze();
	REQUIRE(registry.GetRuleCount() == 0);
	REQUIRE(registry.CanImplement(leaf));
	REQUIRE(DefaultImplementationRules().CanImplement(leaf));
	for (auto &rule : registry.Implementations()) {
		REQUIRE(rule.definition);
		CHECK(NativeImplementation(rule.family) == rule.definition->implementation);
	}
	NativeRuleRegistry empty_rule_registry;
	auto invalid = registry.Implementations().front();
	invalid.definition.reset();
	REQUIRE_THROWS_WITH(empty_rule_registry.RegisterImplementation(std::move(invalid)),
	                    Catch::Contains("Incomplete physical implementation rule"));
	REQUIRE_THROWS_WITH(NativeImplementation(PhysicalOperatorId(1)), Catch::Contains("Unknown native operator family"));
	REQUIRE_THROWS(RegisterNativeImplementationRules(registry));
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT i + 1 FROM range(10) t(i) WHERE i > 2");
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	auto batch = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(batch.complete);
	REQUIRE(batch.expressions.size() == 1);
	auto &alternative = batch.expressions[0];
	REQUIRE(alternative.physical.op);
	REQUIRE(alternative.physical.op->CostModel());
	REQUIRE(alternative.physical.origin == expression);
	REQUIRE(alternative.children == memo.GetChildGroups(expression));
	auto seed = FirstSeedForTest(provider, root, RequiredProperties(), {}, budget);
	REQUIRE(seed);
	REQUIRE(seed->op);
	REQUIRE(seed->op->Matches(*alternative.physical.op));
	REQUIRE(seed->children == alternative.children);
	auto child = memo.GetRepresentativeExpressionId(alternative.children.at(0));
	idx_t matches = 0;
	for (const auto &rule : registry.Implementations()) {
		if (rule.family == alternative.physical.implementation) {
			REQUIRE_FALSE(
			    rule.Matches(memo.GetOperatorSnapshot(child).GetOperator(), memo.GetChildGroups(child).size()));
			matches++;
		}
	}
	REQUIRE(matches == 1);
	con.Rollback();
}

TEST_CASE("CBO validates each native transform result before publishing its batch",
          "[cbo][cbo_physical_memo][cbo_rule_batches]") {
	enum class Fault { FAMILY, ORIGIN, INPUT, ENFORCER, VERSION, SOURCE };
	auto fault = GENERATE(Fault::FAMILY, Fault::ORIGIN, Fault::INPUT, Fault::ENFORCER, Fault::VERSION, Fault::SOURCE);
	CAPTURE(fault);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT 42");
	auto source = memo.GetRepresentativeExpressionId(root);
	NativeRuleRegistry registry;
	for (auto rule : DefaultImplementationRules().Implementations()) {
		if (rule.definition->implementation != NativePhysicalImplementation::PROJECTION) {
			continue;
		}
		rule.generate = [build = rule.generate, fault](const Memo &memo, const MemoBinding &binding, idx_t position) {
			auto result = build(memo, binding, position);
			result.more = position == 0;
			if (!position) {
				return result;
			}
			auto &physical = result.value->physical;
			switch (fault) {
			case Fault::FAMILY:
			case Fault::ORIGIN: {
				auto family = fault == Fault::FAMILY ? PhysicalOperatorId(2048) : physical.op->family;
				auto identity =
				    memo.GetLogicalExpressionIdentity(binding.expression) + (fault == Fault::ORIGIN ? 1 : 0);
				physical.op = make_shared_ptr<cbo::PhysicalProjection>(
				    family, identity, memo.GetOperatorSnapshotOwner(binding.expression));
				break;
			}
			case Fault::INPUT:
				result.value->children.at(0) = binding.group;
				break;
			case Fault::ENFORCER:
				physical.enforcer = true;
				break;
			case Fault::VERSION:
				physical.implementation_version = 1;
				break;
			case Fault::SOURCE:
				physical.source_transform = cbo::TransformId::GET_TO_SCAN;
				break;
			}
			return result;
		};
		registry.RegisterImplementation(std::move(rule));
	}
	registry.Freeze();
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	REQUIRE_THROWS_WITH(CollectTemplatesForTest(provider, source, budget),
	                    Catch::Contains("Invalid physical alternative"));
	CHECK_FALSE(memo.NextImplementation(source));
	con.Rollback();
}

TEST_CASE("CBO physical handles expose the selected relational operators", "[cbo][cbo_physical_memo]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT i + 1 FROM range(10) t(i) WHERE i > 2");
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, RequiredProperties());
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	auto winner = result.best;
	for (auto family : {NativePhysicalImplementation::PROJECTION, NativePhysicalImplementation::FILTER,
	                    NativePhysicalImplementation::TABLE_SCAN}) {
		REQUIRE(winner);
		cbo::PhysicalExpressionHandle handle(memo, *winner);
		REQUIRE(&handle.Selection() == winner.get());
		REQUIRE_THROWS(handle.SelectedChild(winner->children.size()));
		const auto &descriptor = handle.Descriptor();
		REQUIRE(descriptor.op);
		REQUIRE(descriptor.op->AcceptsArity(handle.Arity()));
		REQUIRE_FALSE(descriptor.op->AcceptsArity(handle.Arity() + 1));
		REQUIRE(descriptor.op->PreservesOrder() == (family != NativePhysicalImplementation::TABLE_SCAN));
		REQUIRE(descriptor.op->PreservesPartitions() == (family != NativePhysicalImplementation::TABLE_SCAN));
		if (family == NativePhysicalImplementation::PROJECTION) {
			REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(descriptor, {}), Catch::Contains("input arity"));
			RequiredProperties parent;
			parent.positional_input = PositionalInput::SCAN_OR_PROJECTION;
			parent.allow_distinct_limit_projection = true;
			parent.distinct_limit = 9;
			RequiredProperties input;
			descriptor.op->RequireInput(0, parent, input);
			REQUIRE(input.positional_input == PositionalInput::SCAN);
			REQUIRE(input.distinct_limit == parent.distinct_limit);
			DerivedProperties child;
			child.distinct_limit = 7;
			DerivedProperties output;
			descriptor.op->DeriveProperties({child}, output);
			REQUIRE(output.distinct_limit == child.distinct_limit);
		}
		REQUIRE(NativeImplementation(descriptor.op->family) == family);
		shared_ptr<const cbo::PhysicalOperator> duplicate;
		for (const auto &rule : DefaultImplementationRules().Implementations()) {
			if (rule.Produces(descriptor.implementation)) {
				auto result = rule.Next(memo, MemoBinding::BindGroupLeaves(memo, descriptor.origin), 0);
				REQUIRE(result.value);
				duplicate = result.value->physical.op;
				break;
			}
		}
		REQUIRE(duplicate);
		REQUIRE(descriptor.op->Matches(*duplicate));
		REQUIRE(descriptor.op->HashValue() == duplicate->HashValue());
		REQUIRE(handle.ChildGroups().size() == winner->children.size());
		if (family == NativePhysicalImplementation::TABLE_SCAN) {
			REQUIRE(handle.ChildGroups().empty());
		} else {
			REQUIRE(handle.ChildGroups().size() == 1);
			REQUIRE(handle.ChildGroups()[0] == winner->children[0]->key->group);
			REQUIRE(&handle.SelectedChild(0) == winner->children[0].get());
			winner = winner->children[0];
		}
	}
	con.Rollback();
}

TEST_CASE("CBO hash join prices physical key batches independently of scheduling order", "[cbo][cbo_hash_pricing]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT a.i FROM range(10) a(i) JOIN range(3) b(j) ON a.i = b.j");
	auto project = memo.GetRepresentativeExpressionId(root);
	auto id = memo.GetRepresentativeExpressionId(memo.GetChildGroups(project).at(0));
	const auto &snapshot = memo.GetOperatorSnapshot(id);
	cbo::PhysicalHashJoin op(NativeFamily(NativePhysicalImplementation::HASH_JOIN),
	                         memo.GetLogicalExpressionIdentity(id), memo.GetOperatorSnapshotOwner(id));
	REQUIRE(op.ChildOptimizationOrder() == vector<idx_t> {1, 0});
	REQUIRE(op.Role(0) == cbo::InputRole::PROBE);
	REQUIRE(op.Role(1) == cbo::InputRole::BUILD);
	auto program = op.PrepareCost(snapshot.GetScalarProperties([]() {}));
	REQUIRE(program);
	REQUIRE_FALSE(program->Start());
	CostInput input;
	op.ConfigureCost(input);
	input.inputs = {{10, 10, 8, false, false, 2}, {3, 3, 8, false, false, 3}};
	CHECK(program->ExpressionWork(input) == 6);
	input.inputs[1].batch_rows = 1;
	CHECK(program->ExpressionWork(input) == 8);
	input.inputs.pop_back();
	REQUIRE_THROWS(program->ExpressionWork(input));
	con.Rollback();
}

TEST_CASE("CBO relational identity checks semantics across independent Memos", "[cbo][cbo_physical_memo]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	auto projection = [&](const string &sql) {
		Memo memo;
		auto root = BindCandidateQuery(con, memo, sql);
		auto id = memo.GetRepresentativeExpressionId(root);
		return make_shared_ptr<cbo::PhysicalProjection>(PhysicalOperatorId(1), memo.GetLogicalExpressionIdentity(id),
		                                                memo.GetOperatorSnapshotOwner(id));
	};
	auto first = projection("SELECT 1, 2");
	auto same = projection("SELECT 1, 2");
	auto reversed = projection("SELECT 2, 1");
	REQUIRE(first->Matches(*same));
	REQUIRE(first->HashValue() == same->HashValue());
	REQUIRE_FALSE(first->Matches(*reversed));
	REQUIRE(first->Parameters().expressions.size() == 2);
	con.Rollback();
}

void ReverseCandidateProjection(Memo &memo, GroupId input) {
	auto expression = memo.GetRepresentativeExpressionId(input);
	const auto &snapshot = memo.GetOperatorSnapshot(expression);
	REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto reversed = snapshot.CopyOperatorWithoutChildren();
	std::swap(reversed->expressions[0], reversed->expressions[1]);
	reversed->children.push_back(
	    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
	reversed->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(reversed));
	auto alias = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(expression)).group;
	vector<idx_t> mapping {1, 0};
	for (idx_t i = 2; i < snapshot.GetOutputBindings().size(); i++) {
		mapping.push_back(i);
	}
	memo.MergeGroups(alias, input, mapping);
}

GroupId FindCandidateJoin(const Memo &memo) {
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return memo.GetExpressionGroup(expression);
		}
	}
	throw InternalException("Missing test join");
}
} // namespace

TEST_CASE("CBO native ORDER, partitioned ORDER and TopN resume wide keys and projected sort costs",
          "[cbo][cbo_native_physical][cbo_order_resume]") {
	const auto implementation = GENERATE(NativePhysicalImplementation::ORDER, NativePhysicalImplementation::TOP_N,
	                                     NativePhysicalImplementation::UNION_ALL);
	const bool topn = implementation == NativePhysicalImplementation::TOP_N;
	const bool partitioned = implementation == NativePhysicalImplementation::UNION_ALL;
	const auto allowance = GENERATE(idx_t(1), idx_t(16), idx_t(31), idx_t(100000));
	CAPTURE(topn, partitioned, allowance);
	DuckDB db(nullptr);
	Connection con(db);
	if (partitioned) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE range_order(k INTEGER)"));
	}
	con.BeginTransaction();
	Memo memo;
	string sql = partitioned ? "SELECT k" : "SELECT 0";
	for (idx_t i = 1; i < 64; i++) {
		sql += ", " + to_string(i);
	}
	if (partitioned) {
		sql += " FROM range_order";
	}
	auto input = BindCandidateQuery(con, memo, sql);
	auto bindings = memo.GetOriginalOutputBindings(input);
	vector<BoundOrderByNode> keys;
	OrderSpec expected;
	expected.scope = PropertyScope::GLOBAL;
	for (idx_t i = 0; i < 48; i++) {
		auto direction = i % 2 ? OrderType::ASCENDING : OrderType::DESCENDING;
		auto nulls = i % 3 ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST;
		keys.emplace_back(direction, nulls, make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[i]));
		if (topn || i < 40) {
			expected.keys.push_back({topn ? i : 62 - i, direction, nulls, ""});
		}
	}
	unique_ptr<LogicalOperator> op;
	if (topn) {
		op = make_uniq<LogicalTopN>(std::move(keys), 17, 5);
	} else {
		auto order = make_uniq<LogicalOrder>(std::move(keys));
		for (idx_t i = 64; i > 0; i--) {
			if (i != 41) {
				order->projection_map.emplace_back(i - 1);
			}
		}
		op = std::move(order);
	}
	op->children.push_back(make_uniq<LogicalEmptyResult>(vector<LogicalType>(64, LogicalType::INTEGER), bindings));
	op->ResolveOperatorTypes();
	auto group =
	    memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(op)).snapshot, {input}).group;
	auto expression = memo.GetRepresentativeExpressionId(group);
	if (partitioned) {
		auto plan =
		    NativeCandidatePlan::CreatePartitionedOrder(memo, expression, {Value::INTEGER(0)}, TableIndex(1000000));
		auto inserted = memo.InsertEquivalentPlan(group, std::move(plan));
		REQUIRE(inserted);
		REQUIRE(memo.GetPartitionedOrderSource(inserted->expression) == expression);
		expression = inserted->expression;
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto templates = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(templates.complete);
	REQUIRE_FALSE(templates.expressions.empty());
	auto &entry = templates.expressions.front();
	if (!partitioned) {
		REQUIRE(entry.physical.op);
		REQUIRE(entry.physical.op->CostModel());
		CHECK(entry.physical.op->Sources() == cbo::SourceBehavior::SINGLE);
		CHECK_FALSE(entry.physical.op->PreservesOrder());
		CHECK_FALSE(entry.physical.op->EnforcedOrder());
	}
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);
	OptimizationContextKey key;
	key.group = group;
	key.required.columns = provider.GetOutputColumns(group, budget);
	RequestCursor preparation;
	auto prepare = [&]() {
		return provider.PrepareCandidate(physical->expression, key.required, key.environment, budget, preparation);
	};
	SearchCandidateBatch batch;
	const idx_t max_stops = allowance == 1 ? 4096 : 256;
	idx_t stops = 0;
	for (; stops < max_stops; stops++) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		batch = prepare();
		if (batch.complete) {
			break;
		}
		REQUIRE(slice.IsSearchStopped());
		REQUIRE(batch.candidates.empty());
	}
	REQUIRE(batch.complete);
	CHECK((stops > 0) == (allowance < 100000));
	REQUIRE(batch.candidates.size() == 1);
	auto &candidate = batch.candidates.front();
	auto reference = prepare();
	REQUIRE(reference.candidates.size() == 1);
	auto &baseline = reference.candidates.front();
	CHECK(candidate.properties->Derive(key.required, {}).order == expected);
	REQUIRE(candidate.children.size() == (partitioned ? 2 : 1));
	for (idx_t i = 0; i < candidate.children.size(); i++) {
		CHECK(candidate.RequestChild(statistics, i, key, {}).required.columns ==
		      provider.GetOutputColumns(candidate.children[i], budget));
	}
	if (partitioned) {
		CHECK(candidate.cost.operation == CostOperation::UNION_ALL);
		CHECK(candidate.properties->Derive(key.required, {}).order ==
		      baseline.properties->Derive(key.required, {}).order);
	} else {
		CHECK(candidate.cost.operation == (topn ? CostOperation::TOP_N : CostOperation::SORT));
		if (topn) {
			CHECK(candidate.cost.retained_rows == 22);
			CHECK(candidate.cost.sort_key_bytes > string_t::INLINE_LENGTH);
			CHECK(candidate.cost.sort_key_bytes == baseline.cost.sort_key_bytes);
		} else {
			CHECK(candidate.cost.sort_key_bytes > 0);
			CHECK(candidate.cost.sort_payload_bytes > 0);
			CHECK(candidate.cost.sort_key_bytes == baseline.cost.sort_key_bytes);
			CHECK(candidate.cost.sort_payload_bytes == baseline.cost.sort_payload_bytes);
			CHECK(candidate.cost.variable_state == baseline.cost.variable_state);
		}
	}
	con.Rollback();
}

static string WideSortProjection() {
	string sql = "SELECT 'key' AS label";
	for (idx_t i = 1; i < 64; i++) {
		sql += ", " + to_string(i);
	}
	return sql;
}

static OrderSpec WideSortOrder() {
	OrderSpec order;
	order.scope = PropertyScope::GLOBAL;
	for (idx_t i = 0; i < 48; i++) {
		order.keys.push_back({i, i % 2 ? OrderType::ASCENDING : OrderType::DESCENDING,
		                      i % 3 ? OrderByNullType::NULLS_LAST : OrderByNullType::NULLS_FIRST,
		                      i == 0 ? "nocase" : ""});
	}
	return order;
}

TEST_CASE("CBO interleaved enforcer requests retain separate progress on the same search session",
          "[cbo][cbo_sort_resume][cbo_request_cursor]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, WideSortProjection());
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession session(*con.context, memo, statistics);
	vector<CostContext> plans;
	RequestCursor cursors[2];
	bool done[2] = {false, false};
	for (idx_t i = 0; i < 2; i++) {
		auto request = make_shared_ptr<OptimizationContextKey>();
		request->group = group;
		request->required.columns = session.GetOutputColumns(group, budget);
		request->required.order = WideSortOrder();
		if (i) {
			request->required.order.keys.pop_back();
		}
		plans.emplace_back(std::move(request));
		auto &plan = plans.back();
		plan.properties.columns = plan.key->required.columns;
		plan.properties.distribution.type = DistributionType::SINGLE;
		plan.properties.distribution.placements = {0};
	}
	for (idx_t round = 0; round < 4096 && !(done[0] && done[1]); round++) {
		for (idx_t i = 0; i < 2; i++) {
			if (done[i]) {
				continue;
			}
			SearchBudget::WorkScope slice(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto batch = session.GetEnforcers(plans[i], budget, cursors[i]);
			if (!batch.complete) {
				REQUIRE(slice.IsSearchStopped());
				REQUIRE(batch.candidates.empty());
				REQUIRE(cursors[i].Suspended());
				continue;
			}
			REQUIRE_FALSE(cursors[i].Suspended());
			REQUIRE(round > 0);
			REQUIRE(batch.candidates.size() == 1);
			CHECK(session.GetParameters(batch.candidates.front()).enforced_order == plans[i].key->required.order);
			done[i] = true;
		}
	}
	REQUIRE(done[0]);
	REQUIRE(done[1]);
	con.Rollback();
}

TEST_CASE("CBO sort enforcers resume wide collated orders across discovery and preparation",
          "[cbo][cbo_native_physical][cbo_sort_resume]") {
	const auto allowance = GENERATE(idx_t(1), idx_t(13), idx_t(100000));
	const bool physical = GENERATE(false, true);
	CAPTURE(allowance, physical);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, WideSortProjection());
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto request = make_shared_ptr<OptimizationContextKey>();
	request->group = group;
	auto &required = request->required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.order = WideSortOrder();
	CostContext selected(std::move(request));
	selected.properties.columns = required.columns;
	selected.properties.distribution.type = DistributionType::SINGLE;
	selected.properties.distribution.placements = {0};
	PhysicalSearchSession benchmark(*con.context, memo, statistics);
	auto start = budget.GetConsumedWork();
	auto reference = benchmark.GetEnforcers(selected, budget);
	REQUIRE(reference.complete);
	REQUIRE(reference.candidates.size() == 1);
	auto work = budget.GetConsumedWork() - start;
	PhysicalExpressionDescriptor descriptor;
	descriptor.origin = memo.GetRepresentativeExpressionId(group);
	descriptor.implementation = NativeFamily(NativePhysicalImplementation::ORDER);
	descriptor.implementation_version = provider.GetVersion();
	descriptor.enforcer = true;
	descriptor.order = required.order;
	descriptor.op = reference.candidates.front().op;
	REQUIRE(descriptor.op);
	REQUIRE(descriptor.op->EnforcedOrder());
	auto entry = memo.InsertPhysicalExpression(std::move(descriptor), {group});
	REQUIRE(entry);
	RequestCursor preparation;
	auto prepare = [&]() {
		return physical ? provider.PrepareCandidate(entry->expression, required, selected.key->environment, budget,
		                                            preparation)
		                : provider.GetEnforcers(selected, budget, preparation);
	};
	start = budget.GetConsumedWork();
	SearchCandidateBatch batch;
	idx_t stops = 0;
	for (; stops <= work; stops++) {
		SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		batch = prepare();
		if (batch.complete) {
			break;
		}
		REQUIRE(scope.IsSearchStopped());
		REQUIRE(batch.candidates.empty());
	}
	REQUIRE(batch.complete);
	CHECK(budget.GetConsumedWork() - start == work);
	REQUIRE(batch.candidates.size() == 1);
	auto &candidate = batch.candidates.front();
	auto &expected = reference.candidates.front();
	auto repeat = prepare();
	REQUIRE(repeat.candidates.size() == 1);
	CHECK(candidate.implementation == repeat.candidates.front().implementation);
	CHECK(candidate.cost.sort_key_bytes == expected.cost.sort_key_bytes);
	CHECK(candidate.cost.sort_payload_bytes == expected.cost.sort_payload_bytes);
	CHECK(candidate.cost.extra_cpu_work == expected.cost.extra_cpu_work);
	CHECK(candidate.properties->Derive(required, {}).order == required.order);
	CHECK(candidate.RequestChild(statistics, 0, *selected.key, {}).required.order.keys.empty());
	auto &recipe = provider.GetParameters(candidate);
	CHECK(recipe.enforced_order == required.order);
	auto &keys = *recipe.EnforcedKeys();
	REQUIRE(keys.size() == required.order.keys.size());
	CHECK(keys[0].expression->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
	for (idx_t i = 0; i < keys.size(); i++) {
		CHECK(keys[i].type == required.order.keys[i].direction);
		CHECK(keys[i].null_order == required.order.keys[i].null_order);
	}

	auto snapshot = statistics.GetGroupStatisticsSnapshot(group);
	auto view = snapshot->CopyStatistics(budget);
	view.relation.max_cardinality = optional_idx(0);
	RelationStatisticsHelper::ApplyCardinality(view.relation, CardinalityValue(0));
	view.rows = optional_idx(0);
	auto refined = make_shared_ptr<const NativeStatisticsSnapshot>(snapshot->version, group, view, budget,
	                                                               snapshot->group_version, snapshot->dependencies);
	REQUIRE(recipe.estimated_cardinality != refined->GetCardinalityForPlan());
	auto child = make_shared_ptr<CostContext>(selected.key);
	child->statistics = refined;
	child->baseline_statistics = snapshot;
	child->properties = selected.properties;
	REQUIRE_THROWS_MATCHES(child->SelectedRelation(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("selected executable child")));
	child->state = CostContextState::COSTED;
	CostContext owner(selected.key);
	owner.id = CostContextId(1);
	owner.state = CostContextState::COSTING;
	owner.expression = candidate.expression;
	owner.children = {child};
	owner.statistics = refined;
	owner.baseline_statistics = snapshot;
	start = budget.GetConsumedWork();
	optional<FinalizedCandidate> finalized;
	// Start, consume the child, hash each key once and register the refined estimate.
	const auto expected_work = 2 + keys.size() + 1;
	for (idx_t step = 0; step < expected_work; step++) {
		SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		finalized = candidate.pricing.Evaluate(owner, budget, false);
		if (finalized) {
			break;
		}
		REQUIRE(scope.IsSearchStopped());
	}
	REQUIRE(finalized);
	CHECK(budget.GetConsumedWork() - start == expected_work);
	REQUIRE(finalized->parameters);
	CHECK(NativeParameters(finalized->parameters)->estimated_cardinality == 0);
	CHECK(NativeParameters(finalized->parameters)->enforced_order == required.order);
	auto frozen = NativeParameters(finalized->parameters)->EnforcedKeys();
	REQUIRE(frozen == recipe.EnforcedKeys());
	auto &copied = *frozen;
	REQUIRE(copied.size() == keys.size());
	for (idx_t i = 0; i < keys.size(); i++) {
		CHECK(copied[i].Equals(keys[i]));
	}
	con.Rollback();
}

TEST_CASE("CBO wide physical requests resume across outputs and child layouts",
          "[cbo][cbo_native_physical][cbo_layout_resume]") {
	const auto shape = GENERATE(0, 1, 2, 3, 4);
	const bool child_alias = shape == 3;
	const bool parent_alias = shape == 4;
	const bool repeated = shape == 1 || child_alias || parent_alias;
	const auto allowance = GENERATE(idx_t(1), idx_t(100000), idx_t(32), idx_t(16));
	CAPTURE(shape, allowance);
	DuckDB db(nullptr);
	Connection con(db);
	string schema = "c0 INTEGER";
	for (idx_t i = 1; i < 96; i++) {
		schema += ",c" + to_string(i) + ((child_alias || parent_alias) && i == 1 ? " VARCHAR" : " INTEGER");
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wide_request(" + schema + ")"));
	con.BeginTransaction();
	Memo memo;
	string sql = "SELECT * FROM wide_request";
	if (repeated) {
		sql = "SELECT *,c0 AS repeated FROM wide_request";
	}
	if (shape == 2) {
		sql += " UNION ALL SELECT * FROM wide_request";
	}
	if (child_alias) {
		sql = "SELECT *,c0 AS repeated FROM (SELECT * FROM wide_request) t";
	}
	auto group = BindCandidateQuery(con, memo, sql);
	if (shape == 0) {
		group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(group))[0];
	}
	auto expression = memo.GetRepresentativeExpressionId(group);
	if (child_alias) {
		auto input = memo.GetChildGroups(expression)[0];
		ReverseCandidateProjection(memo, input);
		REQUIRE(memo.ResolveGroup(input) != input);
	}
	if (parent_alias) {
		ReverseCandidateProjection(memo, group);
		group = memo.ResolveGroup(group);
		REQUIRE(memo.GetExpressionGroup(expression) != group);
	}
	SearchBudget budget(*con.context, 1000000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto templates = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(templates.complete);
	REQUIRE_FALSE(templates.expressions.empty());
	auto &entry = templates.expressions.front();
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);
	OptimizationContextKey key;
	key.group = group;
	key.required.columns = provider.GetOutputColumns(group, budget);
	REQUIRE(key.required.columns.size() == (repeated ? 97 : 96));
	if (repeated) {
		key.required.order.keys = {{96, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	}
	if (parent_alias) {
		key.inputs.relational.statistics_columns = {key.required.columns[0]};
	}
	RequestCursor preparation;
	auto prepare = [&]() {
		return provider.PrepareCandidate(physical->expression, key.required, key.environment, budget, preparation);
	};
	{
		SearchBudget::WorkScope slice(budget, 20, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(prepare().complete);
	}
	key.required.columns[2].type = LogicalType::VARCHAR;
	auto invalid = prepare();
	REQUIRE(invalid.complete);
	REQUIRE(invalid.candidates.empty());
	key.required.columns[2].type = LogicalType::INTEGER;
	const idx_t max_stops = allowance == 1 ? 4096 : 256;
	idx_t stops = 0;
	SearchCandidateBatch result;
	for (; stops < max_stops; stops++) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		result = prepare();
		if (result.complete) {
			break;
		}
		REQUIRE(slice.IsSearchStopped());
		REQUIRE(result.candidates.empty());
	}
	REQUIRE(stops < max_stops);
	CHECK((stops > 0) == (allowance < 100000));
	REQUIRE(result.candidates.size() == 1);
	auto &candidate = result.candidates.front();
	CHECK(candidate.physical_expression == physical->expression);
	REQUIRE(candidate.children.size() == idx_t(repeated ? 1 : shape));
	for (idx_t child = 0; child < candidate.children.size(); child++) {
		auto request = candidate.RequestChild(statistics, child, key, {});
		auto declared = memo.GetOutputLayout(candidate.children[child]);
		REQUIRE(request.required.columns.size() == declared.GetColumnCount());
		for (idx_t i = 0; i < declared.GetColumnCount(); i++) {
			CHECK(request.required.columns[i].slot == i);
			CHECK(request.required.columns[i].type.EqualsIncludingCollation(declared.GetType(i)));
		}
		if (parent_alias) {
			REQUIRE(request.inputs);
			auto &stats = request.inputs->relational.statistics_columns;
			// This projection reads every input, including the repeated column.
			CHECK(stats == request.required.columns);
		}
		if (child_alias) {
			DerivedProperties selected;
			selected.columns = provider.GetOutputColumns(candidate.children[child], budget);
			REQUIRE(selected.columns.size() == 96);
			CHECK(selected.columns[0].type == LogicalType::VARCHAR);
			CHECK(selected.columns[1].type == LogicalType::INTEGER);
			selected.partition_source.source = optional_idx(3);
			selected.partition_source.columns.resize(96);
			selected.partition_source.columns[1] = optional_idx(5);
			selected.order = key.required.order;
			selected.order.keys[0].slot = 1;
			auto derived = candidate.properties->Derive(key.required, {selected});
			REQUIRE(derived.partition_source.columns.size() == 97);
			CHECK(derived.partition_source.columns[0].GetIndex() == 5);
			CHECK_FALSE(derived.partition_source.columns[1].IsValid());
			CHECK(derived.partition_source.columns[96].GetIndex() == 5);
			auto expected = key.required.order;
			expected.keys[0].slot = 0;
			CHECK(derived.order == expected);
		}
		if (repeated) {
			auto expected = key.required.order;
			expected.keys[0].slot = 0;
			CHECK(request.required.order == expected);
		}
	}
	con.Rollback();
}

static SearchCandidate PrepareAcrossStops(PhysicalSearchSession &provider, GroupExpressionId physical,
                                          const RequiredProperties &required, SearchBudget &budget, idx_t allowance) {
	RequestCursor preparation;
	SearchCandidateBatch batch;
	for (idx_t step = 0; step < 4096; step++) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto start = budget.GetConsumedWork();
		batch = provider.PrepareCandidate(physical, required, {}, budget, preparation);
		CHECK(budget.GetConsumedWork() - start <= allowance);
		if (batch.complete) {
			break;
		}
		REQUIRE(slice.IsSearchStopped());
		REQUIRE(batch.candidates.empty());
	}
	REQUIRE(batch.complete);
	REQUIRE(batch.candidates.size() == 1);
	return std::move(batch.candidates.front());
}

static void AddPhysicalTemplates(Memo &memo, GroupExpressionId origin, idx_t count) {
	for (idx_t i = 0; i < count; i++) {
		PhysicalExpressionDescriptor descriptor;
		descriptor.origin = origin;
		descriptor.implementation = PhysicalOperatorId(i);
		descriptor.op = make_shared_ptr<TestPhysicalOperator>(descriptor.implementation);
		REQUIRE(memo.InsertPhysicalExpression(descriptor, memo.GetChildGroups(origin)));
	}
}

TEST_CASE("CBO Window preparation resumes wide input requests and statistics dependencies",
          "[cbo][cbo_native_physical][cbo_window_resume]") {
	const bool alias = GENERATE(false, true);
	const bool blocking = GENERATE(false, true);
	const bool single_source = GENERATE(false, true);
	CAPTURE(alias, blocking, single_source);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE window_keys(c0 INTEGER, c1 VARCHAR, PRIMARY KEY(c0, c1))"));
	string sql = "SELECT *, " +
	             string(blocking ? "sum(c0) OVER (PARTITION BY c1 ORDER BY c2)" : "row_number() OVER ()") +
	             " FROM (SELECT c0, c1";
	for (idx_t i = 2; i < 48; i++) {
		sql += ", " + to_string(i) + " c" + to_string(i);
	}
	auto prepare = [&](idx_t allowance) {
		Memo memo;
		auto root = BindCandidateQuery(con, memo, sql + " FROM window_keys) t");
		auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
		auto expression = memo.GetRepresentativeExpressionId(group);
		REQUIRE(memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_WINDOW);
		auto child = memo.GetChildGroups(expression)[0];
		if (alias) {
			ReverseCandidateProjection(memo, child);
			REQUIRE(memo.ResolveGroup(child) != child);
		}
		constexpr idx_t templates_to_skip = 65;
		AddPhysicalTemplates(memo, memo.GetRepresentativeExpressionId(child), templates_to_skip);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		auto templates = CollectTemplatesForTest(provider, expression, budget);
		REQUIRE(templates.complete);
		REQUIRE(templates.expressions.size() == 1);
		auto &entry = templates.expressions.front();
		auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
		REQUIRE(physical);
		OptimizationContextKey key;
		key.group = group;
		key.required.single_source = single_source;
		key.required.columns = provider.GetOutputColumns(group, budget);
		REQUIRE(key.required.columns.size() == 49);
		key.inputs.relational.statistics_columns = {key.required.columns[47]};
		auto start = budget.GetConsumedWork(SearchWork::GENERATE);
		auto context = budget.GetConsumedWork(SearchWork::CONTEXT);
		auto candidate = PrepareAcrossStops(provider, physical->expression, key.required, budget, allowance);
		REQUIRE(candidate.executable);
		// Only the source proof on a merged child walks past its physical templates.
		CHECK(budget.GetConsumedWork(SearchWork::CONTEXT) - context ==
		      (single_source && alias ? templates_to_skip : 0));
		REQUIRE(candidate.pricing);
		CHECK(candidate.properties->Derive(key.required, {}).columns == key.required.columns);
		auto request = candidate.RequestChild(statistics, 0, key, {});
		REQUIRE(request.required.columns.size() == 48);
		auto declared = memo.GetOutputLayout(child);
		for (idx_t i = 0; i < 48; i++) {
			CHECK(request.required.columns[i].slot == i);
			CHECK(request.required.columns[i].type.EqualsIncludingCollation(declared.GetType(i)));
		}
		REQUIRE(request.inputs);
		auto &columns = request.inputs->relational.statistics_columns;
		vector<PropertyColumn> expected;
		if (blocking) {
			expected.assign(request.required.columns.begin(), request.required.columns.begin() + 3);
		}
		expected.push_back(request.required.columns[47]);
		CHECK(columns == expected);
		const auto cold = budget.GetConsumedWork(SearchWork::GENERATE) - start;
		auto repeat = PrepareAcrossStops(provider, physical->expression, key.required, budget, allowance);
		CHECK(repeat.implementation == candidate.implementation);
		auto repeated_request = repeat.RequestChild(statistics, 0, key, {});
		REQUIRE(repeated_request.inputs);
		CHECK(repeated_request.inputs->relational.statistics_columns == expected);
		return make_pair(cold, budget.GetConsumedWork(SearchWork::GENERATE) - start - cold);
	};
	const auto serial = prepare(100000);
	for (idx_t allowance : {1, 19, 48, 49}) {
		CAPTURE(allowance);
		const auto resumed = prepare(allowance);
		CHECK(resumed == serial);
	}
	con.Rollback();
}

TEST_CASE("CBO native UNION ALL preparation charges each child cost once across stops",
          "[cbo][cbo_native_physical][cbo_prepare_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t width = 48;
	auto prepare = [&](idx_t allowance) {
		Memo memo;
		vector<unique_ptr<LogicalOperator>> inputs;
		for (idx_t i = 0; i < width; i++) {
			vector<unique_ptr<Expression>> columns;
			columns.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(int32_t(i))));
			auto project = make_uniq<LogicalProjection>(TableIndex(i + 1), std::move(columns));
			project->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
			inputs.push_back(std::move(project));
		}
		auto plan = make_uniq<LogicalSetOperation>(TableIndex(100), 1, std::move(inputs),
		                                           LogicalOperatorType::LOGICAL_UNION, true);
		plan->ResolveOperatorTypes();
		auto group = memo.InsertLogicalPlan(std::move(plan));
		auto source = memo.GetRepresentativeExpressionId(group);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		auto templates = CollectTemplatesForTest(provider, source, budget);
		REQUIRE(templates.complete);
		auto entry = std::find_if(templates.expressions.begin(), templates.expressions.end(), [](const auto &item) {
			return item.physical.implementation == NativeFamily(NativePhysicalImplementation::UNION_ALL);
		});
		REQUIRE(entry != templates.expressions.end());
		auto physical = memo.InsertPhysicalExpression(std::move(entry->physical), std::move(entry->children));
		REQUIRE(physical);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto before = budget.GetConsumedWork(SearchWork::GENERATE);
		auto candidate = PrepareAcrossStops(provider, physical->expression, required, budget, allowance);
		REQUIRE(candidate.cost.inputs.size() == width);
		CHECK(candidate.cost.operation == CostOperation::UNION_ALL);
		CHECK(candidate.children == memo.GetChildGroups(source));
		for (auto &input : candidate.cost.inputs) {
			CHECK(input.local_rows == 1);
		}
		return budget.GetConsumedWork(SearchWork::GENERATE) - before;
	};
	const auto serial = prepare(10000);
	REQUIRE(serial >= width);
	CHECK(prepare(1) == serial);
	CHECK(prepare(17) == serial);
	con.Rollback();
}

TEST_CASE("CBO string projection preparation resumes both scans and materialization estimates",
          "[cbo][cbo_native_physical][cbo_prepare_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE strings(a VARCHAR, b VARCHAR); "
	                          "INSERT INTO strings VALUES ('AbC',repeat('ä',40)),('xy',NULL)"));
	con.BeginTransaction();
	string sql = "SELECT lower(a), upper(b)";
	for (idx_t i = 1; i < 24; i++) {
		sql += ", lower(a), upper(b)";
	}
	struct Estimate {
		idx_t work;
		double cpu;
		double memory;
	};
	auto prepare = [&](idx_t allowance) {
		Memo memo;
		auto group = BindCandidateQuery(con, memo, sql + " FROM strings");
		auto source = memo.GetRepresentativeExpressionId(group);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		auto templates = CollectTemplatesForTest(provider, source, budget);
		REQUIRE(templates.complete);
		REQUIRE(templates.expressions.size() == 1);
		auto &entry = templates.expressions.front();
		auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
		REQUIRE(physical);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto before = budget.GetConsumedWork(SearchWork::GENERATE);
		auto candidate = PrepareAcrossStops(provider, physical->expression, required, budget, allowance);
		auto &cost = candidate.cost;
		REQUIRE(cost.projection_memory_bytes);
		REQUIRE(*cost.projection_memory_bytes > 48 * sizeof(string_t) * STANDARD_VECTOR_SIZE);
		return Estimate {budget.GetConsumedWork(SearchWork::GENERATE) - before, cost.extra_cpu_work,
		                 *cost.projection_memory_bytes};
	};
	const auto serial = prepare(10000);
	for (idx_t allowance : {1, 17, 47, 48, 49}) {
		CAPTURE(allowance);
		const auto resumed = prepare(allowance);
		CHECK(resumed.work == serial.work);
		CHECK(resumed.cpu == serial.cpu);
		CHECK(resumed.memory == serial.memory);
	}
	con.Rollback();
}

static idx_t CheckSelectedCostResume(Connection &con, const string &sql, bool prune, const OrderSpec &order,
                                     idx_t producer_width = 0,
                                     const std::function<void(const CostInput &)> &check_cost = {},
                                     optional<CostOperation> target = nullopt, bool push_filter = false) {
	struct Result {
		double total;
		double peak;
		double startup;
		idx_t generated;
		idx_t work;
		vector<idx_t> records;
		vector<idx_t> storage;
	};
	auto run = [&](idx_t allowance) {
		Memo memo;
		auto group = BindCandidateQuery(con, memo, sql, push_filter);
		SearchBudget budget(*con.context, 20000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		required.order = order;
		SearchEngine engine(memo, statistics, budget, provider, prune);
		SearchResult result;
		for (idx_t step = 0; step < 4096; step++) {
			const auto start = budget.GetConsumedWork();
			result = engine.OptimizeStages(group, required, {{SearchStageId(9), nullopt, allowance}});
			CHECK(budget.GetConsumedWork() - start <= allowance);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		if (check_cost) {
			auto selected = result.best;
			while (target ? selected->input.operation != *target
			              : !selected->input.aggregate_state_work &&
			                    selected->input.operation != CostOperation::LIMITED_DISTINCT) {
				REQUIRE(selected->children.size() == 1);
				selected = selected->children[0];
			}
			check_cost(selected->input);
		}
		if (!order.keys.empty()) {
			REQUIRE(result.best->enforcer);
			REQUIRE(result.best->properties.order == order);
			const auto &recipe = provider.GetParameters(*result.best);
			REQUIRE(recipe.enforced_order == order);
			auto &keys = *recipe.EnforcedKeys();
			REQUIRE(keys.size() == order.keys.size());
			CHECK(keys.front().expression->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION);
			for (idx_t i = 0; i < keys.size(); i++) {
				CHECK(keys[i].type == order.keys[i].direction);
				CHECK(keys[i].null_order == order.keys[i].null_order);
			}
		}
		Result metrics {result.best->cost.total,
		                result.best->cost.peak_memory_bytes,
		                result.best->cost.startup,
		                budget.GetConsumedWork(SearchWork::GENERATE),
		                budget.GetConsumedWork() + budget.GetMandatoryWorkCount(),
		                {},
		                {}};
		if (producer_width) {
			REQUIRE(result.best->input.operation == CostOperation::CTE);
			const auto &definition = memo.GetPhysicalExpression(result.best->physical_expression).op;
			REQUIRE(definition);
			CHECK(definition->ChildOptimizationOrder() == vector<idx_t>({0, 1}));
			if (result.best->input.cte_policy == CTEExecutionPolicy::MATERIALIZE) {
				REQUIRE(definition->TryCast<cbo::PhysicalMaterializedCTE>());
			} else {
				REQUIRE(definition->TryCast<cbo::PhysicalAdaptiveCTE>());
			}
			auto cte = provider.GetParameters(*result.best).GetProgram<NativeCTEParameters>();
			REQUIRE(cte);
			REQUIRE(cte->producer_types.size() == producer_width);
			auto &block = result.best->input.column_data_block;
			REQUIRE(block);
			REQUIRE(block->vector_bytes.size() > producer_width);
			REQUIRE(block->dedicated_heaps.size() == 1);
			const auto &heap = block->dedicated_heaps.front();
			CHECK(heap.descriptor_index == block->vector_bytes.size() - producer_width + 1);
			CHECK(heap.allocation_bytes >= 300000);
			CHECK(heap.oversized_fraction == 0.5);
			metrics.storage = block->vector_bytes;
		}

		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			auto &records = engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts;
			metrics.records.push_back(records.size());
			for (auto &record : records) {
				if (record->expression == result.best->expression && record->enforcer == result.best->enforcer) {
					CHECK(record->input.extra_cpu_work == result.best->input.extra_cpu_work);
					CHECK(record->input.projection_memory_bytes == result.best->input.projection_memory_bytes);
				}
			}
		}
		return metrics;
	};
	const auto serial = run(20000);
	for (idx_t allowance : {2, 17, 48}) {
		CAPTURE(allowance);
		const auto resumed = run(allowance);
		CHECK(resumed.total == serial.total);
		CHECK(resumed.peak == serial.peak);
		CHECK(resumed.startup == serial.startup);
		CHECK(resumed.generated == serial.generated);
		CHECK(resumed.records == serial.records);
		CHECK(resumed.storage == serial.storage);
	}
	return serial.work;
}

TEST_CASE("CBO derives UNION ALL batch sizes and single-run pipelines in one visit per child",
          "[cbo][cbo_native_physical][cbo_union_batches]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	auto measure = [&](idx_t threads) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
		con.BeginTransaction();
		const string sql = "SELECT 1 UNION ALL SELECT 2 UNION ALL SELECT 3";
		auto work = CheckSelectedCostResume(
		    con, sql, prune, {}, 0,
		    [&](const CostInput &input) {
			    CHECK(input.output.batch_rows == 1);
			    REQUIRE(bool(input.output.pipelines) == (threads == 1));
			    if (input.output.pipelines) {
				    const auto &runs = input.output.pipelines->Runs();
				    REQUIRE(runs.size() == 3);
				    for (idx_t i = 0; i < runs.size(); i++) {
					    CHECK(runs[i].first_run == i);
					    CHECK(runs[i].end_rows == double(i + 1));
				    }
			    }
		    },
		    CostOperation::UNION_ALL);
		con.Rollback();
		return work;
	};
	const auto parallel = measure(2);
	CHECK(measure(1) == parallel);
}

struct CandidateStagedScan : TableScanPlan {
	void Bind(ClientContext &, LogicalOperator &) const override {
		throw InternalException("Cost-only staged scan");
	}
};

TEST_CASE("CBO filter costing resumes staged scan binding and optional kernel pricing",
          "[cbo][cbo_native_physical][cbo_filter_progress]") {
	constexpr auto capacity = selfevol::Program::MAX_TERMS;
	const idx_t width = GENERATE(idx_t(0), idx_t(3), idx_t(16), idx_t(17), selfevol::Program::MAX_TERMS,
	                             selfevol::Program::MAX_TERMS + 1);
	const bool staged = width == 0;
	const bool membership = width > 3;
	const bool implied = width == capacity ? GENERATE(true, false) : true;
	const bool eligible = implied && width <= capacity;
	CAPTURE(width, implied);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE inputs AS SELECT i a,i+1 b,i+2 c FROM range(8192) t(i); "
	                          "CREATE TABLE keys16(k SMALLINT); INSERT INTO keys16 SELECT i FROM range(8192) t(i)"));
	con.BeginTransaction();
	using Experiment = selfevol::FilterExperiment;
	idx_t calls = 0;
	if (!staged) {
		Experiment::EnableCosting(*con.context, [&]() {
			Experiment::Offer offer = [&](const Expression &expr) {
				calls++;
				if (membership) {
					auto binding = selfevol::FilterBinding::Lower(expr);
					if (!binding || !binding->IsSmallIntSet()) {
						return std::optional<selfevol::FilterChoice>();
					}
				}
				return std::make_optional(selfevol::FilterChoice {1, 2, 0.5, 0});
			};
			return std::make_pair(offer, Experiment::Binder());
		});
	}
	auto active = con.Submit("SELECT * FROM range(8192)");
	REQUIRE_FALSE(active->HasError());
	auto run = [&](idx_t allowance) {
		Parser parser(*con.context);
		parser.ParseQuery(membership ? "SELECT * FROM keys16 WHERE k>0"
		                             : "SELECT * FROM inputs WHERE c>1 AND a<5000 AND b!=270");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &filter = *planner.plan->children[0];
		REQUIRE(filter.type == LogicalOperatorType::LOGICAL_FILTER);
		if (membership) {
			// Every bound must be implied by the set, even across a pricing suspension.
			const auto binding = filter.children[0]->GetColumnBindings().front();
			auto ref = [&]() {
				return make_uniq<BoundColumnRefExpression>(LogicalType::SMALLINT, binding);
			};
			auto key = [](int16_t n) {
				return make_uniq<BoundConstantExpression>(Value::SMALLINT(n));
			};
			vector<unique_ptr<Expression>> args;
			args.push_back(ref());
			args.push_back(key(1));
			args.push_back(key(2));
			filter.expressions.clear();
			filter.expressions.push_back(
			    make_uniq<BoundOperatorExpression>(ExpressionType::COMPARE_IN, LogicalType::BOOLEAN, std::move(args)));
			while (filter.expressions.size() < width) {
				auto limit = !implied && filter.expressions.size() + 1 == width
				                 ? 1
				                 : NumericCast<int16_t>(filter.expressions.size() + 1);
				filter.expressions.push_back(
				    BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHANOREQUALTO, ref(), key(limit)));
			}
		}
		REQUIRE(filter.expressions.size() == (staged ? 3 : width));
		if (staged) {
			auto &get = filter.children[0]->Cast<LogicalGet>();
			get.function.get_staged_filter =
			    [](ClientContext &, const LogicalGet &, const vector<unique_ptr<Expression>> &terms,
			       const vector<idx_t> &outputs, shared_ptr<TableFunctionInfo> &) -> shared_ptr<const TableScanPlan> {
				REQUIRE(terms.size() == 3);
				REQUIRE(outputs.size() == 3);
				return make_shared_ptr<CandidateStagedScan>();
			};
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 20000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, false);
		SearchResult result;
		for (idx_t step = 0; step < 1024; step++) {
			auto before = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, required, {{SearchStageId(9), nullopt, allowance}});
			REQUIRE(budget.GetConsumedWork() - before <= allowance);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		idx_t found = 0;
		for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
				if (!record->parameters) {
					continue;
				}
				if (staged && record->input.operation == CostOperation::FILTER_SCAN) {
					const auto &definition = memo.GetPhysicalExpression(record->physical_expression).op;
					REQUIRE(definition);
					REQUIRE(definition->CostModel());
					CHECK(definition->PreservesOrder());
					CHECK(definition->PreservesPartitions());
					RequiredProperties request;
					definition->RequireInput(0, record->key->required, request);
					CHECK(request.filter_scan_input);
					REQUIRE(record->children.size() == 1);
					CHECK(record->children[0]->key->required.filter_scan_input);
					REQUIRE(NativeParameters(record->parameters)->GetProgram<TableScanPlan>());
					found++;
				}
				if (!staged && NativeParameters(record->parameters)->GetProgram<cbo::FilterImplementation>()) {
					found++;
				}
			}
		}
		REQUIRE((found > 0) == eligible);
		return std::make_tuple(result.best->cost.total, found, budget.GetConsumedWork(SearchWork::GENERATE));
	};
	auto serial = run(20000);
	auto offers = calls;
	calls = 0;
	auto resumed = run(2);
	CHECK(serial == resumed);
	CHECK(offers == calls);
	if (membership) {
		CHECK((calls > 0) == (width <= capacity));
	}
	if (!staged) {
		Experiment::Disable(*con.context);
	}
	active.reset();
	con.Rollback();
}

TEST_CASE("CBO SAMPLE resumes across wide layouts and selected input trees",
          "[cbo][cbo_native_physical][cbo_sample_resume]") {
	const auto prune = GENERATE(false, true);
	const auto method = GENERATE("10 ROWS (system,42)", "25 PERCENT (bernoulli,42)", "5 ROWS (reservoir,42)");
	CAPTURE(prune, method);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	CheckSelectedCostResume(con,
	                        string("SELECT * FROM (SELECT i, i+1 a, i+2 b, i+3 c, i+4 d, i+5 e FROM range(8192) t(i) "
	                               "WHERE i>10) s USING SAMPLE ") +
	                            method,
	                        prune, {});
	con.Rollback();
}

TEST_CASE("CBO limited distinct resumes selected input pricing across stage boundaries",
          "[cbo][cbo_native_physical][cbo_limited_resume]") {
	const auto prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	CheckSelectedCostResume(con, "SELECT DISTINCT i%100 v FROM range(1000000) t(i) LIMIT 10", prune, {}, 0,
	                        [](const CostInput &input) {
		                        REQUIRE(input.operation == CostOperation::LIMITED_DISTINCT);
		                        CHECK(input.consumed_rows == STANDARD_VECTOR_SIZE);
		                        REQUIRE(input.aggregate_memory_bytes);
	                        });
	auto memory = [&](const string &key) {
		double bytes = 0;
		CheckSelectedCostResume(con, "SELECT DISTINCT " + key + " FROM range(1000000) t(i) LIMIT 10", prune, {}, 0,
		                        [&](const CostInput &input) {
			                        REQUIRE(input.operation == CostOperation::LIMITED_DISTINCT);
			                        REQUIRE(input.aggregate_memory_bytes);
			                        bytes = *input.aggregate_memory_bytes;
		                        });
		return bytes;
	};
	// Both hash layouts fit one block. Each group chunk adds one BIGINT and two validity masks.
	const auto flat = memory("struct_pack(a:=i)");
	const auto nested = memory("struct_pack(a:=i,b:=struct_pack(c:=i))");
	const auto extra =
	    sizeof(int64_t) * STANDARD_VECTOR_SIZE + 2 * ValidityMask::ValidityMaskSize(STANDARD_VECTOR_SIZE);
	CHECK(nested == flat + 2 * extra);
	con.Commit();
}

TEST_CASE("CBO hash state costing resumes across distinct replays and grouping sets",
          "[cbo][cbo_native_physical][cbo_hash_state_resume]") {
	const auto prune = GENERATE(false, true);
	const auto shape = GENERATE(0, 1, 2, 3, 4, 5);
	CAPTURE(prune, shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE hash_inputs AS SELECT i, (i%5)::INTEGER k, "
	                          "(i%7)::VARCHAR s FROM range(8192) t(i)"));
	con.BeginTransaction();
	const string distinct = "count(DISTINCT i) FILTER (WHERE k>1), sum(DISTINCT i) FILTER (WHERE k>1), "
	                        "count(DISTINCT s), sum(k)";
	const vector<string> queries {"SELECT " + distinct + " FROM hash_inputs",
	                              "SELECT s," + distinct + " FROM hash_inputs GROUP BY GROUPING SETS ((s),())",
	                              "SELECT k,sum(i),max(i) FROM hash_inputs GROUP BY k",
	                              "SELECT s,sum(i),max(i) FROM hash_inputs GROUP BY GROUPING SETS ((s),())",
	                              "SELECT k,s,sum(i) FROM hash_inputs GROUP BY k,s",
	                              "SELECT count(DISTINCT i) FILTER (WHERE false) FROM "
	                              "(SELECT i FROM hash_inputs UNION ALL SELECT i FROM hash_inputs) t"};
	CheckSelectedCostResume(con, queries[shape], prune, {});
	con.Rollback();
}

TEST_CASE("CBO hash costing resumes nested widths and overlapping source ranges",
          "[cbo][cbo_native_physical][cbo_nested_hash_resume]") {
	const auto prune = GENERATE(false, true);
	const auto parallel = GENERATE(false, true);
	CAPTURE(prune, parallel);
	DuckDB db(nullptr);
	Connection con(db);
	if (parallel) {
		REQUIRE_NO_FAIL(con.Query("SET threads=2; SET perfect_ht_threshold=0; CREATE TABLE ranges AS SELECT "
		                          "(i%101)::INTEGER k,i FROM range(368640) t(i)"));
	} else {
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE nested_keys AS SELECT "
		                          "{'a':i,'b':[i,i+1]::BIGINT[2],'c':{'v':i::VARCHAR}} k FROM range(128) t(i)"));
	}
	con.BeginTransaction();
	const string sql =
	    parallel ? "SELECT k,sum(i) FROM ranges GROUP BY k" : "SELECT count(DISTINCT k) FROM nested_keys";
	CheckSelectedCostResume(con, sql, prune, {}, 0, [&](const CostInput &input) {
		if (parallel) {
			REQUIRE(input.operation == CostOperation::HASH_AGGREGATE);
			const auto groups = input.output.local_rows;
			REQUIRE(groups > 0);
			CHECK(input.aggregate_state_work->combine_states == groups);
			CHECK(input.aggregate_state_work->merge_key_work == 2 * groups);
		} else {
			REQUIRE(input.distinct_inputs.size() == 1);
			const auto &replay = input.distinct_inputs.front();
			CHECK(replay.width_bytes == 3 * sizeof(int64_t) + sizeof(string_t));
			CHECK(replay.has_variable_width);
		}
	});
	con.Rollback();
}

TEST_CASE("CBO selected projection layouts resume through a wide limit",
          "[cbo][cbo_native_physical][cbo_projection_omission]") {
	const auto prune = GENERATE(false, true);
	CAPTURE(prune);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	string sql = "SELECT * FROM (SELECT i AS c0";
	for (idx_t i = 1; i < 32; i++) {
		sql += ", i AS c" + to_string(i);
	}
	CheckSelectedCostResume(con, sql + " FROM range(8) t(i) LIMIT 4) q", prune, {});
	con.Rollback();
}

TEST_CASE("CBO selected CTE costs resume wide producer storage layouts",
          "[cbo][cbo_native_physical][cbo_cte_finalize]") {
	const auto prune = GENERATE(false, true);
	CAPTURE(prune);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE strings(a VARCHAR, b VARCHAR); INSERT INTO strings VALUES "
	                          "(repeat('x',1024),repeat('y',300000)), ('a','b')"));
	con.BeginTransaction();
	string sql = "SELECT a,b";
	for (idx_t i = 2; i < 24; i++) {
		sql += ", " + to_string(i);
	}
	sql += " FROM strings";
	CheckSelectedCostResume(con, "WITH q AS MATERIALIZED (" + sql + ") SELECT 42 FROM q", prune, {}, 24);
	CheckSelectedCostResume(con, "SELECT * FROM range(1) l(i) CROSS JOIN (" + sql + ") r", prune, {});
	con.Rollback();
}

TEST_CASE("CBO selected sort enforcer costs resume through registration",
          "[cbo][cbo_native_physical][cbo_sort_finalize]") {
	const auto prune = GENERATE(false, true);
	CAPTURE(prune);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	CheckSelectedCostResume(con, WideSortProjection(), prune, WideSortOrder());
	con.Rollback();
}

TEST_CASE("CBO candidate preparation indexes only the binding prefix read by a projection",
          "[cbo][cbo_native_physical][cbo_cost_input_prefix]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const idx_t width = 64;
	auto prepare = [&](idx_t slot, idx_t allowance) {
		CAPTURE(slot, allowance);
		Memo memo;
		auto bindings = LogicalOperator::GenerateColumnBindings(TableIndex(1), width);
		vector<unique_ptr<Expression>> columns;
		for (idx_t i = 0; i < 2; i++) {
			columns.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[slot]));
		}
		auto projection = make_uniq<LogicalProjection>(TableIndex(2), std::move(columns));
		projection->children.push_back(
		    make_uniq<LogicalEmptyResult>(vector<LogicalType>(width, LogicalType::INTEGER), std::move(bindings)));
		projection->ResolveOperatorTypes();
		const auto root = memo.InsertLogicalPlan(std::move(projection));
		const auto source = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		auto templates = CollectTemplatesForTest(provider, source, budget);
		REQUIRE(templates.complete);
		REQUIRE(templates.expressions.size() == 1);
		auto &entry = templates.expressions.front();
		auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
		REQUIRE(physical);
		OptimizationContextKey key;
		key.group = root;
		key.required.columns = provider.GetOutputColumns(root, budget);
		key.required.order.keys = {{1, OrderType::ASCENDING, OrderByNullType::NULLS_FIRST, ""}};
		const auto before = budget.GetConsumedWork(SearchWork::GENERATE);
		auto candidate = PrepareAcrossStops(provider, physical->expression, key.required, budget, allowance);
		auto request = candidate.RequestChild(statistics, 0, key, {});
		REQUIRE(request.required.columns.size() == width);
		REQUIRE(request.required.order.keys.size() == 1);
		CHECK(request.required.order.keys.front().slot == slot);
		return budget.GetConsumedWork(SearchWork::GENERATE) - before;
	};
	const auto first = prepare(0, 10000);
	const auto last = prepare(width - 1, 10000);
	CHECK(first + width - 1 == last);
	for (idx_t allowance : {1, 7}) {
		CHECK(prepare(0, allowance) == first);
		CHECK(prepare(width - 1, allowance) == last);
	}
	con.Rollback();
}

TEST_CASE("CBO filter pricing accounts for string conversions before selection",
          "[cbo][cbo_native_physical][cbo_filter_string_work]") {
	const auto prune = GENERATE(false, true);
	const auto push_filter = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE strings(a VARCHAR, b VARCHAR); "
	                          "INSERT INTO strings VALUES ('AbC', repeat('ä',40)),('xyz',NULL)"));
	con.BeginTransaction();
	auto price = [&](const string &column) {
		optional<double> cpu;
		const auto sql = "SELECT a FROM strings WHERE right(lower(" + column + "),1) < 'x'";
		CheckSelectedCostResume(
		    con, sql, prune, {}, 0,
		    [&](const CostInput &input) {
			    if (cpu) {
				    CHECK(*cpu == input.extra_cpu_work);
			    }
			    cpu = input.extra_cpu_work;
			    CHECK(input.projection_memory_bytes.has_value());
		    },
		    push_filter ? CostOperation::SCAN : CostOperation::FILTER, push_filter);
		REQUIRE(cpu);
		return *cpu;
	};
	const auto narrow = price("a");
	const auto wide = price("b");
	CHECK(wide - narrow == 2.0 * (80 - 3) / sizeof(uint64_t));
	con.Rollback();
}

TEST_CASE("CBO aggregate string scans retain input slots across pricing stops",
          "[cbo][cbo_native_physical][cbo_cost_input_prefix]") {
	const auto prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE strings(a VARCHAR, b VARCHAR); "
	                          "INSERT INTO strings VALUES ('AbC', repeat('ä',40)),('xyz',NULL)"));
	con.BeginTransaction();
	auto price = [&](const string &column) {
		optional<double> cpu;
		const auto sql =
		    "SELECT count(lower(" + column + ")),min(lower(" + column + ")) FROM (SELECT a,b FROM strings) t";
		CheckSelectedCostResume(con, sql, prune, {}, 0, [&](const CostInput &input) {
			if (cpu) {
				CHECK(*cpu == input.extra_cpu_work);
			}
			cpu = input.extra_cpu_work;
		});
		REQUIRE(cpu);
		return *cpu;
	};
	// Both aggregates consume the same conversion, so each row pays for one scan of the chosen column.
	const auto short_input = price("a");
	const auto long_input = price("b");
	CHECK(long_input - short_input == 2.0 * (80 - 3) / sizeof(uint64_t));
	CheckSelectedCostResume(con, "SELECT count(lower(b)),min(lower(b)),max(upper(a)) FROM strings", prune, {});
	CheckSelectedCostResume(con,
	                        "SELECT lower(a),count(upper(b)) FILTER (WHERE lower(a)='xyz') FROM strings "
	                        "GROUP BY lower(a)",
	                        prune, {});
	con.Rollback();
}

TEST_CASE("CBO selected string projection costs resume through the entire search",
          "[cbo][cbo_native_physical][cbo_string_finalize]") {
	const auto prune = GENERATE(false, true);
	CAPTURE(prune);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE strings(a VARCHAR, b VARCHAR); "
	                          "INSERT INTO strings VALUES ('AbC',repeat('ä',40)),('xy',NULL)"));
	con.BeginTransaction();
	string sql = "SELECT lower(a), upper(b)";
	for (idx_t i = 1; i < 24; i++) {
		sql += ", lower(a), upper(b)";
	}
	CheckSelectedCostResume(con, sql + " FROM strings", prune, {});
	con.Rollback();
}

TEST_CASE("CBO physical filter preparation resumes scalar and statistics walks",
          "[cbo][cbo_native_physical][cbo_prepare_resume]") {
	const auto warm_scalar = GENERATE(false, true);
	const auto allowance = GENERATE(idx_t(1), idx_t(32));
	CAPTURE(warm_scalar, allowance);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE wide_predicate(k INTEGER, v INTEGER)"));
	con.BeginTransaction();
	string sql = "SELECT k,v FROM wide_predicate WHERE v<200";
	for (idx_t i = 0; i < 128; i++) {
		sql += " AND k<>" + to_string(i);
	}
	Memo memo;
	auto root = BindCandidateQuery(con, memo, sql);
	auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	auto expression = memo.GetRepresentativeExpressionId(group);
	auto &snapshot = memo.GetOperatorSnapshot(expression);
	REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_FILTER);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto templates = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(templates.complete);
	REQUIRE_FALSE(templates.expressions.empty());
	auto &entry = templates.expressions.front();
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	if (warm_scalar) {
		snapshot.GetScalarProperties([]() {});
	}
	const idx_t max_stops = allowance == 1 ? 4096 : 128;
	idx_t stops = 0;
	RequestCursor preparation;
	SearchCandidateBatch result;
	for (; stops < max_stops; stops++) {
		SearchBudget::WorkScope slice(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		result = provider.PrepareCandidate(physical->expression, required, {}, budget, preparation);
		if (result.complete) {
			break;
		}
		REQUIRE(slice.IsSearchStopped());
		REQUIRE(result.candidates.empty());
	}
	REQUIRE(stops < max_stops);
	CHECK(stops > 1);
	REQUIRE(result.candidates.size() == 1);
	auto &candidate = result.candidates.front();
	CHECK(candidate.physical_expression == physical->expression);
	auto &scalar = snapshot.GetScalarProperties([]() { FAIL("Lost frozen scalar properties"); });
	auto expected = NativeScalarProperties::Derive(snapshot.GetOperator(), []() {});
	CHECK(scalar.node_count == expected.node_count);
	CHECK(scalar.can_push_order == expected.can_push_order);
	CHECK(scalar.has_expression_barrier == expected.has_expression_barrier);
	auto deps = snapshot.GetChildStatisticsColumns([]() { FAIL("Lost child dependencies"); });
	REQUIRE(deps->local.size() == 1);
	REQUIRE(deps->local[0].size() == 2);
	CHECK(deps->local[0][0].slot != deps->local[0][1].slot);
	REQUIRE(deps->forwarded.size() == 2);
	for (idx_t i = 0; i < 2; i++) {
		REQUIRE(deps->forwarded[i].size() == 1);
		CHECK(deps->forwarded[i][0].second.slot == i);
	}
	con.Rollback();
}

TEST_CASE("CBO positional statistics resume inside each output slot",
          "[cbo][cbo_native_physical][cbo_prepare_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT 1,2,3 UNION ALL SELECT 4,5,6");
	auto &snapshot = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(root));
	REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_UNION);
	shared_ptr<const NativeChildStatisticsColumns> result;
	idx_t steps = 0;
	for (idx_t i = 0; i < 32 && !result; i++) {
		try {
			result = snapshot.GetChildStatisticsColumns([&]() {
				if (steps != i) {
					throw NativeCandidateBudgetExhausted();
				}
				steps++;
			});
		} catch (const NativeCandidateBudgetExhausted &) {
			REQUIRE_FALSE(result);
		}
	}
	REQUIRE(result);
	CHECK(steps == 15);
	REQUIRE(result->forwarded.size() == 3);
	for (idx_t i = 0; i < 3; i++) {
		REQUIRE(result->forwarded[i].size() == 2);
		for (idx_t j = 0; j < 2; j++) {
			CHECK(result->forwarded[i][j].first == j);
			CHECK(result->forwarded[i][j].second.slot == i);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO physical requests reuse native child statistics dependencies",
          "[cbo][cbo_physical_statistics_dependencies]") {
	const bool alias = GENERATE(false, true);
	CAPTURE(alias);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE stats_left(k INTEGER, a INTEGER, b INTEGER, c INTEGER); "
	                          "CREATE TABLE stats_right(k INTEGER, a INTEGER, b INTEGER, c INTEGER);"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT * FROM stats_left l JOIN stats_right r ON l.k = r.k");
	auto group = FindCandidateJoin(memo);
	auto expression = memo.GetRepresentativeExpressionId(group);
	const vector<idx_t> mapping {1, 0, 2, 3, 4, 5, 7, 6};
	if (alias) {
		const auto &snapshot = memo.GetOperatorSnapshot(expression);
		auto reordered = snapshot.CopyOperatorWithoutChildren();
		auto &join = reordered->Cast<LogicalComparisonJoin>();
		join.left_projection_map = {ProjectionIndex(1), ProjectionIndex(0), ProjectionIndex(2), ProjectionIndex(3)};
		join.right_projection_map = {ProjectionIndex(0), ProjectionIndex(1), ProjectionIndex(3), ProjectionIndex(2)};
		for (idx_t child = 0; child < 2; child++) {
			reordered->children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[child],
			                                                            snapshot.GetChildOutputBindings()[child]));
		}
		reordered->ResolveOperatorTypes();
		auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(reordered));
		auto target = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(expression)).group;
		memo.MergeGroups(target, group, mapping);
		REQUIRE(memo.ResolveGroup(group) == target);
		group = target;
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto templates = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(templates.complete);
	REQUIRE_FALSE(templates.expressions.empty());
	auto &entry = templates.expressions.front();
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);
	OptimizationContextKey key;
	key.group = group;
	key.required.columns = provider.GetOutputColumns(group, budget);
	REQUIRE(key.required.columns.size() == 8);
	const auto &columns = key.required.columns;
	idx_t visited = 0;
	REQUIRE_THROWS_WITH(memo.GetOperatorSnapshot(expression).GetChildStatisticsColumns([&]() {
		if (++visited == 2) {
			throw InvalidInputException("Stop building child statistics dependencies");
		}
	}),
	                    Catch::Contains("Stop building child statistics dependencies"));
	auto prepare = [&]() {
		auto batch = provider.PrepareCandidate(physical->expression, key.required, key.environment, budget);
		REQUIRE(batch.complete);
		REQUIRE(batch.candidates.size() == 1);
		return std::move(batch.candidates.front());
	};
	const auto cold_start = budget.GetConsumedWork(SearchWork::GENERATE);
	auto first = prepare();
	const auto warm_start = budget.GetConsumedWork(SearchWork::GENERATE);
	auto second = prepare();
	const auto warm_work = budget.GetConsumedWork(SearchWork::GENERATE) - warm_start;
	CHECK(warm_work + 21 <= warm_start - cold_start);
	if (!alias) {
		CHECK(warm_work <= 37);
	}
	key.inputs.relational.statistics_columns = {columns[alias ? mapping[1] : 1]};
	auto left = first.RequestChild(statistics, 0, key, {});
	auto right = first.RequestChild(statistics, 1, key, {});
	REQUIRE(left.inputs);
	REQUIRE(right.inputs);
	CHECK(left.inputs->relational.statistics_columns == vector<PropertyColumn> {columns[0], columns[1]});
	CHECK(right.inputs->relational.statistics_columns == vector<PropertyColumn> {columns[0]});
	if (alias) {
		RequestCursor preparation;
		SearchCandidateBatch resumed;
		for (idx_t i = 0; i < 32; i++) {
			SearchBudget::WorkScope slice(budget, 24, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			resumed =
			    provider.PrepareCandidate(physical->expression, key.required, key.environment, budget, preparation);
			if (resumed.complete) {
				REQUIRE(i > 0);
				break;
			}
			REQUIRE(slice.IsSearchStopped());
			REQUIRE(resumed.candidates.empty());
		}
		REQUIRE(resumed.complete);
		REQUIRE(resumed.candidates.size() == 1);
		second = std::move(resumed.candidates.front());
	}
	key.inputs.relational.statistics_columns = {columns[alias ? mapping[6] : 6]};
	left = second.RequestChild(statistics, 0, key, {});
	right = second.RequestChild(statistics, 1, key, {});
	REQUIRE(left.inputs);
	REQUIRE(right.inputs);
	CHECK(left.inputs->relational.statistics_columns == vector<PropertyColumn> {columns[0]});
	CHECK(right.inputs->relational.statistics_columns == vector<PropertyColumn> {columns[0], columns[2]});
	BindCandidateQuery(con, memo, "SELECT 'unrelated'::VARCHAR");
	CHECK_THROWS_WITH(second.RequestChild(statistics, 0, key, {}),
	                  Catch::Contains("Stale or invalid native statistics child request"));
	con.Rollback();
}

TEST_CASE("CBO frozen scalar properties retain binding and evaluation constraints", "[cbo][cbo_scalar_properties]") {
	const idx_t mode = GENERATE(0, 1, 2, 3, 4);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE scalar_input(v VARCHAR)"));
	con.BeginTransaction();
	Memo memo;
	const vector<string> expressions {"v", "v::INTEGER", "random()", "__internal_barrier(v)",
	                                  "length(__internal_barrier(v))"};
	auto root = BindCandidateQuery(con, memo, "SELECT " + expressions[mode] + " FROM scalar_input");
	const auto &snapshot = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(root));
	idx_t visits = 0;
	REQUIRE_THROWS_WITH(snapshot.GetScalarProperties([&]() {
		if (++visits == 2) {
			throw InvalidInputException("Stop deriving scalar properties");
		}
	}),
	                    Catch::Contains("Stop deriving scalar properties"));
	visits = 0;
	const auto &properties = snapshot.GetScalarProperties([&]() { visits++; });
	const vector<idx_t> nodes {1, 2, 1, 2, 3};
	CHECK(properties.node_count == nodes[mode]);
	CHECK(properties.has_expression_barrier == (mode >= 3));
	CHECK(visits == properties.node_count + 1);
	CHECK(properties.supported_bindings);
	CHECK(properties.can_push_order == (mode == 0));
	CHECK(&snapshot.GetScalarProperties([&]() { FAIL("Repeated frozen scalar derivation"); }) == &properties);

	vector<unique_ptr<Expression>> columns;
	const ColumnBinding binding(TableIndex(90), ProjectionIndex(0));
	columns.push_back(make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, binding, 1));
	LogicalProjection correlated(TableIndex(91), std::move(columns));
	CHECK_FALSE(NativeScalarProperties::Derive(correlated, []() {}).supported_bindings);
	con.Rollback();
}

TEST_CASE("CBO scalar properties distinguish projection outputs from nested finalizers",
          "[cbo][cbo_scalar_properties]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE totals(s HUGEINT, n BIGINT)"));
	con.BeginTransaction();
	Memo memo;
	const auto mode = GENERATE(0, 1, 2, 3);
	const vector<string> outputs {"s, n", "n, 1", "n, __internal_integer_avg_finalize(s, n)",
	                              "n, __internal_integer_avg_finalize(s, n) + 1"};
	auto root = BindCandidateQuery(con, memo, "SELECT " + outputs[mode] + " FROM totals");
	const auto &snapshot = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(root));
	const auto &scalar = snapshot.GetScalarProperties([]() {});
	CHECK(scalar.projection_references_only == (mode == 0));
	CHECK(scalar.has_integer_finalize_output == (mode == 2));
	con.Rollback();
}

TEST_CASE("CBO output metadata reads only visit owned output columns", "[cbo][cbo_output_layout]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	string sql = "SELECT ";
	for (idx_t column = 0; column < 64; column++) {
		if (column) {
			sql += ",";
		}
		sql += std::to_string(column) + "::INTEGER";
	}
	auto group = BindCandidateQuery(con, memo, sql);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	for (idx_t read = 0; read < 2; read++) {
		if (read) {
			BindCandidateQuery(con, memo, "SELECT 'unrelated'::VARCHAR");
		}
		auto before = budget.GetMandatoryWorkCount();
		auto columns = provider.GetOutputColumns(group, budget);
		REQUIRE(columns.size() == 64);
		for (idx_t column = 0; column < columns.size(); column++) {
			CHECK(columns[column].slot == column);
			CHECK(columns[column].type == LogicalType::INTEGER);
		}
		CHECK(budget.GetMandatoryWorkCount() - before <= 64);
		CHECK(budget.GetConsumedWork() == 0);
	}
}

TEST_CASE("CBO native requests check only required output slots",
          "[cbo][cbo_output_layout][cbo_request_output_slots]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	const idx_t width = 64;
	const auto collated = LogicalType::VARCHAR_COLLATION("nocase");
	vector<LogicalType> types(width, LogicalType::INTEGER);
	types.back() = collated;
	auto columns = LogicalOperator::GenerateColumnBindings(TableIndex(1), width);
	auto group = memo.InsertLogicalPlan(make_uniq<LogicalEmptyResult>(types, std::move(columns)));
	auto expression = memo.GetRepresentativeExpressionId(group);
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto templates = CollectTemplatesForTest(provider, expression, budget);
	REQUIRE(templates.complete);
	REQUIRE(templates.expressions.size() == 1);
	auto &entry = templates.expressions.front();
	auto physical = memo.InsertPhysicalExpression(std::move(entry.physical), std::move(entry.children));
	REQUIRE(physical);

	RequiredProperties narrow;
	narrow.columns = {{width - 1, collated}};
	auto reject = [&](const RequiredProperties &required) {
		SearchBudget::WorkScope limit(budget, 2, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		const auto before = budget.GetConsumedWork(SearchWork::GENERATE);
		auto batch = provider.PrepareCandidate(physical->expression, required, {}, budget);
		CHECK(batch.complete);
		CHECK(batch.candidates.empty());
		CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - before <= 1);
	};
	auto missing = narrow;
	missing.columns[0].slot = width;
	reject(missing);
	auto wrong_type = narrow;
	wrong_type.columns[0].type = LogicalType::INTEGER;
	reject(wrong_type);
	auto wrong_collation = narrow;
	wrong_collation.columns[0].type = LogicalType::VARCHAR;
	reject(wrong_collation);
	auto distribution = narrow;
	distribution.distribution.type = DistributionType::REPLICATED;
	distribution.distribution.placements = {0};
	reject(distribution);

	auto prepare = [&](const RequiredProperties &required) {
		const auto before = budget.GetConsumedWork(SearchWork::GENERATE);
		auto batch = provider.PrepareCandidate(physical->expression, required, {}, budget);
		REQUIRE(batch.complete);
		REQUIRE(batch.candidates.size() == 1);
		auto output = batch.candidates.front().properties->Derive(required, {}).columns;
		CHECK(output.size() == width);
		CHECK(output.back() == narrow.columns[0]);
		return budget.GetConsumedWork(SearchWork::GENERATE) - before;
	};
	RequiredProperties full;
	full.columns = provider.GetOutputColumns(group, budget);
	prepare(full);
	const auto wide_work = prepare(full);
	const auto narrow_work = prepare(narrow);
	CHECK(narrow_work + width - 1 <= wide_work);
	con.Rollback();
}

TEST_CASE("CBO bag candidates include mandatory Window grouping materialization", "[cbo][cbo_bag_window_cost]") {
	const auto intersect = GENERATE(false, true);
	const auto variable = GENERATE(false, true);
	const auto rows = GENERATE(idx_t(0), idx_t(2 * STANDARD_VECTOR_SIZE + 1));
	DuckDB db(nullptr);
	Connection con(db);
	const auto payload = variable ? string("repeat('x',32)") : string("i::BIGINT");
	for (auto &table : {string("cp_bag_left"), string("cp_bag_right")}) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + table + " AS SELECT i::INTEGER k," + payload + " s FROM range(" +
		                          std::to_string(rows) + ") t(i)"));
	}
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo,
	                                "SELECT * FROM cp_bag_left " + string(intersect ? "INTERSECT" : "EXCEPT") +
	                                    " ALL SELECT * FROM cp_bag_right");
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto batch = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
	REQUIRE(batch.complete);
	REQUIRE(batch.candidates.size() == 1);
	auto &candidate = batch.candidates[0];
	REQUIRE(provider.GetParameters(candidate).implementation ==
	        (intersect ? NativePhysicalImplementation::INTERSECT_ALL : NativePhysicalImplementation::EXCEPT_ALL));
	REQUIRE(candidate.cost.inputs.size() == 2);
	auto &snapshot = memo.GetOperatorSnapshot(candidate.expression);
	double grouping_writes = 0;
	for (idx_t child = 0; child < 2; child++) {
		REQUIRE(candidate.cost.inputs[child].local_rows == double(rows));
		auto &types = snapshot.GetChildOutputTypes()[child];
		vector<unique_ptr<Expression>> partitions;
		for (idx_t column = 0; column < types.size(); column++) {
			partitions.push_back(make_uniq<BoundReferenceExpression>(types[column], column));
		}
		HashedSort sort(*con.context, partitions, {}, types, {}, rows);
		REQUIRE(sort.can_bypass_single_key_sort);
		auto grouping_types = sort.payload_types;
		grouping_types.push_back(LogicalType::HASH);
		TupleDataLayout layout;
		layout.Initialize(std::move(grouping_types), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		grouping_writes += double(rows) * double(layout.GetRowWidth());
	}
	CostEstimate child;
	child.total = 23;
	child.cpu_work = 17;
	child.read_bytes = 4096;
	child.write_bytes = 8192;
	child.peak_memory_bytes = 128;
	NativeCostModel model;
	auto cost = model.Estimate(candidate.cost, {}, {child, child});
	REQUIRE(cost.feasible);
	REQUIRE(cost.child_cost == 2 * child.total);
	INFO("intersect=" << intersect << ", variable=" << variable << ", rows=" << rows);
	INFO("native grouping writes=" << grouping_writes << ", own writes=" << cost.write_bytes - 2 * child.write_bytes);
	CHECK(cost.write_bytes - 2 * child.write_bytes >= grouping_writes);
	REQUIRE(model.GetLowerBound(candidate.cost, {}).total <= cost.total);
	con.Rollback();
}

TEST_CASE("CBO bag sorting proxy uses native SORT layout work units", "[cbo][cbo_bag_window_sort_cost]") {
	const auto intersect = GENERATE(false, true);
	const auto variable = GENERATE(false, true);
	const auto rows = GENERATE(idx_t(0), idx_t(2 * STANDARD_VECTOR_SIZE + 1));
	DuckDB db(nullptr);
	Connection con(db);
	const auto payload = variable ? string("repeat('x',32)") : string("i::BIGINT");
	for (auto &table : {string("cp_bag_left"), string("cp_bag_right")}) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + table + " AS SELECT i::INTEGER k," + payload + " s FROM range(" +
		                          std::to_string(rows) + ") t(i)"));
	}
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo,
	                                "SELECT * FROM cp_bag_left " + string(intersect ? "INTERSECT" : "EXCEPT") +
	                                    " ALL SELECT * FROM cp_bag_right");
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto batch = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
	REQUIRE(batch.complete);
	REQUIRE(batch.candidates.size() == 1);
	auto &candidate = batch.candidates[0];
	REQUIRE(provider.GetParameters(candidate).implementation ==
	        (intersect ? NativePhysicalImplementation::INTERSECT_ALL : NativePhysicalImplementation::EXCEPT_ALL));
	REQUIRE(candidate.cost.inputs.size() == 2);
	auto &snapshot = memo.GetOperatorSnapshot(candidate.expression);
	double native_sort_cpu = 0;
	NativeCostModel model;
	for (idx_t child = 0; child < 2; child++) {
		REQUIRE(candidate.cost.inputs[child].local_rows == double(rows));
		auto &types = snapshot.GetChildOutputTypes()[child];
		vector<unique_ptr<Expression>> partitions;
		for (idx_t column = 0; column < types.size(); column++) {
			partitions.push_back(make_uniq<BoundReferenceExpression>(types[column], column));
		}
		HashedSort sort(*con.context, partitions, {}, types, {}, rows);
		REQUIRE(sort.can_bypass_single_key_sort);
		auto grouping_types = sort.payload_types;
		grouping_types.push_back(LogicalType::HASH);
		TupleDataLayout layout;
		layout.Initialize(std::move(grouping_types), TupleDataValidityType::CAN_HAVE_NULL_VALUES);
		CostInput sorted;
		sorted.operation = CostOperation::SORT;
		sorted.inputs = {candidate.cost.inputs[child]};
		sorted.output = candidate.cost.inputs[child];
		sorted.sort_key_bytes = double(sort.sort->GetKeyLayout().GetRowWidth());
		sorted.sort_payload_bytes = double(sort.sort->GetPayloadLayout().GetRowWidth());
		sorted.variable_state =
		    !sort.sort->GetKeyLayout().AllConstant() || !sort.sort->GetPayloadLayout().AllConstant();
		REQUIRE(sorted.sort_key_bytes > double(sizeof(uint64_t)));
		REQUIRE(candidate.cost.window_inputs.size() == 2);
		CHECK(candidate.cost.window_inputs[child].sort_key_bytes == sorted.sort_key_bytes);
		CHECK(candidate.cost.window_inputs[child].sort_payload_bytes == sorted.sort_payload_bytes);
		CHECK(candidate.cost.window_inputs[child].variable_sort_width == sorted.variable_state);
		auto native_sort = model.Estimate(sorted, {}, {CostEstimate()});
		REQUIRE(native_sort.feasible);
		native_sort_cpu += native_sort.cpu_work;
		// Grouping materialization precedes the existing coarse sorting proxy.
		native_sort_cpu += 2 * double(rows) * std::ceil(double(layout.GetRowWidth()) / double(sizeof(uint64_t)));
	}
	CostEstimate child;
	child.total = 23;
	child.cpu_work = 17;
	child.read_bytes = 4096;
	child.write_bytes = 8192;
	child.peak_memory_bytes = 128;
	auto cost = model.Estimate(candidate.cost, {}, {child, child});
	REQUIRE(cost.feasible);
	REQUIRE(cost.child_cost == 2 * child.total);
	INFO("intersect=" << intersect << ", variable=" << variable << ", rows=" << rows);
	INFO("native SORT proxy plus grouping work=" << native_sort_cpu
	                                             << ", own CPU=" << cost.cpu_work - 2 * child.cpu_work);
	CHECK(cost.cpu_work - 2 * child.cpu_work >= native_sort_cpu);
	REQUIRE(model.GetLowerBound(candidate.cost, {}).total <= cost.total);
	con.Rollback();
}

TEST_CASE("CBO omitted native projections have no execution cost", "[cbo][cbo_projection_omission]") {
	const auto shape = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	const auto aliased = GENERATE(false, true);
	const auto limited = GENERATE(false, true);
	const auto quota = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(shape, aliased, limited, quota);
	DuckDB db(nullptr);
	Connection con(db);
	const bool string_projection = shape == 5;
	if (string_projection) {
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_omission(a INTEGER,b VARCHAR); "
		                          "INSERT INTO cp_omission VALUES (1,'FOO'),(2,'BAR'),(NULL,'BAZ')"));
	} else {
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_omission(a INTEGER,b INTEGER); "
		                          "INSERT INTO cp_omission VALUES (1,10),(2,20),(NULL,30)"));
	}
	const vector<string> outputs {"a,b", "b,a", "a,a", "42,b", "a+1,b", "a,lower(b)"};
	const string sql =
	    "SELECT " + outputs[shape] + " FROM (SELECT a,b FROM cp_omission" + (limited ? " LIMIT 3" : "") + ") q";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	optional_ptr<PhysicalOperator> fixed;
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		if (aliased) {
			auto input = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
			if (limited) {
				auto limit = memo.GetRepresentativeExpressionId(input);
				REQUIRE(memo.GetOperatorSnapshot(limit).GetOperator().type == LogicalOperatorType::LOGICAL_LIMIT);
				input = memo.GetChildGroups(limit)[0];
			}
			ReverseCandidateProjection(memo, input);
		}
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, false);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto chosen = aliased ? engine.CreateIncumbent(root, required) : engine.Optimize(root, required).best;
		REQUIRE(chosen);
		REQUIRE(chosen->children.size() == 1);
		if (string_projection) {
			REQUIRE(chosen->input.projection_memory_bytes);
			CHECK(*chosen->input.projection_memory_bytes == double(sizeof(string_t) * STANDARD_VECTOR_SIZE));
		}
		auto artifact =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen, provider, budget, *planner.binder);
		auto physical = SealAndTranslate(*con.context, std::move(artifact));
		idx_t projections = 0;
		vector<reference<const PhysicalOperator>> nodes {physical->Root()};
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			projections += node.type == PhysicalOperatorType::PROJECTION;
			for (auto &child : node.children) {
				nodes.push_back(child.get());
			}
		}
		const bool omitted = (!aliased && shape == 0) || (aliased && shape == 1);
		REQUIRE(projections == idx_t(aliased) + idx_t(!omitted));
		const auto &child = *chosen->children[0];
		if (!omitted) {
			CHECK(chosen->cost.cpu_work > child.cost.cpu_work);
		} else {
			CHECK(chosen->input.operation == CostOperation::PASS_THROUGH);
			CHECK(chosen->input.extra_cpu_work == 0);
			CHECK(chosen->cost.cpu_work == child.cost.cpu_work);
			CHECK(chosen->cost.read_bytes == child.cost.read_bytes);
		}
		NativeCostModel model;
		CHECK(model.GetLowerBound(chosen->input, {}).total <= chosen->cost.total);
		if (!quota) {
			CHECK(budget.GetConsumedWork() == 0);
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.properties.always_require_rebind = false;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->GetTypes() == expected->GetTypes());
		REQUIRE(actual->Collection().Count() == 3);
		for (idx_t row = 0; row < 3; row++) {
			for (idx_t column = 0; column < 2; column++) {
				CHECK(Value::NotDistinctFrom(actual->Collection().GetValue(column, row),
				                             expected->Collection().GetValue(column, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
}

namespace {
class ProjectionLayoutCopyObserver : public FunctionData {
public:
	explicit ProjectionLayoutCopyObserver(idx_t &copies) : copies(copies) {
	}

	unique_ptr<FunctionData> Copy() const override {
		copies++;
		return make_uniq<ProjectionLayoutCopyObserver>(copies);
	}
	bool Equals(const FunctionData &other) const override {
		return &other.Cast<ProjectionLayoutCopyObserver>().copies == &copies;
	}

private:
	idx_t &copies;
};

class ProjectionLayoutCandidates : public PhysicalSearchSession {
public:
	ProjectionLayoutCandidates(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                           GroupId target, const idx_t &copies)
	    : PhysicalSearchSession(context, memo, statistics), target(target), copies(copies) {
	}

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		auto candidates = PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous);
		if (group == target) {
			for (auto &candidate : candidates) {
				auto finalize = std::move(candidate.pricing);
				candidate.pricing = cbo::MakeFixturePrice(
				    [this, finalize](const CostContext &owner, SearchBudget &budget, bool initial) {
					    auto before = copies;
					    const auto before_work = budget.GetMandatoryWorkCount();
					    auto result = finalize.Evaluate(owner, budget, initial);
					    finalization_copies += copies - before;
					    finalization_work += budget.GetMandatoryWorkCount() - before_work;
					    auto first = budget.GetMandatoryWorkCount();
					    auto repeated = finalize.Evaluate(owner, budget, initial);
					    REQUIRE(repeated);
					    CHECK(repeated->cost.operation == CostOperation::PASS_THROUGH);
					    repeat_work += budget.GetMandatoryWorkCount() - first;
					    finalizations++;
					    return result;
				    });
			}
		}
		return candidates;
	}

	idx_t finalizations = 0;
	idx_t finalization_copies = 0;
	idx_t finalization_work = 0;
	idx_t repeat_work = 0;

private:
	GroupId target;
	const idx_t &copies;
};
} // namespace

TEST_CASE("CBO selected projection layout does not copy child scalar state", "[cbo][cbo_projection_omission]") {
	const auto columns = GENERATE(idx_t(1), idx_t(64));
	CAPTURE(columns);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_layout(k INTEGER); INSERT INTO cp_layout VALUES (1),(2),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	string sql = "SELECT * FROM (SELECT k+1 AS a";
	for (idx_t i = 1; i < columns; i++) {
		sql += ", k AS c" + to_string(i);
	}
	parser.ParseQuery(sql + " FROM cp_layout) q");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto &child = *planner.plan->children[0];
	REQUIRE(child.type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto &expression = child.expressions[0]->Cast<BoundFunctionExpression>();
	idx_t copies = 0;
	expression.BindInfoMutable() = make_uniq<ProjectionLayoutCopyObserver>(copies);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	ProjectionLayoutCandidates provider(*con.context, memo, statistics, root, copies);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto chosen = engine.CreateIncumbent(root, required);
	REQUIRE(chosen);
	CHECK(chosen->input.operation == CostOperation::PASS_THROUGH);
	REQUIRE(provider.finalizations > 0);
	CHECK(provider.finalization_copies == 0);
	CHECK(provider.finalization_work <= provider.finalizations * (2 * columns + 16));
	CHECK(provider.repeat_work <= provider.finalizations * (columns + 16));
	con.Rollback();
}

TEST_CASE("Native projection omission preserves collation and bound output slots", "[cbo][cbo_projection_omission]") {
	const auto binary = LogicalType::VARCHAR;
	const auto nocase = LogicalType::VARCHAR_COLLATION("nocase");
	vector<unique_ptr<Expression>> expressions;
	expressions.push_back(make_uniq<BoundReferenceExpression>(binary, 0));
	expressions.push_back(make_uniq<BoundReferenceExpression>(nocase, 1));
	LogicalProjection projection(TableIndex(0), std::move(expressions));
	projection.ResolveOperatorTypes();
	CHECK(CanOmitNativeProjection(projection, {binary, nocase}));
	CHECK_FALSE(CanOmitNativeProjection(projection, {binary, binary}));
	CHECK_FALSE(CanOmitNativeProjection(projection, {nocase, binary}));
	CHECK_FALSE(CanOmitNativeProjection(projection, {binary}));
	std::swap(projection.expressions[0], projection.expressions[1]);
	projection.ResolveOperatorTypes();
	CHECK_FALSE(CanOmitNativeProjection(projection, {nocase, binary}));
}

TEST_CASE("CBO projection costs distinguish vector metadata from computed values", "[cbo][cbo_projection_cost]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t rows = 2 * STANDARD_VECTOR_SIZE + 1;
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_projection_cost AS SELECT i::INTEGER a,i::BIGINT b FROM range(" +
	                          std::to_string(rows) + ") t(i)"));
	bool computed = false;
	string expressions = "b,a,42";
	SECTION("references and a constant") {
	}
	SECTION("computed value") {
		computed = true;
		expressions = "a+1,b";
	}
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT " + expressions + " FROM cp_projection_cost");
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto batch = CollectCandidatesForTest(provider, memo, root, required, {}, budget);
	REQUIRE(batch.complete);
	REQUIRE(batch.candidates.size() == 1);
	auto &candidate = batch.candidates[0];
	if (!computed) {
		REQUIRE(memo.GetOperatorSnapshot(candidate.expression).GetOperator().expressions.back()->GetExpressionClass() ==
		        ExpressionClass::BOUND_CONSTANT);
	}
	REQUIRE(provider.GetParameters(candidate).implementation == NativePhysicalImplementation::PROJECTION);
	REQUIRE(candidate.cost.inputs.size() == 1);
	REQUIRE(candidate.cost.inputs[0].local_rows == double(rows));
	CostEstimate child;
	child.total = 123;
	child.cpu_work = 16;
	child.read_bytes = 8192;
	child.peak_memory_bytes = 32;
	NativeCostModel model;
	CostResources resources;
	auto cost = model.Estimate(candidate.cost, resources, {child});
	REQUIRE(cost.feasible);
	REQUIRE(cost.child_cost == child.total);
	REQUIRE(model.GetLowerBound(candidate.cost, resources).total <= cost.total);
	if (computed) {
		REQUIRE(cost.cpu_work - child.cpu_work >= double(rows));
		REQUIRE(cost.read_bytes > child.read_bytes);
	} else {
		REQUIRE(cost.read_bytes == child.read_bytes);
		REQUIRE(cost.cpu_work - child.cpu_work < 64);
		REQUIRE(cost.peak_memory_bytes == child.peak_memory_bytes);
		candidate.cost.inputs[0].width_bytes *= 1024;
		auto wide = model.Estimate(candidate.cost, resources, {child});
		REQUIRE(wide.read_bytes == cost.read_bytes);
		REQUIRE(wide.total == cost.total);
	}
	con.Rollback();
}

TEST_CASE("CBO native candidate legality agrees with fixed construction",
          "[cbo][cbo_physical_candidates][cbo_a53_native_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_left(k INTEGER); CREATE TABLE cp_right(k INTEGER)"));
	con.BeginTransaction();
	struct JoinCase {
		string condition;
		bool hash;
		bool merge;
		bool ie;
	};
	const vector<JoinCase> cases {{"a.k = b.k", true, false, false},
	                              {"a.k < b.k", false, true, false},
	                              {"a.k <> b.k", false, false, false},
	                              {"a.k <= b.k AND a.k >= b.k", false, true, true},
	                              {"a.k <= b.k AND a.k >= b.k AND a.k = b.k", true, false, true}};
	for (auto &entry : cases) {
		CAPTURE(entry.condition);
		Memo memo;
		BindCandidateQuery(con, memo, "SELECT * FROM cp_left a JOIN cp_right b ON " + entry.condition);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		auto group = FindCandidateJoin(memo);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto candidates = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
		REQUIRE(candidates.complete);
		REQUIRE(candidates.candidates.size() == 1 + idx_t(entry.hash) + idx_t(entry.merge) + idx_t(entry.ie));
		bool hash = false;
		bool merge = false;
		bool ie = false;
		bool nested = false;
		for (auto &candidate : candidates.candidates) {
			REQUIRE(candidate.executable);
			const auto &recipe = provider.GetParameters(candidate);
			hash = hash || recipe.implementation == NativePhysicalImplementation::HASH_JOIN;
			merge = merge || recipe.implementation == NativePhysicalImplementation::PIECEWISE_MERGE_JOIN;
			ie = ie || recipe.implementation == NativePhysicalImplementation::IE_JOIN;
			nested = nested || recipe.implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN;
			REQUIRE(recipe.expression == candidate.expression);
			REQUIRE(candidate.children.size() == 2);
			REQUIRE(candidate.cost.build_child == 1);
			auto expected_order = recipe.implementation != NativePhysicalImplementation::NESTED_LOOP_JOIN
			                          ? vector<idx_t> {1, 0}
			                          : vector<idx_t> {0, 1};
			if (recipe.implementation == NativePhysicalImplementation::HASH_JOIN ||
			    recipe.implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN) {
				REQUIRE(candidate.op);
				REQUIRE(candidate.op->Role(0) == cbo::InputRole::PROBE);
				REQUIRE(candidate.op->Role(1) == cbo::InputRole::BUILD);
				REQUIRE_THROWS(candidate.op->Role(2));
				REQUIRE(candidate.op->ChildOptimizationOrder() == expected_order);
				REQUIRE(candidate.op->CostModel());
				CHECK(candidate.op->Sources() == (recipe.implementation == NativePhysicalImplementation::HASH_JOIN
				                                      ? cbo::SourceBehavior::MULTIPLE
				                                      : cbo::SourceBehavior::PROBE));
				RequiredProperties parent;
				parent.single_source = true;
				RequiredProperties probe;
				RequiredProperties build;
				candidate.op->RequireInput(0, parent, probe);
				candidate.op->RequireInput(1, parent, build);
				CHECK(probe.single_source == (recipe.implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN));
				CHECK_FALSE(build.single_source);
			}
			CHECK(candidate.GetChildOptimizationOrder() == expected_order);
			auto properties = candidate.properties->Derive(required, {});
			REQUIRE(properties.Satisfies(required, LocalTopology()));
			REQUIRE(properties.order.keys.empty());
			for (idx_t child = 0; child < 2; child++) {
				auto request = candidate.RequestChild(statistics, child, OptimizationContextKey {GroupId(), required},
				                                      vector<shared_ptr<const CostContext>>(candidate.children.size()));
				REQUIRE(request.required.columns.size() == 1);
				REQUIRE(request.required.order.keys.empty());
			}
		}
		REQUIRE(hash == entry.hash);
		REQUIRE(ie == entry.ie);
		REQUIRE(merge == entry.merge);
		REQUIRE(nested);
	}
	con.Rollback();
}

namespace {
class NativeJoinOrderProvider : public PhysicalSearchSession {
public:
	NativeJoinOrderProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics)
	    : PhysicalSearchSession(context, memo, statistics) {
	}

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		return Observe(PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous), true);
	}

	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		auto batch = PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
		batch.candidates = Observe(std::move(batch.candidates), false);
		return batch;
	}

	idx_t seed_hash = 0;
	idx_t optional_hash = 0;
	idx_t optional_nested = 0;

private:
	vector<SearchCandidate> Observe(vector<SearchCandidate> candidates, bool initial) {
		for (auto &candidate : candidates) {
			auto kind = GetParameters(candidate).implementation;
			if (kind != NativePhysicalImplementation::HASH_JOIN &&
			    kind != NativePhysicalImplementation::NESTED_LOOP_JOIN) {
				continue;
			}
			auto request = std::move(candidate.inputs);
			candidate.inputs = cbo::MakeFixtureInputs([this, request, initial, kind, groups = candidate.children](
			                                              idx_t child, const OptimizationContextKey &key,
			                                              const vector<shared_ptr<const CostContext>> &selected) {
				REQUIRE(selected.size() == 2);
				REQUIRE(child < 2);
				REQUIRE_FALSE(selected[child]);
				const idx_t first = kind == NativePhysicalImplementation::HASH_JOIN ? 1 : 0;
				if (child == first) {
					REQUIRE_FALSE(selected[1 - child]);
				} else {
					REQUIRE(selected[first]);
					CHECK(selected[first]->key->group == groups[first]);
					REQUIRE(selected[first]->statistics);
					REQUIRE(selected[first]->baseline_statistics);
				}
				if (kind == NativePhysicalImplementation::HASH_JOIN) {
					(initial ? seed_hash : optional_hash)++;
				} else if (!initial) {
					optional_nested++;
				}
				return request->Request(child, key, selected);
			});
		}
		return candidates;
	}
};
} // namespace

TEST_CASE("CBO native Join requests use build-first optimization and physical child slots",
          "[cbo][cbo_physical_candidates][cbo_a53_native_order]") {
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	const auto pruning = GENERATE(false, true);
	CAPTURE(limit, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_order_left(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cp_order_left VALUES (1,'left-a'),(1,'left-b'),(2,'left-c'); "
	                          "CREATE TABLE cp_order_right(k INTEGER,v VARCHAR); "
	                          "INSERT INTO cp_order_right VALUES (1,'right-a'),(NULL,'right-null')"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT * FROM cp_order_left l JOIN cp_order_right r ON l.k=r.k");
	auto root = FindCandidateJoin(memo);
	auto children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativeJoinOrderProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.best->IsExecutable());
	REQUIRE(result.best->children.size() == 2);
	CHECK(result.best->children[0]->key->group == children[0]);
	CHECK(result.best->children[1]->key->group == children[1]);
	CHECK(provider.seed_hash > 0);
	CHECK((provider.optional_hash > 0) == (limit > 0));
	CHECK((provider.optional_nested > 0) == (limit > 0));
	CHECK(budget.GetConsumedWork() <= limit);
	con.Rollback();
}

TEST_CASE("CBO native seed is registered before optional quota and survives zero budget",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_seed(k INTEGER); INSERT INTO cp_seed VALUES(1),(2)"));
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT k FROM cp_seed WHERE k>0 ORDER BY k DESC NULLS FIRST LIMIT 1");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto seed = engine.CreateIncumbent(group, required);
	REQUIRE(seed);
	REQUIRE(seed->cost.feasible);
	REQUIRE(budget.GetConsumedWork() == 0);
	REQUIRE(provider.GetParameters(*seed).implementation == NativePhysicalImplementation::STREAMING_LIMIT);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
	REQUIRE(result.best);
	REQUIRE(result.best->cost.total == seed->cost.total);
	con.Rollback();
}

TEST_CASE("CBO native sort recipes enforce order without claiming rewind or remote execution",
          "[cbo][cbo_physical_candidates][cbo_a54_enforcer_exit]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const auto quota = GENERATE(0, 100000);
	Memo memo;
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 42 x");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto group = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, quota);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.best);
	REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
	REQUIRE(result.best->enforcer);
	const auto &recipe = provider.GetParameters(*result.best);
	REQUIRE(recipe.enforced_order == required.order);
	REQUIRE(recipe.implementation == NativePhysicalImplementation::ORDER);
	REQUIRE_FALSE(result.best->properties.rewindability.replay);
	REQUIRE(result.best->children.size() == 1);
	REQUIRE(result.best->children[0]->key->required.order.keys.empty());
	SearchEnvironment remote;
	remote.topology.hosts = 2;
	REQUIRE_FALSE(FirstSeedForTest(provider, group, required, remote, budget));
	for (idx_t kind = 0; kind < 3; kind++) {
		auto rewind = required;
		rewind.rewindability.rescan = kind == 0;
		rewind.rewindability.replay = kind == 1;
		rewind.rewindability.mark_restore = kind == 2;
		REQUIRE_FALSE(FirstSeedForTest(provider, group, rewind, {}, budget));
	}
	auto missing = required;
	missing.order.keys[0].slot = required.columns.size();
	REQUIRE_FALSE(FirstSeedForTest(provider, group, missing, {}, budget));
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, group, *result.best, provider, budget, *planner.binder);
	auto physical = SealAndTranslate(*con.context, std::move(artifact));
	REQUIRE(result.best->properties.native_source_order ==
	        PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()));
	REQUIRE(result.best->properties.native_source_batch_index == physical->Root().AllSourcesSupportBatchIndex());
	REQUIRE(result.best->properties.native_single_source == (physical->Root().GetSources().size() == 1));
	con.Rollback();
}

TEST_CASE("CBO sort cost responds to packed key width", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sort_width AS SELECT i FROM range(1000) t(i)"));
	con.BeginTransaction();
	for (bool explicit_order : {false, true}) {
		vector<double> cpu_costs;
		for (auto type : {string("SMALLINT"), string("BIGINT")}) {
			CAPTURE(explicit_order, type);
			Memo memo;
			auto group = BindCandidateQuery(con, memo,
			                                "SELECT i::" + type + " k, i::" + type + " id FROM sort_width" +
			                                    (explicit_order ? " ORDER BY k,id" : ""));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(group, budget);
			if (!explicit_order) {
				required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
				                       {1, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
				required.order.scope = PropertyScope::GLOBAL;
			}
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(group, required);
			REQUIRE(result.best);
			REQUIRE(result.best->enforcer == !explicit_order);
			REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
			REQUIRE(result.best->children.size() == 1);
			cpu_costs.push_back(result.best->cost.cpu_work - result.best->children[0]->cost.cpu_work);
		}
		REQUIRE(cpu_costs[0] < cpu_costs[1]);
	}
	con.Rollback();
}

TEST_CASE("CBO empty order preserves the native pass through plan", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT 42 x");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto order = make_uniq<LogicalOrder>(vector<BoundOrderByNode>());
	order->children.push_back(std::move(planner.plan));
	order->ResolveOperatorTypes();
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(order));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto seed = engine.CreateIncumbent(group, required);
	REQUIRE(seed);
	REQUIRE(seed->children.size() == 1);
	REQUIRE(seed->input.operation == CostOperation::PASS_THROUGH);
	const auto caps = provider.GetSourceCapabilities(*seed, budget);
	const auto child_caps = provider.GetSourceCapabilities(*seed->children[0], budget);
	CHECK(caps.source_order == child_caps.source_order);
	CHECK(caps.supports_batch_index == child_caps.supports_batch_index);
	REQUIRE(seed->cost.total == seed->children[0]->cost.total);
	REQUIRE(seed->cost.startup == seed->children[0]->cost.startup);
	REQUIRE(seed->cost.peak_memory_bytes == seed->children[0]->cost.peak_memory_bytes);
	con.Rollback();
}

TEST_CASE("CBO native join cost selection changes with source cardinality", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_one(k INTEGER); INSERT INTO cp_one VALUES(1); "
	                          "CREATE TABLE cp_many(k INTEGER); INSERT INTO cp_many SELECT i FROM range(32) t(i)"));
	con.BeginTransaction();
	for (auto table : {string("cp_one"), string("cp_many")}) {
		Memo memo;
		BindCandidateQuery(con, memo, "SELECT a.k FROM " + table + " a JOIN " + table + " b ON a.k=b.k");
		auto group = FindCandidateJoin(memo);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(group, required);
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		REQUIRE(result.best);
		REQUIRE(provider.GetParameters(*result.best).implementation ==
		        (table == "cp_one" ? NativePhysicalImplementation::NESTED_LOOP_JOIN
		                           : NativePhysicalImplementation::HASH_JOIN));
		REQUIRE(result.best->cost.build_rows == (table == "cp_one" ? 1 : 32));
		REQUIRE(result.best->cost.memory_is_estimate);
	}
	con.Rollback();
}

TEST_CASE("CBO native registration preserves a seed at optional budget boundaries", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	for (idx_t limit = 0; limit <= 80; limit++) {
		CAPTURE(limit);
		SearchBudget budget(*con.context, limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(group, required);
		REQUIRE(result.best);
		REQUIRE(result.best->cost.feasible);
		REQUIRE(budget.GetConsumedWork() <= limit);
		REQUIRE((result.outcome == SearchOutcome::COMPLETED || result.outcome == SearchOutcome::BUDGET_WITH_PLAN));
	}
	con.Rollback();
}

TEST_CASE("CBO native recipe identity is immutable and rejects stale Memo versions", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto seed = FirstSeedForTest(provider, group, required, {}, budget);
	REQUIRE(seed);
	auto next = FirstSeedForTest(provider, group, required, {}, budget);
	REQUIRE(next);
	REQUIRE(seed->implementation == next->implementation);
	const auto &recipe = provider.GetParameters(*seed);
	auto version = provider.GetVersion();
	auto memo_version = memo.GetVersion();
	BindCandidateQuery(con, memo, "SELECT 'another' x");
	REQUIRE(provider.GetVersion() != version);
	REQUIRE_THROWS_WITH(provider.GetParameters(*seed), Catch::Contains("Stale"));
	auto current = FirstSeedForTest(provider, group, required, {}, budget);
	REQUIRE(current);
	REQUIRE(current->implementation != seed->implementation);
	REQUIRE(recipe.expression == current->expression);
	REQUIRE(recipe.memo_version == memo_version);
	con.Rollback();
}

TEST_CASE("CBO native canonical output columns survive typed slot permutations",
          "[cbo][cbo_physical_candidates][cbo_layout_graph]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT 7::INTEGER a,'z'::VARCHAR b");
	auto swapped = BindCandidateQuery(con, memo, "SELECT 'z'::VARCHAR b,7::INTEGER a");
	memo.MergeGroups(root, swapped, {1, 0});
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	REQUIRE(required.columns == vector<PropertyColumn> {{0, LogicalType::INTEGER}, {1, LogicalType::VARCHAR}});
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
	auto graph = InspectCostGraph(memo, engine, *result.best);
	CHECK(graph.layouts.at(root.index) == required.columns);
	CHECK(graph.layouts.at(swapped.index) ==
	      vector<PropertyColumn> {{1, LogicalType::VARCHAR}, {0, LogicalType::INTEGER}});
	con.Rollback();
}

TEST_CASE("CBO native ordered child requests map projection output slots",
          "[cbo][cbo_physical_candidates][cbo_projection_slots]") {
	const auto aliased = GENERATE(false, true);
	const bool duplicate = GENERATE(false, true);
	CAPTURE(aliased, duplicate);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(
	    con, memo, duplicate ? "SELECT b,b,a FROM (SELECT 7 a,11 b) t" : "SELECT b,a FROM (SELECT 7 a,11 b) t");
	if (duplicate) {
		auto other = BindCandidateQuery(con, memo, "SELECT a,b,b FROM (SELECT 7 a,11 b) t");
		memo.MergeGroups(root, other, {2, 1, 0});
	}
	if (aliased) {
		ReverseCandidateProjection(memo, memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0]);
	}
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	required.single_value_partitions = {0};
	auto batch = CollectCandidatesForTest(provider, memo, root, required, {}, budget);
	idx_t tested = 0;
	for (auto &candidate : batch.candidates) {
		if (provider.GetParameters(candidate).implementation != NativePhysicalImplementation::PROJECTION) {
			continue;
		}
		auto child_request = candidate.RequestChild(statistics, 0, OptimizationContextKey {GroupId(), required},
		                                            vector<shared_ptr<const CostContext>>(candidate.children.size()));
		REQUIRE(child_request.required.order.keys.size() == 1);
		REQUIRE(child_request.required.order.keys[0].slot == 1);
		REQUIRE(child_request.required.single_value_partitions == vector<idx_t> {1});
		DerivedProperties child;
		static_cast<PlanProperties &>(child) = child_request.required;
		if (aliased) {
			child.order.keys[0].slot = 0;
			child.single_value_partitions = {0};
		}
		child.distribution.type = DistributionType::SINGLE;
		child.distribution.placements = {0};
		child.partition_source.source = optional_idx(3);
		child.partition_source.columns = {optional_idx(aliased ? 1 : 0), optional_idx(aliased ? 0 : 1)};
		auto derived = candidate.properties->Derive(required, {child});
		REQUIRE(derived.order.keys.size() == 1);
		CHECK(derived.order.keys[0].slot == 0);
		REQUIRE(derived.partition_source.columns.size() == (duplicate ? 3 : 2));
		for (idx_t i = 0; i < derived.partition_source.columns.size(); i++) {
			CHECK(derived.partition_source.columns[i].GetIndex() ==
			      (i + 1 == derived.partition_source.columns.size() ? 0 : 1));
		}
		REQUIRE(derived.Satisfies(required, LocalTopology()));
		tested++;
	}
	REQUIRE(tested == (duplicate ? 2 : 1));
	con.Rollback();
}

TEST_CASE("CBO native candidates accept unused available outer bindings", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.correlations = {{ColumnBinding(TableIndex(99), ProjectionIndex(0)), 1, LogicalType::INTEGER}};
	SearchEngine engine(memo, statistics, budget, provider);
	auto plan = engine.CreateIncumbent(group, required);
	REQUIRE(plan);
	REQUIRE(plan->properties.correlations.empty());
	REQUIRE(plan->properties.Satisfies(required, LocalTopology()));
	con.Rollback();
}

TEST_CASE("CBO native ordered seed uses an already registered logical order", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x ORDER BY x DESC NULLS FIRST");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto plan = engine.CreateIncumbent(group, required);
	REQUIRE(plan);
	REQUIRE_FALSE(plan->enforcer);
	REQUIRE(provider.GetParameters(*plan).enforced_order.keys.empty());
	REQUIRE(plan->properties.order.Satisfies(required.order));
	con.Rollback();
}

TEST_CASE("CBO native unknown memory and interruption cannot turn into fallback success",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_memory(k INTEGER); INSERT INTO cp_memory VALUES(1),(2)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT a.k FROM cp_memory a JOIN cp_memory b ON a.k=b.k");
	auto group = FindCandidateJoin(memo);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEnvironment environment;
	environment.resources.require_known_memory = true;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required, environment);
	REQUIRE(result.outcome == SearchOutcome::NO_FEASIBLE_PLAN);
	REQUIRE_FALSE(result.best);
	con.Interrupt();
	REQUIRE_THROWS_WITH(FirstSeedForTest(provider, group, required, {}, budget), Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO native recipes expire with their query statistics", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto seed = FirstSeedForTest(provider, group, required, {}, budget);
	REQUIRE(seed);
	con.Rollback();
	REQUIRE_THROWS_WITH(provider.GetParameters(*seed), Catch::Contains("stale CBO statistics"));
}

TEST_CASE("CBO native aggregate profiles size declared state without constructing operators",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_aggregate(k INTEGER,v INTEGER); "
	                          "INSERT INTO cp_aggregate VALUES(1,10),(1,NULL),(2,20)"));
	con.BeginTransaction();
	for (auto grouped : {false, true}) {
		Memo memo;
		BindCandidateQuery(con, memo,
		                   grouped ? "SELECT k,sum(v),count(*) FROM cp_aggregate GROUP BY k"
		                           : "SELECT sum(v),count(*) FROM cp_aggregate");
		GroupId group;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
				continue;
			}
			auto expression = GroupExpressionId(i);
			if (memo.GetOperatorSnapshot(expression).GetOperator().type ==
			    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				group = memo.GetExpressionGroup(expression);
			}
		}
		REQUIRE(group.IsValid());
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto seed = FirstSeedForTest(provider, group, required, {}, budget);
		REQUIRE(seed);
		REQUIRE(provider.GetParameters(*seed).implementation ==
		        (grouped ? NativePhysicalImplementation::HASH_AGGREGATE
		                 : NativePhysicalImplementation::UNGROUPED_AGGREGATE));
		REQUIRE(seed->cost.operation == (grouped ? CostOperation::HASH_AGGREGATE : CostOperation::UNGROUPED_AGGREGATE));
		REQUIRE(seed->cost.groups >= 1);
		if (grouped) {
			auto expressions = provider.GetParameters(*seed).AggregateProgram().expressions->Copy();
			vector<BoundAggregateExpression *> bindings;
			for (auto &expr : expressions) {
				bindings.push_back(&expr->Cast<BoundAggregateExpression>());
			}
			auto layout = RadixPartitionedHashTable::CreateLayout({LogicalType::INTEGER},
			                                                      AggregateObject::CreateAggregateObjects(bindings),
			                                                      TupleDataValidityType::CAN_HAVE_NULL_VALUES);
			auto state = AggregateStateSpilling::DescribeStateMemory(*layout);
			REQUIRE(seed->cost.group_state_bytes == double(layout->GetRowWidth()));
			REQUIRE(seed->cost.can_spill == (state.kind != AggregateStateMemoryKind::UNKNOWN));
			REQUIRE(seed->cost.can_spill_while_scanning ==
			        (layout->AllConstant() && state.kind == AggregateStateMemoryKind::FIXED));
			REQUIRE(seed->cost.aggregate_memory_bytes);
			REQUIRE(*seed->cost.aggregate_memory_bytes >= seed->cost.fixed_memory_bytes);
		} else {
			REQUIRE(seed->cost.group_state_bytes > 64);
			REQUIRE_FALSE(seed->cost.can_spill);
		}
		REQUIRE(seed->cost.variable_state);
		REQUIRE(seed->cost.inputs.size() == 1);
		REQUIRE(seed->cost.inputs[0].local_rows == 3);
		REQUIRE(seed->properties->Derive(required, {}).order.keys.empty());
	}
	con.Rollback();
}

TEST_CASE("CBO prices the bound aggregate states of each grouping set", "[cbo][cbo_grouping_order_cost]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE inputs AS SELECT i%3 h, i%5 j, i, 0.125::DOUBLE v FROM range(256) t(i)"));
	con.BeginTransaction();
	auto width = [&](const string &order) {
		double bytes = 0;
		auto sql = "SELECT h,j,sum(v" + order + "),sum(i) FROM inputs GROUP BY GROUPING SETS ((h),(j))";
		CheckSelectedCostResume(con, sql, false, {}, 0, [&](const CostInput &input) {
			REQUIRE(input.operation == CostOperation::HASH_AGGREGATE);
			REQUIRE(input.group_state_bytes > 0);
			bytes = input.group_state_bytes;
		});
		return bytes;
	};
	auto direct = width("");
	auto sorted = width(" ORDER BY i");
	auto mixed = width(" ORDER BY h");
	REQUIRE(sorted != direct);
	CHECK(2 * mixed == direct + sorted);
	con.Rollback();
}

TEST_CASE("CBO hash aggregate costs use native tuple and source memory facts", "[cbo][cbo_aggregate_memory]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_aggregate_memory AS "
	                          "SELECT i::INTEGER i,(i%10)::TINYINT recurring FROM range(100) t(i)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT i,recurring,count(*) FROM cp_aggregate_memory GROUP BY i,recurring");
	GroupId group;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type ==
		    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			group = memo.GetExpressionGroup(expression);
		}
	}
	REQUIRE(group.IsValid());
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto seed = FirstSeedForTest(provider, group, required, {}, budget);
	REQUIRE(seed);
	REQUIRE(provider.GetParameters(*seed).implementation == NativePhysicalImplementation::HASH_AGGREGATE);
	REQUIRE(seed->cost.group_state_bytes == 24);
	REQUIRE(seed->cost.fixed_memory_bytes > 0);
	REQUIRE(seed->cost.can_spill);
	REQUIRE(seed->cost.can_spill_while_scanning);
	con.Rollback();
}

TEST_CASE("CBO prices one growing hash table for serial in-memory groups", "[cbo][cbo_aggregate_memory]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE repeated AS SELECT (i%250000)::INTEGER k FROM range(1000000) t(i)"));
	vector<double> peaks;
	for (auto external : {false, true}) {
		REQUIRE_NO_FAIL(con.Query(external ? "SET debug_force_external=true" : "SET debug_force_external=false"));
		con.BeginTransaction();
		Memo memo;
		auto root = BindCandidateQuery(con, memo, "SELECT k,count(*) FROM repeated GROUP BY k");
		auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto seed = FirstSeedForTest(provider, group, required, {}, budget);
		REQUIRE(seed);
		REQUIRE(seed->cost.operation == CostOperation::HASH_AGGREGATE);
		REQUIRE(seed->cost.aggregate_memory_bytes);
		CAPTURE(seed->cost.groups);
		REQUIRE(seed->cost.groups > 180000);
		REQUIRE(seed->cost.groups < 500000);
		peaks.push_back(*seed->cost.aggregate_memory_bytes);
		con.Rollback();
	}
	CHECK(peaks[0] < peaks[1]);
}

TEST_CASE("CBO charges per-group binary heap capacity and retained serial groups", "[cbo][cbo_aggregate_memory]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE heap_input AS "
	                          "SELECT (i%250000)::INTEGER k,i FROM range(1000000) t(i)"));
	auto price = [&](idx_t n, bool external) {
		REQUIRE_NO_FAIL(con.Query(external ? "SET debug_force_external=true" : "SET debug_force_external=false"));
		con.BeginTransaction();
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k,arg_min(i,i,2) FROM heap_input GROUP BY k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &aggregate = planner.plan->children.at(0)->Cast<LogicalAggregate>();
		auto &heap = aggregate.expressions.at(0)->Cast<BoundAggregateExpression>();
		// Window elimination emits a BIGINT constant directly, before physical costing.
		heap.GetChildrenMutable().at(2) = make_uniq<BoundConstantExpression>(Value::BIGINT(int64_t(n)));
		auto group = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto seed = FirstSeedForTest(provider, group, required, {}, budget);
		REQUIRE(seed);
		REQUIRE(seed->cost.operation == CostOperation::HASH_AGGREGATE);
		REQUIRE(seed->cost.aggregate_memory_bytes);
		auto result = make_pair(*seed->cost.aggregate_memory_bytes, seed->cost.extra_cpu_work);
		con.Rollback();
		return result;
	};
	const auto small = price(2, false);
	const auto large = price(8, false);
	CHECK(small.first < large.first);
	CHECK(small.second < large.second);
	CHECK(large.first < price(8, true).first);
}

TEST_CASE("CBO native projection registration work grows linearly with column count",
          "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	vector<idx_t> work;
	for (idx_t columns : {32, 128}) {
		string sql = "SELECT ";
		for (idx_t i = 0; i < columns; i++) {
			sql += (i ? "," : "") + string("c") + std::to_string(columns - i - 1);
		}
		sql += " FROM (SELECT ";
		for (idx_t i = 0; i < columns; i++) {
			sql += (i ? "," : "") + std::to_string(i) + " c" + std::to_string(i);
		}
		sql += ") t";
		Memo memo;
		auto group = BindCandidateQuery(con, memo, sql);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto candidates = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
		REQUIRE(candidates.complete);
		REQUIRE(candidates.candidates.size() == 1);
		REQUIRE(candidates.candidates[0]
		            .RequestChild(statistics, 0, OptimizationContextKey {GroupId(), required},
		                          vector<shared_ptr<const CostContext>>(candidates.candidates[0].children.size()))
		            .required.columns.size() == columns);
		work.push_back(budget.GetConsumedWork());
	}
	REQUIRE(work[0] > 0);
	REQUIRE(work[1] <= 6 * work[0]);
	con.Rollback();
}

TEST_CASE("CBO native comparison key work charges both input batch counts", "[cbo][cbo_physical_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cp_key_small(k INTEGER); INSERT INTO cp_key_small VALUES(1); "
	              "CREATE TABLE cp_key_large(k INTEGER); INSERT INTO cp_key_large SELECT i FROM range(5000) t(i)"));
	con.BeginTransaction();
	for (auto reversed : {false, true}) {
		Memo memo;
		auto left = reversed ? "cp_key_large" : "cp_key_small";
		auto right = reversed ? "cp_key_small" : "cp_key_large";
		BindCandidateQuery(con, memo, string("SELECT a.k FROM ") + left + " a JOIN " + right + " b ON a.k=b.k");
		auto group = FindCandidateJoin(memo);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto batch = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
		REQUIRE(batch.candidates.size() == 2);
		for (auto &candidate : batch.candidates) {
			REQUIRE(candidate.cost.extra_cpu_work == 1 + std::ceil(5000.0 / STANDARD_VECTOR_SIZE));
		}
	}
	con.Rollback();
}

TEST_CASE("CBO rejects unsupported perfect hash keys before child optimization",
          "[cbo][cbo_physical_candidates][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	for (auto type : {"VARCHAR", "HUGEINT", "DOUBLE", "UBIGINT"}) {
		CAPTURE(type);
		Memo memo;
		BindCandidateQuery(con, memo,
		                   string("SELECT i,k,count(*) FROM (SELECT i,i::") + type +
		                       " AS k FROM range(10) t(i)) s GROUP BY i,k");
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		bool hash = false;
		bool perfect = false;
		for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
			GroupExpressionId id(i);
			if (!memo.IsLogicalExpression(id) ||
			    memo.GetOperatorSnapshot(id).GetOperator().type != LogicalAggregate::TYPE) {
				continue;
			}
			auto group = memo.GetExpressionGroup(id);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(group, budget);
			auto candidates = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
			REQUIRE(candidates.complete);
			for (auto &candidate : candidates.candidates) {
				auto kind = provider.GetParameters(candidate).implementation;
				hash |= kind == NativePhysicalImplementation::HASH_AGGREGATE;
				perfect |= kind == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE;
			}
		}
		CHECK(hash);
		CHECK(perfect == (string(type) == "UBIGINT"));
	}
	con.Rollback();
}

TEST_CASE("CBO perfect hash recipe freezes native range statistics without changing Memo",
          "[cbo][cbo_physical_candidates][cbo_perfect_aggregate]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_perfect(v BIGINT,k INTEGER); "
	                          "INSERT INTO cp_perfect SELECT i,(i%4)-2 FROM range(10000) t(i)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT sum(v),k FROM (SELECT v,k FROM cp_perfect) p GROUP BY k");
	GroupExpressionId aggregate_id;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto id = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			aggregate_id = id;
		}
	}
	REQUIRE(aggregate_id.IsValid());
	const auto &aggregate = memo.GetOperatorSnapshot(aggregate_id).GetOperator().Cast<LogicalAggregate>();
	REQUIRE(aggregate.group_stats.empty());
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto group = memo.GetExpressionGroup(aggregate_id);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto candidates = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
	REQUIRE(candidates.complete);
	bool found = false;
	for (auto &candidate : candidates.candidates) {
		const auto &recipe = provider.GetParameters(candidate);
		if (recipe.implementation != NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
			continue;
		}
		found = true;
		REQUIRE(candidate.cost.allocated_groups == 8);
		REQUIRE(candidate.cost.group_state_bytes > 1);
		REQUIRE(candidate.cost.aggregate_state_work);
		auto &state_work = *candidate.cost.aggregate_state_work;
		CHECK(state_work.initialize_states == 16);
		CHECK(state_work.update_rows == candidate.cost.inputs[0].local_rows);
		CHECK(state_work.combine_states == candidate.cost.output.local_rows);
		CHECK(state_work.finalize_states == candidate.cost.output.local_rows);
		REQUIRE(recipe.AggregateProgram().group_statistics.size() == 1);
		REQUIRE(NumericStats::Min(*recipe.AggregateProgram().group_statistics[0]) == Value::INTEGER(-2));
		REQUIRE(NumericStats::Max(*recipe.AggregateProgram().group_statistics[0]) == Value::INTEGER(1));
	}
	REQUIRE(found);
	REQUIRE(aggregate.group_stats.empty());
	Settings::Set<PerfectHtThresholdSetting>(*con.context, SetScope::LOCAL, Value::INTEGER(1));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("perfect hash threshold changed"));
	con.Rollback();
}

TEST_CASE("CBO perfect aggregate range preparation reuses the propagated group key",
          "[cbo][cbo_perfect_aggregate][cbo_dense_range_reuse][cbo_local_stat_columns]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t width = 64;
	string sql = "CREATE TABLE dense_range AS SELECT (i % 4 - 2)::INTEGER AS k";
	for (idx_t column = 1; column < width; column++) {
		sql += ", i::INTEGER AS v" + to_string(column);
	}
	REQUIRE_NO_FAIL(con.Query(sql + " FROM range(32) t(i)"));
	con.BeginTransaction();
	auto measure = [&](idx_t input_width, idx_t key_slot) {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k,count(*) FROM dense_range GROUP BY k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		auto &aggregate = planner.plan->Cast<LogicalAggregate>();
		REQUIRE(aggregate.groups.size() == 1);
		auto &scan = aggregate.children[0]->Cast<LogicalGet>();
		REQUIRE(scan.GetColumnIds().size() == 1);
		for (idx_t column = 1; column < input_width; column++) {
			scan.AddColumnId(column);
		}
		auto &ids = scan.GetMutableColumnIds();
		std::swap(ids[0], ids[key_slot]);
		aggregate.groups[0] = aggregate.groups[0]->Cast<BoundColumnRefExpression>().WithBinding(
		    ColumnBinding(scan.table_index, ProjectionIndex(key_slot)));
		planner.plan->ResolveOperatorTypes();
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		auto expression = memo.GetRepresentativeExpressionId(root);
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		const auto perfect = NativeFamily(NativePhysicalImplementation::PERFECT_HASH_AGGREGATE);
		auto templates = CollectTemplatesForTest(provider, expression, budget);
		REQUIRE(templates.complete);
		auto entry = std::find_if(templates.expressions.begin(), templates.expressions.end(),
		                          [&](const auto &item) { return item.physical.implementation == perfect; });
		REQUIRE(entry != templates.expressions.end());
		auto physical = memo.InsertPhysicalExpression(std::move(entry->physical), std::move(entry->children));
		REQUIRE(physical);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment environment;
		vector<shared_ptr<const NativeCandidateParameters>> registrations;
		auto prepare = [&]() {
			const auto before = budget.GetConsumedWork(SearchWork::GENERATE);
			auto batch = provider.PrepareCandidate(physical->expression, required, environment, budget);
			REQUIRE(batch.complete);
			REQUIRE(batch.candidates.size() == 1);
			auto &candidate = batch.candidates[0];
			const auto &recipe = provider.GetParameters(candidate);
			registrations.push_back(NativeParameters(candidate.parameters));
			REQUIRE(recipe.implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE);
			REQUIRE(recipe.AggregateProgram().group_statistics.size() == 1);
			CHECK(NumericStats::Min(*recipe.AggregateProgram().group_statistics[0]) == Value::INTEGER(-2));
			CHECK(NumericStats::Max(*recipe.AggregateProgram().group_statistics[0]) == Value::INTEGER(1));
			return budget.GetConsumedWork(SearchWork::GENERATE) - before;
		};
		prepare();
		const auto before = budget.GetMandatoryWorkCount();
		const auto generated = prepare();
		const auto mandatory = budget.GetMandatoryWorkCount() - before;
		CAPTURE(input_width, key_slot, mandatory);
		CHECK(mandatory < width);
		CHECK(registrations[0]->id != registrations[1]->id);
		CHECK(registrations[0]->parameters == registrations[1]->parameters);
		environment.resources.max_threads++;
		prepare();
		CHECK(registrations[1]->parameters != registrations[2]->parameters);
		return generated;
	};
	const auto narrow = measure(1, 0);
	const auto first = measure(width, 0);
	const auto last = measure(width, width - 1);
	CHECK(last == first);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	const auto narrow_without_propagation = measure(1, 0);
	const auto wide_without_propagation = measure(width, 0);
	CHECK(first + narrow_without_propagation == narrow + wide_without_propagation);
	CHECK(measure(width, width - 1) == wide_without_propagation);
	con.Rollback();
}

TEST_CASE("CBO native join source proofs account for build side propagation", "[cbo][cbo_single_source]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_sources AS SELECT i::INTEGER k FROM range(32) t(i)"));
	con.BeginTransaction();
	struct SourceJoinCase {
		JoinType type;
		bool probe_only;
	};
	vector<SourceJoinCase> cases {
	    {JoinType::INNER, true}, {JoinType::LEFT, true}, {JoinType::RIGHT, false}, {JoinType::OUTER, false}};
	for (auto &join : cases) {
		CAPTURE(join.type);
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery("SELECT a.k,b.k FROM cp_sources a INNER JOIN cp_sources b ON a.k=b.k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		optional_ptr<LogicalOperator> logical = *planner.plan;
		while (logical->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			REQUIRE(logical->children.size() == 1);
			logical = *logical->children[0];
		}
		// Build the requested logical type explicitly: Binder normalizes SQL RIGHT joins to LEFT.
		logical->Cast<LogicalComparisonJoin>().join_type = join.type;
		memo.InsertLogicalPlan(std::move(planner.plan));
		auto group = FindCandidateJoin(memo);
		REQUIRE(memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group))
		            .GetOperator()
		            .Cast<LogicalComparisonJoin>()
		            .join_type == join.type);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		auto batch = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
		REQUIRE(batch.complete);
		REQUIRE(batch.candidates.size() == 2);
		const bool probe_only = join.probe_only;
		for (auto &candidate : batch.candidates) {
			auto implementation = provider.GetParameters(candidate).implementation;
			for (bool single_probe : {false, true}) {
				DerivedProperties probe;
				probe.single_source = single_probe;
				DerivedProperties build;
				build.single_source = !single_probe;
				auto derived = candidate.properties->Derive(required, {probe, build});
				REQUIRE(derived.single_source == (implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN &&
				                                  probe_only && single_probe));
			}
		}
		required.single_source = true;
		auto constrained = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
		REQUIRE(constrained.complete);
		REQUIRE(constrained.candidates.size() == (probe_only ? 1 : 0));
		for (auto &candidate : constrained.candidates) {
			REQUIRE(provider.GetParameters(candidate).implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN);
			REQUIRE(candidate
			            .RequestChild(statistics, 0, OptimizationContextKey {GroupId(), required},
			                          vector<shared_ptr<const CostContext>>(candidate.children.size()))
			            .required.single_source);
			REQUIRE_FALSE(candidate
			                  .RequestChild(statistics, 1, OptimizationContextKey {GroupId(), required},
			                                vector<shared_ptr<const CostContext>>(candidate.children.size()))
			                  .required.single_source);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO mandatory source seeds and unique proofs charge only visited Memo templates",
          "[cbo][cbo_unique_sets][cbo_member_budget]") {
	const bool merged = GENERATE(false, true);
	CAPTURE(merged);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE member_keys(k INTEGER PRIMARY KEY, v INTEGER)"));
	con.BeginTransaction();
	auto measure = [&](idx_t count) {
		Memo memo;
		auto root = BindCandidateQuery(con, memo, "SELECT k, v FROM member_keys");
		auto origin = memo.GetRepresentativeExpressionId(root);
		if (merged) {
			ReverseCandidateProjection(memo, root);
			REQUIRE(memo.ResolveGroup(root) != root);
		}
		AddPhysicalTemplates(memo, origin, count);
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		auto owner = memo.ResolveGroup(root);
		required.columns = provider.GetOutputColumns(owner, budget);
		required.native_single_source = true;
		const auto before = budget.GetMandatoryWorkCount();
		REQUIRE(provider.GetUniqueSets(root, budget) == vector<vector<idx_t>> {{0}});
		const auto middle = budget.GetMandatoryWorkCount();
		auto seeds = provider.GetSeedCandidates(owner, required, {}, budget);
		REQUIRE(seeds.size() == (merged ? 2 : 1));
		set<idx_t> sources;
		for (auto &seed : seeds) {
			sources.insert(seed.expression.index);
		}
		CHECK(sources.count(origin.index) == 1);
		CHECK(sources.count(memo.GetRepresentativeExpressionId(owner).index) == 1);
		CHECK_FALSE(budget.IsExhausted());
		CHECK(budget.GetConsumedWork() == 0);
		return make_pair(middle - before, budget.GetMandatoryWorkCount() - middle);
	};
	auto baseline = measure(0);
	auto populated = measure(65);
	CHECK(populated.first == baseline.first + (merged ? 65 : 0));
	CHECK(populated.second == baseline.second + (merged ? 65 : 0));
	con.Rollback();
}

TEST_CASE("CBO unique sets use structural native proofs instead of data or NDV", "[cbo][cbo_unique_sets]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE uq_pk(k INTEGER PRIMARY KEY,v INTEGER);"
	                          "INSERT INTO uq_pk VALUES(1,4),(2,4);"
	                          "CREATE TABLE uq_nullable(k INTEGER UNIQUE,v INTEGER);"
	                          "INSERT INTO uq_nullable VALUES(NULL,4),(NULL,4);"
	                          "CREATE TABLE uq_nonnull(k INTEGER UNIQUE NOT NULL,v INTEGER);"
	                          "CREATE TABLE uq_deferred(k INTEGER PRIMARY KEY DEFERRED,v INTEGER);"
	                          "CREATE TABLE uq_composite(a INTEGER,b INTEGER,v INTEGER,PRIMARY KEY(a,b));"
	                          "CREATE TABLE uq_strings(k VARCHAR PRIMARY KEY,v INTEGER);"
	                          "INSERT INTO uq_strings VALUES('A',1),('a',1);"
	                          "CREATE TABLE uq_data AS SELECT i::INTEGER k FROM range(12) t(i); ANALYZE uq_data"));
	struct UniqueCase {
		string sql;
		vector<vector<idx_t>> keys;
	};
	vector<UniqueCase> cases {{"SELECT v,k FROM uq_pk WHERE v>=0 ORDER BY v LIMIT 2", {{1}}},
	                          {"SELECT v,k+0 k FROM uq_pk", {}},
	                          {"SELECT v FROM uq_pk", {}},
	                          {"SELECT k FROM uq_nullable", {}},
	                          {"SELECT k FROM uq_deferred", {}},
	                          {"SELECT b,v,a FROM uq_composite", {{0, 2}}},
	                          {"SELECT b,v FROM uq_composite", {}},
	                          {"SELECT v,k FROM uq_strings", {{1}}},
	                          {"SELECT lower(k) k FROM uq_strings", {}},
	                          {"SELECT v,k FROM uq_nonnull", {{1}}},
	                          {"SELECT k,count(*) FROM uq_pk GROUP BY k", {{0}}},
	                          {"SELECT k,count(*) FROM uq_nullable GROUP BY GROUPING SETS((k),())", {}},
	                          {"SELECT k FROM uq_data", {}},
	                          {"SELECT a.k FROM uq_pk a JOIN uq_pk b ON a.k=b.k", {}},
	                          {"SELECT k FROM uq_pk UNION ALL SELECT k FROM uq_pk", {}},
	                          {"SELECT k,unnest([v,v]) FROM uq_pk", {}},
	                          {"SELECT k,row_number() OVER () FROM uq_pk", {{0}}}};
	con.BeginTransaction();
	REQUIRE_NO_FAIL(con.Query("INSERT INTO uq_deferred VALUES(1,4),(1,5)"));
	auto duplicates = con.Query("SELECT count(*) FROM uq_deferred WHERE k=1");
	REQUIRE(CHECK_COLUMN(duplicates, 0, {2}));
	for (auto &entry : cases) {
		INFO(entry.sql);
		Memo memo;
		auto root = BindCandidateQuery(con, memo, entry.sql);
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		REQUIRE(provider.GetUniqueSets(root, budget) == entry.keys);
		REQUIRE(provider.GetUniqueSets(root, budget) == entry.keys);
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("CBO structural uniqueness reads frozen operator shapes", "[cbo][cbo_unique_sets]") {
	const auto hides_key = GENERATE(false, true);
	CAPTURE(hides_key);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE uq_shape(k INTEGER PRIMARY KEY,v INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k,v+1 FROM uq_shape");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(planner.plan->expressions.size() == 2);
	auto &value = planner.plan->expressions[1]->Cast<BoundFunctionExpression>();
	idx_t copies = 0;
	value.BindInfoMutable() = make_uniq<ProjectionLayoutCopyObserver>(copies);
	if (hides_key) {
		auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
		filter->projection_map = {ProjectionIndex(1)};
		filter->children.push_back(std::move(planner.plan));
		filter->ResolveOperatorTypes();
		planner.plan = std::move(filter);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	copies = 0;
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto keys = provider.GetUniqueSets(root, budget);
	if (hides_key) {
		REQUIRE(keys.empty());
	} else {
		REQUIRE(keys == vector<vector<idx_t>> {{0}});
	}
	CHECK(copies == 0);
	con.Rollback();
}

TEST_CASE("CBO structural uniqueness reads only required child proofs", "[cbo][cbo_unique_sets]") {
	const auto grouped = GENERATE(false, true);
	CAPTURE(grouped);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE uq_demand(k INTEGER PRIMARY KEY,v INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(grouped ? "SELECT k,count(*) FROM uq_demand GROUP BY k" : "SELECT k FROM uq_demand");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto scan = optional_ptr<LogicalOperator>(planner.plan.get());
	while (scan->type != LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(scan->children.size() == 1);
		scan = scan->children[0].get();
	}
	auto &get = scan->Cast<LogicalGet>();
	auto table = get.GetTable();
	REQUIRE(table);
	struct ObservedTable : TableFunctionData {
		ObservedTable(TableCatalogEntry &table, idx_t &reads) : table(table), reads(reads) {
		}
		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<ObservedTable>(table.get(), reads.get());
		}
		bool Equals(const FunctionData &other) const override {
			return RefersToSameObject(table.get(), other.Cast<ObservedTable>().table.get());
		}
		reference<TableCatalogEntry> table;
		reference<idx_t> reads;
	};
	idx_t reads = 0;
	get.bind_data = cow_ptr<FunctionData>(make_uniq<ObservedTable>(*table, reads));
	get.function.get_table_entry = [](optional_ptr<const FunctionData> data) -> optional_ptr<TableCatalogEntry> {
		auto &observed = data->Cast<ObservedTable>();
		observed.reads.get()++;
		return observed.table.get();
	};
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	reads = 0;
	REQUIRE(provider.GetUniqueSets(root, budget) == vector<vector<idx_t>> {{0}});
	CHECK(reads == (grouped ? 0 : 1));
	con.Rollback();
}

TEST_CASE("CBO unique sets remap primed caches after Memo group aliases", "[cbo][cbo_unique_sets]") {
	const auto nested = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE uq_pk(k INTEGER PRIMARY KEY,v INTEGER)"));
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(
	    con, memo, nested ? "SELECT k,v,row_number() OVER () FROM (SELECT k,v FROM uq_pk) t" : "SELECT k,v FROM uq_pk");
	auto input = root;
	if (nested) {
		auto expression = memo.GetRepresentativeExpressionId(root);
		while (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_WINDOW) {
			REQUIRE(memo.GetChildGroups(expression).size() == 1);
			expression = memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression)[0]);
		}
		input = memo.GetChildGroups(expression)[0];
	}
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	REQUIRE(provider.GetUniqueSets(root, budget) == vector<vector<idx_t>> {{0}});
	auto original = memo.GetRepresentativeExpressionId(input);
	auto &snapshot = memo.GetOperatorSnapshot(original);
	REQUIRE(snapshot.GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto swapped = snapshot.CopyOperatorWithoutChildren();
	std::swap(swapped->expressions[0], swapped->expressions[1]);
	swapped->children.push_back(
	    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
	swapped->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(swapped));
	auto alias = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(original)).group;
	memo.MergeGroups(alias, input, {1, 0});
	REQUIRE(provider.GetUniqueSets(root, budget) == vector<vector<idx_t>> {{0}});
	REQUIRE(provider.GetUniqueSets(alias, budget) == vector<vector<idx_t>> {{1}});
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Interrupt();
	REQUIRE_THROWS_WITH(provider.GetUniqueSets(root, budget), Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("Native local unique sets consume supplied child proofs without subtree inference",
          "[cbo][cbo_unique_sets]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE uq_pk(k INTEGER PRIMARY KEY,v INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT v,k FROM uq_pk");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &projection = *planner.plan;
	projection.ResolveOperatorTypes();
	REQUIRE(projection.type == LogicalOperatorType::LOGICAL_PROJECTION);
	RelationProperties native(DistinctnessPropagation::UNARY_OPERATORS);
	vector<column_binding_set_t> child_keys = native.GetUniqueSets(*projection.children[0]);
	REQUIRE(child_keys.size() == 1);
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(planner.plan));
	auto &snapshot = *captured.snapshot;
	auto &op = snapshot.GetOperator();
	auto &outputs = snapshot.GetOutputBindings();
	auto &inputs = snapshot.GetChildOutputBindings();
	REQUIRE(op.children.empty());
	auto read_keys = [&](idx_t child) {
		REQUIRE(child == 0);
		return child_keys;
	};
	auto result = RelationProperties::GetOperatorUniqueSets(op, outputs, inputs, read_keys);
	REQUIRE(result.size() == 1);
	REQUIRE(result[0].size() == 1);
	REQUIRE(result[0].count(outputs[1]) == 1);
	REQUIRE(RelationProperties::GetOperatorUniqueSets(op, outputs, inputs, [](idx_t) {
		        return vector<column_binding_set_t>();
	        }).empty());
	REQUIRE_THROWS_WITH(RelationProperties::GetOperatorUniqueSets(op, outputs, {}, read_keys),
	                    Catch::Contains("arity"));
	column_binding_set_t invalid {ColumnBinding(TableIndex(999), ProjectionIndex(0))};
	REQUIRE_THROWS_WITH(RelationProperties::GetOperatorUniqueSets(
	                        op, outputs, inputs, [&](idx_t) { return vector<column_binding_set_t> {invalid}; }),
	                    Catch::Contains("binding"));
	con.Rollback();
}

TEST_CASE("CBO equivalent expressions retain valid native unique-set evidence", "[cbo][cbo_unique_sets]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE uq_pk(k INTEGER PRIMARY KEY,v INTEGER)"));
	con.BeginTransaction();
	Memo memo;
	auto direct = BindCandidateQuery(con, memo, "SELECT k FROM uq_pk");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	REQUIRE(provider.GetUniqueSets(direct, budget) == vector<vector<idx_t>> {{0}});
	auto original = memo.GetRepresentativeExpressionId(direct);
	auto &snapshot = memo.GetOperatorSnapshot(original);
	Parser parser(*con.context);
	parser.ParseQuery("SELECT (k | 0) k FROM uq_pk");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto input_bindings = planner.plan->children[0]->GetColumnBindings();
	REQUIRE(input_bindings.size() == 1);
	auto expression = std::move(planner.plan->expressions[0]);
	ExpressionIterator::VisitExpressionMutable<BoundColumnRefExpression>(
	    expression, [&](BoundColumnRefExpression &ref, unique_ptr<Expression> &slot) {
		    REQUIRE_FALSE(ref.Depth());
		    REQUIRE(ref.Binding() == input_bindings[0]);
		    slot = ref.WithBinding(snapshot.GetChildOutputBindings()[0][0]);
	    });
	auto alternative = snapshot.CopyOperatorWithoutChildren();
	alternative->expressions[0] = std::move(expression);
	alternative->children.push_back(
	    make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0], snapshot.GetChildOutputBindings()[0]));
	alternative->ResolveOperatorTypes();
	auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(alternative));
	auto computed = memo.InsertGroupExpression(std::move(captured.snapshot), memo.GetChildGroups(original)).group;
	REQUIRE(provider.GetUniqueSets(computed, budget).empty());
	memo.MergeGroups(computed, direct);
	REQUIRE(memo.GetRepresentativeExpressionId(direct) == memo.GetRepresentativeExpressionId(computed));
	REQUIRE(provider.GetUniqueSets(direct, budget) == vector<vector<idx_t>> {{0}});
	REQUIRE(provider.GetUniqueSets(computed, budget) == vector<vector<idx_t>> {{0}});
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

namespace {
struct WindowPartitionSourceFunction {
	struct Data : TableFunctionData {
		explicit Data(idx_t string_width) : string_width(string_width) {
		}
		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<Data>(string_width);
		}
		bool Equals(const FunctionData &other) const override {
			return string_width == other.Cast<Data>().string_width;
		}
		idx_t string_width;
	};
	static unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
	                                     vector<Identifier> &names) {
		types = {LogicalType::BIGINT, LogicalType::BIGINT, LogicalType::BIGINT};
		names = {"x", "y", "z"};
		const auto width = input.named_parameters.find("string_width");
		if (width == input.named_parameters.end()) {
			return make_uniq<Data>(0);
		}
		const auto string_width = width->second.GetValue<idx_t>();
		if (string_width < 4 || string_width > 260) {
			throw InvalidInputException("Expected a test string width between 4 and 260");
		}
		types.emplace_back(LogicalType::VARCHAR);
		names.emplace_back("s");
		return make_uniq<Data>(string_width);
	}
	struct ScanState : GlobalTableFunctionState {
		vector<column_t> columns;
		idx_t batch = 0;
	};
	static int64_t ValueAt(column_t column, idx_t batch, idx_t row) {
		return int64_t(column == 0 ? batch % 2 : column == 1 ? batch : batch * 3 + row);
	}
	static string StringAt(idx_t width, idx_t batch, idx_t row) {
		const auto suffix = to_string(ValueAt(2, batch, row));
		return string(width - 4, 'A') + string(4 - suffix.size(), '0') + suffix;
	}
	static unique_ptr<BaseStatistics> Statistics(ClientContext &, const FunctionData *binding, column_t column) {
		if (column != 3) {
			return nullptr;
		}
		auto result = StringStats::CreateEmpty(LogicalType::VARCHAR);
		const auto width = binding->Cast<Data>().string_width;
		for (idx_t batch = 0; batch < 4; batch++) {
			for (idx_t row = 0; row < 3; row++) {
				const auto text = StringAt(width, batch, row);
				StringStats::MergeInConstant(result, string_t(text));
			}
		}
		return result.ToUnique();
	}
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &input) {
		auto result = make_uniq<ScanState>();
		result->columns = input.column_ids;
		return std::move(result);
	}
	static unique_ptr<GlobalTableFunctionState> InitAllColumns(ClientContext &, TableFunctionInitInput &input) {
		auto result = make_uniq<ScanState>();
		result->columns = {0, 1, 2};
		if (input.bind_data->Cast<Data>().string_width) {
			result->columns.push_back(3);
		}
		return std::move(result);
	}
	static void Scan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
		auto &state = input.global_state->Cast<ScanState>();
		if (state.batch == 4) {
			output.SetChildCardinality(0);
			return;
		}
		for (idx_t column = 0; column < state.columns.size(); column++) {
			if (state.columns[column] == 3) {
				const auto width = input.bind_data->Cast<Data>().string_width;
				auto writer = FlatVector::Writer<string_t>(output.data[column], 3);
				for (idx_t row = 0; row < 3; row++) {
					writer.WriteValue(string_t(StringAt(width, state.batch, row)));
				}
				continue;
			}
			auto writer = FlatVector::Writer<int64_t>(output.data[column], 3);
			for (idx_t row = 0; row < 3; row++) {
				writer.WriteValue(ValueAt(state.columns[column], state.batch, row));
			}
		}
		state.batch++;
		output.SetChildCardinality(3);
	}
	static OperatorPartitionData PartitionData(ClientContext &, TableFunctionGetPartitionInput &input) {
		auto &state = input.global_state->Cast<ScanState>();
		OperatorPartitionData result(state.batch - 1);
		for (auto column : input.partition_info.partition_columns) {
			if (column >= state.columns.size() || state.columns[column] > 1 || !state.batch) {
				throw InternalException("Invalid test source partition request");
			}
			result.partition_data.emplace_back(Value::BIGINT(ValueAt(state.columns[column], state.batch - 1, 0)));
		}
		return result;
	}
	struct Checks : ClientContextState {
		std::function<void()> on_request;
		bool interrupt = false;
		vector<vector<column_t>> requests;
	};
	static TablePartitionInfo Info(ClientContext &context, TableFunctionPartitionInput &input) {
		auto checks = context.GetContext().GetRegisteredState().Get<Checks>("cbo-partition-checks");
		if (checks) {
			checks->requests.push_back(input.partition_ids);
			if (checks->on_request) {
				checks->on_request();
			}
			if (checks->interrupt) {
				context.Interrupt();
			}
		}
		return input.partition_ids == vector<column_t> {1} || input.partition_ids == vector<column_t> {1, 0}
		           ? TablePartitionInfo::SINGLE_VALUE_PARTITIONS
		           : TablePartitionInfo::NOT_PARTITIONED;
	}
	static void Register(Connection &con, bool pushdown, const string &name = "",
	                     OrderPreservationType order = OrderPreservationType::INSERTION_ORDER, bool batch = true,
	                     bool copy_bind_data = false) {
		con.BeginTransaction();
		TableFunction function(Identifier(name.empty() ? (pushdown ? "window_part_pp" : "window_part_np") : name), {},
		                       Scan, Bind);
		function.order_preservation_type = order;
		function.projection_pushdown = pushdown;
		function.supports_bind_data_copy = copy_bind_data;
		function.GetSignature().WithTypedKwargs(
		    "options", [](TypedKwargs &options) { options.Add("string_width", LogicalType::UBIGINT); });
		function.statistics = Statistics;
		function.get_partition_info = Info;
		function.init_global = pushdown ? Init : InitAllColumns;
		function.get_partition_data = batch ? PartitionData : nullptr;
		function.cardinality = [](ClientContext &, const FunctionData *) {
			return make_uniq<NodeStatistics>(12);
		};
		CreateTableFunctionInfo info(function);
		Catalog::GetSystemCatalog(*con.context).CreateTableFunction(*con.context, info);
		con.Commit();
	}
};
} // namespace

TEST_CASE("Native sort enforcers replace source proofs with constructed operator capabilities",
          "[cbo][cbo_physical_candidates][cbo_a54_enforcer_exit]") {
	const auto quota = GENERATE(0, 100000);
	const auto partitioned = GENERATE(false, true);
	CAPTURE(quota, partitioned);
	DuckDB db(nullptr);
	Connection con(db);
	if (partitioned) {
		WindowPartitionSourceFunction::Register(con, true);
	} else {
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE enforcer_input(k INTEGER); INSERT INTO enforcer_input VALUES(3),(1),(2)"));
	}
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(partitioned ? "SELECT y FROM window_part_pp()" : "SELECT k FROM enforcer_input");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(planner.plan));
	while (memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(group)).GetOperator().type !=
	       LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(memo.GetChildGroups(memo.GetRepresentativeExpressionId(group)).size() == 1);
		group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(group))[0];
	}
	SearchBudget budget(*con.context, quota);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto source = engine.Optimize(group, required);
	REQUIRE(source.best);
	if (partitioned) {
		REQUIRE(source.best->properties.partition_source.source.IsValid());
		REQUIRE(provider.GetSingleValuePartitionColumns(*source.best, {0}, budget));
		auto partitions = required;
		partitions.single_value_partitions = {0};
		auto grouped = engine.Optimize(group, partitions);
		REQUIRE(grouped.best);
		REQUIRE(grouped.best->properties.single_value_partitions == vector<idx_t> {0});
		partitions.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_LAST, ""}};
		REQUIRE_FALSE(engine.Optimize(group, partitions).best);
	} else {
		REQUIRE(source.best->properties.sample_scan_input);
	}
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_LAST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	auto sorted = engine.Optimize(group, required);
	REQUIRE(sorted.best);
	REQUIRE(sorted.best->enforcer);
	REQUIRE_FALSE(sorted.best->properties.partition_source.source.IsValid());
	REQUIRE(sorted.best->properties.single_value_partitions.empty());
	REQUIRE_FALSE(sorted.best->properties.sample_scan_input);
	REQUIRE_FALSE(sorted.best->properties.filter_scan_input);
	REQUIRE_FALSE(sorted.best->properties.rewindability.rescan);
	REQUIRE_FALSE(sorted.best->properties.rewindability.replay);
	REQUIRE_FALSE(sorted.best->properties.rewindability.mark_restore);
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, group, *sorted.best, provider, budget, *planner.binder);
	auto physical = SealAndTranslate(*con.context, std::move(artifact));
	REQUIRE(sorted.best->properties.native_source_order ==
	        PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()));
	REQUIRE(sorted.best->properties.native_source_batch_index == physical->Root().AllSourcesSupportBatchIndex());
	REQUIRE(sorted.best->properties.native_single_source == (physical->Root().GetSources().size() == 1));
	REQUIRE(sorted.best->properties.preserve_source_order ==
	        PhysicalPlanGenerator::PreserveInsertionOrder(*con.context, physical->Root()));
	for (idx_t kind = 0; kind < 4; kind++) {
		auto unavailable = required;
		if (kind == 0) {
			unavailable.sample_scan_input = true;
		} else if (kind == 1) {
			unavailable.filter_scan_input = true;
		} else if (kind == 2) {
			unavailable.native_source_batch_index = false;
		} else {
			unavailable.native_single_source = false;
		}
		REQUIRE_FALSE(engine.Optimize(group, unavailable).best);
	}
	if (!quota) {
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("CTE native source requests retain a producer implementation that satisfies the consumer",
          "[cbo][cbo_physical_candidates][cbo_a54_cte_source_requirements]") {
	const auto quota = GENERATE(0, 200000);
	const auto source_case = GENERATE(0, 1, 2, 3);
	CAPTURE(quota, source_case);
	const auto producer_order =
	    source_case == 3 ? OrderPreservationType::INSERTION_ORDER : OrderPreservationType::FIXED_ORDER;
	const auto order =
	    source_case == 1 || source_case == 2 ? OrderPreservationType::FIXED_ORDER : OrderPreservationType::NO_ORDER;
	const bool batch = source_case == 1;
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true, "cte_source_capabilities", producer_order, true, true);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=" + std::to_string(source_case == 2 ? 1 : 2) +
	              "; SET preserve_insertion_order=" + string(source_case == 3 ? "false" : "true") +
	              "; CREATE TABLE cte_source_rhs(k BIGINT); INSERT INTO cte_source_rhs VALUES(0),(1),(2),(3)"));
	const string producer_sql = "SELECT a.y k,a.z v FROM cte_source_capabilities() a "
	                            "JOIN cte_source_rhs b ON a.y=b.k";
	const string sql = "WITH q AS MATERIALIZED (" + producer_sql + ") SELECT k,v FROM q";
	auto expected = con.Query("SELECT k::BIGINT k,v::BIGINT v FROM (VALUES (0,0),(0,1),(0,2),(1,3),(1,4),(1,5),"
	                          "(2,6),(2,7),(2,8),(3,9),(3,10),(3,11)) t(k,v)");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(producer_sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		const auto standalone_order = source_case == 0 ? OrderPreservationType::NO_ORDER : producer_order;
		const bool standalone_batch = source_case != 0;
		required.native_source_order = standalone_order;
		required.native_source_batch_index = standalone_batch;
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		REQUIRE(result.best->properties.native_source_order == standalone_order);
		REQUIRE(result.best->properties.native_source_batch_index == standalone_batch);
		auto artifact =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto physical = SealAndTranslate(*con.context, std::move(artifact));
		REQUIRE(PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()) == standalone_order);
		REQUIRE(physical->Root().AllSourcesSupportBatchIndex() == standalone_batch);
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	optional_ptr<PhysicalOperator> fixed;
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.native_source_order = order;
		required.native_source_batch_index = batch;
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		REQUIRE(result.best->properties.native_source_order == order);
		REQUIRE(result.best->properties.native_source_batch_index == batch);
		REQUIRE(result.best->properties.order.keys.empty());
		auto artifact =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto physical = SealAndTranslate(*con.context, std::move(artifact));
		REQUIRE(PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()) == order);
		REQUIRE(physical->Root().AllSourcesSupportBatchIndex() == batch);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = std::move(physical);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		REQUIRE_FALSE(owner.properties.always_require_rebind);
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->GetNames() == expected->GetNames());
		REQUIRE(result->Collection().Count() == 12);
		vector<bool> seen(12, false);
		for (idx_t row = 0; row < 12; row++) {
			auto value = result->Collection().GetValue(1, row).GetValue<int64_t>();
			REQUIRE(value >= 0);
			REQUIRE(value < 12);
			const auto position = idx_t(value);
			REQUIRE_FALSE(seen[position]);
			seen[position] = true;
			for (idx_t col = 0; col < 2; col++) {
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                               expected->Collection().GetValue(col, position)));
			}
		}
	}
	config.get_result_collector = nullptr;
	REQUIRE(collections == 3);
}

TEST_CASE("Partitioned aggregate eligibility follows prepared native function metadata",
          "[cbo][cbo_a5_partitioned_metadata]") {
	const auto pushdown = GENERATE(false, true);
	const auto known_nonnull = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(pushdown, known_nonnull, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=false"));
	WindowPartitionSourceFunction::Register(con, pushdown);
	const string sql =
	    string("SELECT y,count(z) FROM ") + (pushdown ? "window_part_pp()" : "window_part_np()") + " GROUP BY y";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() == 4);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(planner.plan->children.size() == 1);
	auto aggregate_plan = std::move(planner.plan->children[0]);
	planner.plan = std::move(aggregate_plan);
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	REQUIRE(planner.plan->expressions.size() == 1);
	auto &aggregate = planner.plan->expressions[0]->Cast<BoundAggregateExpression>();
	// The optional clustered kernel may be absent; native COUNT statistics can replace it with COUNT(*).
	aggregate.FunctionMutable().SetStateClusterUpdateCallback(nullptr);
	REQUIRE(aggregate.Function().HasStateUpdateCallback());
	REQUIRE(aggregate.Function().HasStatisticsCallback());
	REQUIRE_FALSE(aggregate.Function().HasStateClusterUpdateCallback());
	if (known_nonnull) {
		vector<reference<LogicalOperator>> pending {*planner.plan};
		while (!pending.empty()) {
			auto &node = pending.back().get();
			pending.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				get.function.statistics_extended = nullptr;
				get.function.statistics = [](ClientContext &, const FunctionData *, column_t) {
					auto stats = make_uniq<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::BIGINT));
					stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
					return stats;
				};
			}
			for (auto &child : node.children) {
				pending.emplace_back(*child);
			}
		}
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchBudget preparation_budget(*con.context, 100000);
	auto candidates = CollectCandidatesForTest(provider, memo, root, required, {}, preparation_budget);
	REQUIRE(candidates.complete);
	idx_t descriptors = 0;
	for (const auto &candidate : candidates.candidates) {
		descriptors +=
		    provider.GetParameters(candidate).implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE;
	}
	CHECK(descriptors == 1);
	SearchEngine engine(memo, statistics, budget, provider);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	const auto &context = engine.GetOptimizationContext(OptimizationContextId(0));
	REQUIRE(context.key->group == root);
	shared_ptr<const CostContext> partitioned;
	for (const auto &record : context.cost_contexts) {
		if (record->IsExecutable() &&
		    provider.GetParameters(*record).implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
			partitioned = record;
		}
	}
	CHECK(bool(partitioned) == (known_nonnull && limit));
	auto chosen = partitioned ? partitioned : selected.best;
	if (partitioned) {
		CHECK(selected.best->cost.total <= partitioned->cost.total);
		const auto &input = partitioned->input;
		REQUIRE(input.aggregate_state_work);
		const auto &state_work = *input.aggregate_state_work;
		const auto groups = input.output.local_rows;
		REQUIRE(groups > 0);
		CHECK(state_work.initialize_states == 2 * groups);
		CHECK(state_work.combine_states == groups);
		CHECK(state_work.finalize_states == groups);
		CHECK(partitioned->cost.total - partitioned->cost.startup == Approx(groups));
	}
	const auto &recipe = provider.GetParameters(*chosen);
	REQUIRE(recipe.AggregateProgram().expressions);
	auto program = recipe.AggregateProgram().expressions->Copy();
	REQUIRE(program.size() == 1);
	const auto &function = program[0]->Cast<BoundAggregateExpression>().Function();
	CHECK(function.GetName() == Identifier(known_nonnull ? "count_star" : "count"));
	CHECK(function.HasStateClusterUpdateCallback() == known_nonnull);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			CHECK(result.Collection().GetValue(1, row) == Value::BIGINT(3));
			rows.push_back(result.Collection().GetValue(0, row).ToString() + ":" +
			               result.Collection().GetValue(1, row).ToString());
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	const auto expected_rows = tuples(*expected);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_rows);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native aggregate recipes prepare ordered wrappers before eligibility and costing",
          "[cbo][cbo_a5_sorted_preparation]") {
	const auto shape = GENERATE(idx_t(0), idx_t(1), idx_t(2));
	const auto pushdown = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(shape, pushdown, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=false"));
	WindowPartitionSourceFunction::Register(con, pushdown);
	const string source = pushdown ? "window_part_pp()" : "window_part_np()";
	const string sql = shape == 2 ? "SELECT list(z ORDER BY z DESC) FROM " + source
	                              : "SELECT y,list(z ORDER BY " + string(shape == 1 ? "y" : "z") + " DESC) FROM " +
	                                    source + " GROUP BY y";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto aggregate = std::move(planner.plan->children[0]);
	planner.plan = std::move(aggregate);
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	shared_ptr<const CostContext> partitioned;
	shared_ptr<const CostContext> fallback;
	for (const auto &record : engine.GetOptimizationContext(OptimizationContextId(0)).cost_contexts) {
		if (!record->IsExecutable()) {
			continue;
		}
		const auto &recipe = provider.GetParameters(*record);
		REQUIRE(recipe.AggregateProgram().expressions);
		auto program = recipe.AggregateProgram().expressions->Copy();
		REQUIRE(program.size() == 1);
		const auto &expression = program[0]->Cast<BoundAggregateExpression>();
		CHECK_FALSE(expression.GetOrderBys());
		CHECK(expression.Function().HasStateClusterUpdateCallback() == (shape == 1));
		if (recipe.implementation == NativePhysicalImplementation::PARTITIONED_AGGREGATE) {
			partitioned = record;
		} else if (recipe.implementation == NativePhysicalImplementation::HASH_AGGREGATE ||
		           recipe.implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE) {
			fallback = record;
		}
	}
	CHECK(bool(partitioned) == (shape == 1 && limit));
	auto chosen = partitioned && shape == 1 ? partitioned : fallback;
	REQUIRE(chosen);
	CHECK(result.best->cost.total <= chosen->cost.total);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen, provider, budget, *planner.binder);
	owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto tuples = [shape](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			string tuple;
			for (idx_t col = 0; col < result.ColumnCount(); col++) {
				auto value = result.Collection().GetValue(col, row);
				string field;
				if (shape == 1 && col == 1) {
					vector<string> elements;
					for (auto &element : ListValue::GetChildren(value)) {
						elements.push_back(element.ToString());
					}
					std::sort(elements.begin(), elements.end());
					for (auto &element : elements) {
						field += std::to_string(element.size()) + ":" + element;
					}
				} else {
					field = value.ToString();
				}
				tuple += std::to_string(field.size()) + ":" + field;
			}
			rows.push_back(std::move(tuple));
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	const auto expected_rows = tuples(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_rows);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native logical partition metadata matches physical source column normalization",
          "[cbo][cbo_window_partition_source]") {
	const auto pushdown = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, pushdown);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(string("SELECT y FROM ") + (pushdown ? "window_part_pp()" : "window_part_np()"));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	optional_ptr<LogicalOperator> node = *planner.plan;
	while (node->type != LogicalOperatorType::LOGICAL_GET) {
		REQUIRE(node->children.size() == 1);
		node = *node->children[0];
	}
	auto &get = node->Cast<LogicalGet>();
	REQUIRE(get.GetColumnIds().size() == 1);
	REQUIRE(get.GetColumnIds()[0].GetPrimaryIndex() == 1);
	REQUIRE(PhysicalPlanGenerator::HasSingleValuePartitions(*con.context, get, {0}));
	vector<column_t> logical_columns;
	REQUIRE(PhysicalPlanGenerator::HasSingleValuePartitions(*con.context, get, {0}, logical_columns));
	REQUIRE(logical_columns == vector<column_t> {pushdown ? 0U : 1U});
	PhysicalPlanGenerator generator(*con.context);
	auto physical = generator.Plan(std::move(planner.plan));
	vector<unique_ptr<Expression>> partitions;
	partitions.push_back(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0));
	vector<column_t> physical_columns;
	REQUIRE(
	    PhysicalPlanGenerator::HasSingleValuePartitions(*con.context, partitions, physical->Root(), physical_columns));
	REQUIRE(physical_columns == logical_columns);
	con.Rollback();
}

TEST_CASE("CBO partition source descriptors answer every ordered key vector on selected recipes",
          "[cbo][cbo_window_partition_source]") {
	const auto pushdown = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, pushdown);
	con.BeginTransaction();
	const string function = pushdown ? "window_part_pp()" : "window_part_np()";
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT y AS p,x AS q,x+1 AS computed FROM " + function + " WHERE y>0");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.best->properties.partition_source.source.IsValid());
	auto year = provider.GetSingleValuePartitionColumns(*result.best, {0}, budget);
	REQUIRE(year);
	REQUIRE(*year == vector<column_t> {pushdown ? 0U : 1U});
	REQUIRE_FALSE(provider.GetSingleValuePartitionColumns(*result.best, {1}, budget));
	REQUIRE_FALSE(provider.GetSingleValuePartitionColumns(*result.best, {2}, budget));
	auto pair = provider.GetSingleValuePartitionColumns(*result.best, {0, 1}, budget);
	REQUIRE(pair);
	REQUIRE(*pair == (pushdown ? vector<column_t> {0, 1} : vector<column_t> {1, 0}));
	REQUIRE_FALSE(provider.GetSingleValuePartitionColumns(*result.best, {1, 0}, budget));
	REQUIRE_FALSE(provider.GetSingleValuePartitionColumns(*result.best, {0, 0}, budget));
	REQUIRE(budget.GetConsumedWork() == 0);
	memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(999)));
	REQUIRE_THROWS_WITH(provider.GetSingleValuePartitionColumns(*result.best, {0}, budget), Catch::Contains("Stale"));
	con.Rollback();
}

static FinalizedCandidate ResumeSelectedFinalization(SearchCandidate &candidate, const CostContext &owner,
                                                     SearchBudget &budget, idx_t total,
                                                     const FinalizedCandidate &serial) {
	const auto start = budget.GetConsumedWork();
	optional<FinalizedCandidate> resumed;
	for (idx_t i = 0; i < total; i++) {
		SearchBudget::WorkScope slice(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		resumed = candidate.pricing.Evaluate(owner, budget, false);
		if (resumed) {
			break;
		}
		REQUIRE(slice.IsSearchStopped());
	}
	REQUIRE(resumed);
	CHECK(budget.GetConsumedWork() - start == total);
	CHECK(resumed->properties == serial.properties);
	return std::move(*resumed);
}

struct HashStateCalls : AggregateFunctionInfo {
	optional_ptr<ClientContext> interrupt;
	aggregate_size_t original = nullptr;
	idx_t calls = 0;

	static idx_t Size(AggregateStateInput &input) {
		auto &self = input.function.GetExtraFunctionInfo().Cast<HashStateCalls>();
		self.calls++;
		if (self.interrupt) {
			self.interrupt->Interrupt();
		}
		return self.original(input);
	}
};

struct HashPartitionCalls : ClientContextState {
	table_function_get_partition_stats_bounded_t original = nullptr;
	idx_t calls = 0;
	idx_t steps = 0;
	idx_t interrupt_at = 0;

	static optional<vector<PartitionStatistics>> Capture(ClientContext &context, GetPartitionStatsInput &input,
	                                                     idx_t limit, const std::function<void()> &checkpoint) {
		auto self = context.GetContext().GetRegisteredState().Get<HashPartitionCalls>("cbo-hash-partitions");
		REQUIRE(self);
		self->calls++;
		return self->original(context, input, limit, [&]() {
			if (++self->steps == self->interrupt_at) {
				context.Interrupt();
			}
			checkpoint();
		});
	}
};

TEST_CASE("CBO selected hash layouts release transaction partitions across stops and interrupts",
          "[cbo][cbo_native_physical][cbo_txn_hash_resume]") {
	const auto shape = GENERATE(0, 1, 2);
	CAPTURE(shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET perfect_ht_threshold=0; "
	                          "CREATE TABLE txn_keys AS SELECT (i%101)::INTEGER k,i FROM range(245760) t(i)"));
	con.BeginTransaction();
	REQUIRE_NO_FAIL(con.Query("INSERT INTO txn_keys SELECT i%101,i FROM range(4096) t(i)"));
	const vector<string> queries {"SELECT k,sum(i) FROM txn_keys GROUP BY k",
	                              "SELECT k,sum(i) FROM txn_keys GROUP BY GROUPING SETS ((k),())",
	                              "SELECT sum(DISTINCT i) FROM txn_keys"};
	Parser parser(*con.context);
	parser.ParseQuery(queries[shape]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto root = std::move(planner.plan);
	while (root->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(root->children.size() == 1);
		auto child = std::move(root->children[0]);
		root = std::move(child);
	}
	REQUIRE(root->expressions.size() == 1);
	auto &function = root->expressions.front()->Cast<BoundAggregateExpression>().FunctionMutable();
	auto sizes = make_shared_ptr<HashStateCalls>();
	sizes->original = function.GetStateSizeCallback();
	REQUIRE(sizes->original);
	function.SetStatisticsCallback(nullptr);
	function.SetExtraFunctionInfo(sizes);
	function.SetStateSizeCallback(HashStateCalls::Size);
	auto &get = root->children.at(0)->Cast<LogicalGet>();
	auto &table = get.GetTable()->Cast<DuckTableEntry>().GetStorage();
	auto storage = LocalStorage::Get(*con.context, table.GetAttached()).GetStorage(table);
	REQUIRE(storage);
	auto partitions = make_shared_ptr<HashPartitionCalls>();
	partitions->original = get.function.get_partition_stats_bounded;
	REQUIRE(partitions->original);
	con.context->GetContext().GetRegisteredState().Insert("cbo-hash-partitions", partitions);
	get.function.get_partition_stats_bounded = HashPartitionCalls::Capture;
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(root));
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.best);
	auto &owner = *result.best;
	auto candidate = FirstSeedForTest(provider, group, required, owner.key->environment, budget);
	REQUIRE(candidate);
	REQUIRE(candidate->pricing);
	auto reset = [&]() {
		partitions->calls = partitions->steps = partitions->interrupt_at = 0;
		sizes->calls = 0;
	};
	reset();
	const auto start = budget.GetConsumedWork();
	auto serial = candidate->pricing.Evaluate(owner, budget, false);
	REQUIRE(serial);
	const auto total = budget.GetConsumedWork() - start;
	CHECK(sizes->calls == 1);
	REQUIRE(partitions->calls == (shape == 0 ? 1 : 0));
	const auto steps = partitions->steps;
	REQUIRE(storage->flush_lock.TryGetExclusiveLock());
	auto resume = [&]() -> optional<FinalizedCandidate> {
		for (idx_t i = 0; i < total; i++) {
			SearchBudget::WorkScope stage(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
			auto resumed = candidate->pricing.Evaluate(owner, budget, false);
			REQUIRE(storage->flush_lock.TryGetExclusiveLock());
			if (resumed) {
				return resumed;
			}
			REQUIRE(stage.IsSearchStopped());
		}
		return nullopt;
	};
	reset();
	sizes->interrupt = *con.context;
	REQUIRE_THROWS_WITH(resume(), Catch::Contains("Interrupted!"));
	con.context->ClearInterrupt();
	sizes->interrupt = nullptr;
	CHECK(sizes->calls == 1);
	CHECK(partitions->calls == 0);
	REQUIRE(storage->flush_lock.TryGetExclusiveLock());
	if (!shape) {
		REQUIRE(steps == 3);
		for (idx_t stop : {1, 2, 3}) {
			reset();
			partitions->interrupt_at = stop;
			REQUIRE_THROWS_WITH(resume(), Catch::Contains("Interrupted!"));
			con.context->ClearInterrupt();
			REQUIRE(storage->flush_lock.TryGetExclusiveLock());
			CHECK(partitions->calls == 1);
			CHECK(partitions->steps == stop);
		}
	}
	reset();
	const auto retry = budget.GetConsumedWork();
	auto resumed = resume();
	REQUIRE(resumed);
	CHECK(budget.GetConsumedWork() - retry == total);
	CHECK(sizes->calls == 1);
	CHECK(partitions->calls == (shape == 0 ? 1 : 0));
	CHECK(partitions->steps == steps);
	CHECK(resumed->properties == serial->properties);
	CHECK(resumed->cost.aggregate_memory_bytes == serial->cost.aggregate_memory_bytes);
	CHECK(resumed->cost.group_state_bytes == serial->cost.group_state_bytes);
	const auto cost =
	    NativeCostModel().Estimate(resumed->cost, owner.key->environment.resources, {owner.children[0]->cost});
	CHECK(cost.total == owner.cost.total);
	CHECK(cost.startup == owner.cost.startup);
	CHECK(cost.peak_memory_bytes == owner.cost.peak_memory_bytes);
	con.context->GetContext().GetRegisteredState().Remove("cbo-hash-partitions");
	con.Rollback();
}

TEST_CASE("CBO ungrouped cost resumes repeated arguments and inline filters without replaying metadata",
          "[cbo][cbo_native_physical][cbo_aggregate_cost_resume]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE inputs AS SELECT i, repeat('X',i+1) s FROM range(32) t(i)"));
	auto metadata = make_shared_ptr<NativeWindowMetadataRows>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-window-rows", metadata);
	con.BeginTransaction();
	const string sql = "SELECT sum(length(lower(s))) FILTER (WHERE i%3=1), "
	                   "max(length(lower(s))) FILTER (WHERE i%3=1), sum(i+2), avg(i+2) FROM inputs";
	CheckSelectedCostResume(con, sql, false, {});
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto root = std::move(planner.plan);
	while (root->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(root->children.size() == 1);
		auto child = std::move(root->children[0]);
		root = std::move(child);
	}
	REQUIRE(root->expressions.size() == 4);
	for (auto &expr : root->expressions) {
		expr->Cast<BoundAggregateExpression>().FunctionMutable().SetStatisticsCallback(
		    NativeWindowMetadataRows::Statistics);
	}
	Memo memo;
	auto group = memo.InsertLogicalPlan(std::move(root));
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.best);
	auto &owner = *result.best;
	REQUIRE(owner.input.operation == CostOperation::UNGROUPED_AGGREGATE);
	auto candidate = FirstSeedForTest(provider, group, required, owner.key->environment, budget);
	REQUIRE(candidate);
	REQUIRE(candidate->pricing);
	metadata->rows.clear();
	const auto start = budget.GetConsumedWork();
	auto serial = candidate->pricing.Evaluate(owner, budget, false);
	REQUIRE(serial);
	const auto total = budget.GetConsumedWork() - start;
	REQUIRE(metadata->rows == vector<idx_t> {32, 32, 32, 32});
	metadata->rows.clear();
	auto resumed = ResumeSelectedFinalization(*candidate, owner, budget, total, *serial);
	CHECK(metadata->rows == vector<idx_t> {32, 32, 32, 32});
	CHECK(resumed.cost.extra_cpu_work == serial->cost.extra_cpu_work);
	CHECK(resumed.cost.group_state_bytes == serial->cost.group_state_bytes);
	REQUIRE(resumed.cost.aggregate_state_work);
	REQUIRE(serial->cost.aggregate_state_work);
	CHECK(resumed.cost.aggregate_state_work->update_rows == serial->cost.aggregate_state_work->update_rows);
	const auto cost =
	    NativeCostModel().Estimate(resumed.cost, owner.key->environment.resources, {owner.children[0]->cost});
	CHECK(cost.total == owner.cost.total);
	con.context->GetContext().GetRegisteredState().Remove("cbo-window-rows");
	con.Rollback();
}

TEST_CASE("CBO small cross product batches survive staged CTE costing",
          "[cbo][cbo_native_physical][cbo_cte_small_batches]") {
	const auto prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	const auto shape = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8);
	const string cross = "SELECT a.i+b.j AS k FROM range(67) a(i),range(512) b(j)";
	const vector<string> sources {
	    cross,
	    cross + " LIMIT 32769 OFFSET 512",
	    cross + " UNION ALL " + cross,
	    "SELECT i AS k FROM range(19) t(i) UNION ALL " + cross + " UNION ALL " + cross + " LIMIT 60000 OFFSET 19",
	    "SELECT i AS k FROM range(63) l(i),range(2108) r(j)",
	    "SELECT i AS k FROM (SELECT i FROM range(100) t(i) LIMIT 31) l,range(4608) r(j)",
	    "SELECT i AS k FROM (SELECT i FROM range(19) l(i),range(4) r(j) LIMIT 76) p,range(2560) b(k)",
	    "SELECT i AS k FROM (SELECT i FROM (SELECT i FROM range(19) l(i),range(4) r(j) LIMIT 76) p,"
	    "range(2560) b(k) LIMIT 106978 OFFSET 87569) q0,range(3) s(x)",
	    "SELECT i AS k FROM (SELECT i FROM (SELECT i FROM range(2) l(i),range(2) r(j)) p,"
	    "range(2051) b(k)) q0,range(2053) s(x) LIMIT 65536 OFFSET 8415233"};
	CheckSelectedCostResume(con,
	                        "WITH q AS MATERIALIZED (" + sources[shape] + ") SELECT k FROM q LIMIT 1 OFFSET " +
	                            to_string(shape < 4 || shape == 8 ? 16384 : 129024),
	                        prune, {});
	con.Rollback();
}

TEST_CASE("CBO buffered and mixed CTE plans resume without changing the candidate costs",
          "[cbo][cbo_native_physical][cbo_cte_buffered_resume]") {
	const auto prune = GENERATE(false, true);
	const auto shape = GENERATE(0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19);
	const auto threads = GENERATE(1, 2);
	CAPTURE(prune, shape, threads);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=" + to_string(threads) + "; CREATE TABLE numbers AS SELECT i FROM range(131072) t(i)"));
	con.BeginTransaction();
	const string prefix = "WITH q AS MATERIALIZED (SELECT i FROM numbers) ";
	const vector<string> bodies {
	    "SELECT i FROM q LIMIT 3",
	    "(SELECT i FROM q LIMIT 1) UNION ALL (SELECT i FROM q LIMIT 2049)",
	    "(SELECT i FROM q LIMIT 3) UNION ALL SELECT i FROM q",
	    "SELECT a.n,b.i FROM (SELECT sum(i) n FROM q WHERE i%2=0) a,(SELECT i FROM q LIMIT 1) b",
	    "SELECT i FROM q LIMIT 1 OFFSET 65536",
	    "(SELECT i FROM q LIMIT 65537) UNION ALL SELECT i FROM q",
	    "SELECT a.i,b.i FROM (SELECT i FROM q LIMIT 1 OFFSET 65536) a,(SELECT i FROM q LIMIT 1) b",
	    "SELECT a.i,b.i,c.i FROM (SELECT i FROM q LIMIT 1 OFFSET 65536) a CROSS JOIN "
	    "(SELECT i FROM q LIMIT 2) b CROSS JOIN (SELECT i FROM q LIMIT 1) c",
	    "SELECT a.i,b.i,c.i FROM (SELECT i FROM q LIMIT 1 OFFSET 65536) a CROSS JOIN "
	    "((SELECT i FROM q LIMIT 2) b CROSS JOIN (SELECT i FROM q LIMIT 1) c)",
	    "(SELECT i FROM q LIMIT 1) UNION ALL (SELECT i FROM q LIMIT 2) UNION ALL (SELECT i FROM q LIMIT 3)",
	    "(SELECT i FROM q LIMIT 1) UNION ALL (SELECT i FROM q LIMIT 2) UNION ALL SELECT i FROM q",
	    "SELECT a.i,b.i FROM (SELECT i FROM q LIMIT 4096) a JOIN (SELECT i FROM q LIMIT 4096) b ON a.i=b.i",
	    "SELECT a.i,b.i FROM (SELECT i FROM q LIMIT 1) a JOIN (SELECT i FROM q LIMIT 1 OFFSET 65536) b ON a.i<>b.i",
	    "SELECT i%4,count(*) FROM q GROUP BY i%4 UNION ALL SELECT i,1::BIGINT FROM q",
	    "SELECT i%4,count(*) FROM q GROUP BY i%4 UNION ALL SELECT i%4,count(*) FROM (SELECT i+1 i FROM q) p GROUP BY "
	    "i%4",
	    "SELECT i FROM q",
	    "SELECT i FROM q WHERE i<5",
	    "SELECT i,j FROM (SELECT i FROM q LIMIT 1) a CROSS JOIN range(1) t(j)",
	    "SELECT i,j FROM range(1) t(j) CROSS JOIN (SELECT i FROM q LIMIT 1) a",
	    "SELECT a.i,b.i FROM (SELECT i FROM q LIMIT 1) a CROSS JOIN "
	    "((SELECT i FROM q LIMIT 1) b CROSS JOIN range(1) t(j))"};
	CheckSelectedCostResume(con, prefix + bodies[shape], prune, {});
	con.Rollback();
}

TEST_CASE("CBO resumes independent and dependent CTE producer chains",
          "[cbo][cbo_native_physical][cbo_cte_buffered_resume]") {
	const bool prune = GENERATE(false, true);
	const bool dependent = GENERATE(false, true);
	CAPTURE(prune, dependent);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	const string source = dependent ? "a" : "range(8192) t(i)";
	const string sql = "WITH a AS MATERIALIZED (SELECT i FROM range(131072) t(i)), "
	                   "b AS MATERIALIZED (SELECT i FROM " +
	                   source +
	                   "), c AS MATERIALIZED (SELECT i FROM b) "
	                   "SELECT l.i,r.i FROM (SELECT i FROM a LIMIT 1) l CROSS JOIN "
	                   "(SELECT i FROM c LIMIT 1 OFFSET 2048) r";
	CheckSelectedCostResume(con, sql, prune, {});
	con.Rollback();
}

TEST_CASE("CBO resumes cross product delivery across unequal batches and UNION ALL inputs",
          "[cbo][cbo_native_physical][cbo_cte_nested_cross][cbo_cte_uneven_batches]") {
	const auto prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	const string sql = "WITH q AS MATERIALIZED (SELECT l.i FROM "
	                   "(SELECT i FROM range(256) t(i), range(3) u(j) UNION ALL "
	                   "SELECT i FROM range(512) t(i), range(67) u(j)) l, range(2) r(k)) "
	                   "SELECT i FROM q LIMIT 1 OFFSET 17920";
	CheckSelectedCostResume(con, sql, prune, {});
	CheckSelectedCostResume(con,
	                        "WITH q AS MATERIALIZED (SELECT i FROM (SELECT i FROM range(512) t(i), "
	                        "range(67) u(j) LIMIT 16640 OFFSET 128) l, range(2) r(k) LIMIT 30000 OFFSET 1) "
	                        "SELECT i FROM q LIMIT 1 OFFSET 16127",
	                        prune, {});
	con.Rollback();
}

TEST_CASE("CBO resumes uncached CTE producer layouts and guards the operator cache setting",
          "[cbo][cbo_native_physical][cbo_cte_cache_batches]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	con.BeginTransaction();
	CheckSelectedCostResume(con,
	                        "WITH q AS MATERIALIZED (SELECT i FROM range(7) t(i) UNION ALL "
	                        "SELECT i FROM range(63) t(i), range(61) u(j) LIMIT 3500 OFFSET 12) "
	                        "SELECT i FROM q LIMIT 1",
	                        prune, {});
	Memo memo;
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	Settings::Set<EnableCachingOperatorsSetting>(*con.context, SetScope::LOCAL, Value::BOOLEAN(false));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("operator caching policy changed"));
	con.Rollback();
}

TEST_CASE("CBO resumes mixed cached and early stopping cross product pipelines",
          "[cbo][cbo_native_physical][cbo_cte_mixed_cache]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	con.BeginTransaction();
	CheckSelectedCostResume(con,
	                        "WITH q AS MATERIALIZED (SELECT i FROM ((SELECT i FROM range(100) t(i) LIMIT 63) "
	                        "UNION ALL SELECT i FROM range(2108) t(i)) l, range(63) r(j)) "
	                        "SELECT i FROM q LIMIT 1 OFFSET 3969",
	                        prune, {});
	con.Rollback();
}

TEST_CASE("CBO resumes the cross product cache check through a late nested column",
          "[cbo][cbo_native_physical][cbo_cte_cache_types]") {
	const bool prune = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	con.BeginTransaction();
	string columns;
	for (idx_t i = 0; i < 17; i++) {
		columns += "i AS c" + to_string(i) + ",";
	}
	const string payload = GENERATE("struct_pack(v := [i])", "i::VARIANT", "struct_pack(v := i::VARIANT)");
	CAPTURE(prune, payload);
	const auto body =
	    "SELECT i FROM (SELECT i," + columns + payload + " AS payload FROM range(63) t(i)) a, range(61) r(k)";
	CheckSelectedCostResume(con, "WITH q AS MATERIALIZED (" + body + ") SELECT i FROM q LIMIT 1", prune, {});
	con.Rollback();
}

TEST_CASE("CBO direct CTE delivery resumes across both selected aggregate branches",
          "[cbo][cbo_native_physical][cbo_cte_delivery_resume]") {
	const auto prune = GENERATE(false, true);
	CAPTURE(prune);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE numbers AS SELECT i FROM range(8192) t(i)"));
	con.BeginTransaction();
	Memo memo;
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM numbers) "
	                   "SELECT a.n,b.n FROM (SELECT sum(i) n FROM q WHERE i%2=0) a, "
	                   "(SELECT sum(i) n FROM q WHERE i%2=1) b";
	CheckSelectedCostResume(con, sql, prune, {});
	auto root = BindCandidateQuery(con, memo, sql);
	SearchBudget budget(*con.context, 20000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, prune);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	const auto &owner = *result.best;
	REQUIRE(owner.input.cte_delivery.direct == 2);
	auto candidate = FirstSeedForTest(provider, root, required, owner.key->environment, budget);
	REQUIRE(candidate);
	REQUIRE(candidate->pricing);
	const auto start = budget.GetConsumedWork();
	auto serial = candidate->pricing.Evaluate(owner, budget, false);
	REQUIRE(serial);
	const auto total = budget.GetConsumedWork() - start;
	REQUIRE(total > 2);
	auto resumed = ResumeSelectedFinalization(*candidate, owner, budget, total, *serial);
	CHECK(resumed.cost.cte_delivery.direct == 2);
	CHECK(serial->cost.cte_delivery.direct == 2);
	const auto cost = NativeCostModel().Estimate(resumed.cost, owner.key->environment.resources,
	                                             {owner.children[0]->cost, owner.children[1]->cost});
	CHECK(cost.total == owner.cost.total);
	CHECK(cost.write_bytes == owner.children[0]->cost.write_bytes + owner.children[1]->cost.write_bytes);
	CHECK(cost.peak_memory_bytes == owner.cost.peak_memory_bytes);
	con.Rollback();
}

static FinalizedCandidate ResumeWindowFinalization(SearchCandidate &candidate, const CostContext &owner,
                                                   SearchBudget &budget, idx_t total,
                                                   const FinalizedCandidate &serial) {
	auto resumed = ResumeSelectedFinalization(candidate, owner, budget, total, serial);
	REQUIRE(resumed.cost.window_stages.size() == serial.cost.window_stages.size());
	for (idx_t i = 0; i < serial.cost.window_stages.size(); i++) {
		auto &actual = resumed.cost.window_stages[i];
		auto &expected = serial.cost.window_stages[i];
		CHECK(actual.operation == expected.operation);
		CHECK(actual.extra_cpu_work == expected.extra_cpu_work);
		CHECK(actual.fixed_memory_bytes == expected.fixed_memory_bytes);
		CHECK(actual.output.width_bytes == expected.output.width_bytes);
		CHECK(actual.output.local_rows == expected.output.local_rows);
	}
	return resumed;
}

TEST_CASE("CBO Window finalization resumes scalar frames, volatile keys and shared arguments",
          "[cbo][cbo_window_resume]") {
	const auto variant = GENERATE(0, 1, 2, 3, 4);
	const string cases[] = {
	    "sum(z) OVER (ROWS CURRENT ROW)", "sum(z) OVER (ORDER BY random())",
	    "sum(z+1) FILTER (WHERE x>0) OVER (PARTITION BY x ORDER BY y), avg(z+1) OVER (PARTITION BY x ORDER BY y)",
	    "lead(z,1,42) OVER ()",
	    "min(length(upper(lower(s)))) OVER (ORDER BY y), max(length(upper(lower(s)))) OVER (ORDER BY y)"};
	const auto &functions = cases[variant];
	CAPTURE(functions);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	WindowPartitionSourceFunction::Register(con, true);
	if (variant == 4) {
		REQUIRE_NO_FAIL(con.Query(
		    "CREATE TABLE resume_strings AS SELECT i x, i y, repeat('AbCd',64) || i::VARCHAR s FROM range(65) t(i)"));
	}
	con.BeginTransaction();
	Memo memo;
	const string source = variant == 4 ? "resume_strings" : "window_part_pp()";
	auto root = BindCandidateQuery(con, memo, "SELECT y,x," + functions + " FROM " + source);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto window = result.best;
	while (window->input.operation != CostOperation::WINDOW) {
		REQUIRE(window->children.size() == 1);
		window = window->children[0];
	}
	auto candidate =
	    FirstSeedForTest(provider, window->key->group, window->key->required, window->key->environment, budget);
	REQUIRE(candidate);
	const auto &definition = memo.GetPhysicalExpression(window->physical_expression).op;
	REQUIRE(definition);
	REQUIRE(definition->TryCast<cbo::PhysicalWindow>());
	REQUIRE(definition->CostModel());
	REQUIRE(candidate->op);
	CHECK(candidate->op->Matches(*definition));
	REQUIRE(candidate->pricing);
	const auto start = budget.GetConsumedWork();
	auto serial = candidate->pricing.Evaluate(*window, budget, false);
	REQUIRE(serial);
	auto resumed = ResumeWindowFinalization(*candidate, *window, budget, budget.GetConsumedWork() - start, *serial);
	auto program = provider.GetParameters(resumed).GetProgram<NativeWindowRecipe>()->Copy();
	if (variant == 0) {
		CHECK(program.groups.empty());
		CHECK(resumed.properties.partition_source.source.IsValid());
	}
	if (variant == 1) {
		CHECK(program.hoisted.size() == 1);
	}
	con.Rollback();
}

TEST_CASE("CBO fixed Window recipes preserve widest partition proofs with real source batches",
          "[cbo][cbo_window_partition_fixed]") {
	const auto pushdown = GENERATE(false, true);
	const auto optional_work = GENERATE(idx_t(0), idx_t(200000));
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, pushdown);
	auto checks = make_shared_ptr<WindowPartitionSourceFunction::Checks>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-partition-checks", checks);
	const string sql = "SELECT y,x,z,sum(z) OVER (PARTITION BY y) p,"
	                   "sum(z) OVER (PARTITION BY y,x) q,sum(z) OVER (PARTITION BY x) r FROM " +
	                   string(pushdown ? "window_part_pp()" : "window_part_np()");
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() == 12);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> physical_root;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, optional_work);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		idx_t partitioned = 0;
		idx_t blocking = 0;
		vector<shared_ptr<const CostContext>> pending {result.best};
		while (!pending.empty()) {
			auto selected = pending.back();
			pending.pop_back();
			auto &recipe = provider.GetParameters(*selected);
			if (recipe.implementation == NativePhysicalImplementation::WINDOW) {
				REQUIRE(recipe.GetProgram<NativeWindowRecipe>());
				auto program = recipe.GetProgram<NativeWindowRecipe>()->Copy();
				SearchBudget control(*con.context, 100000);
				auto candidate = FirstSeedForTest(provider, selected->key->group, selected->key->required,
				                                  selected->key->environment, control);
				REQUIRE(candidate);
				REQUIRE(candidate->pricing);
				checks->requests.clear();
				auto start = control.GetConsumedWork();
				auto serial = candidate->pricing.Evaluate(*selected, control, false);
				REQUIRE(serial);
				auto total = control.GetConsumedWork() - start;
				auto requests = checks->requests;
				REQUIRE(requests.size() == 3);
				checks->requests.clear();
				checks->interrupt = true;
				REQUIRE_THROWS_WITH(ResumeWindowFinalization(*candidate, *selected, control, total, *serial),
				                    Catch::Contains("Interrupted!"));
				con.context->ClearInterrupt();
				REQUIRE(checks->requests.size() == 1);
				checks->interrupt = false;
				checks->requests.clear();
				{
					SearchBudget::WorkScope stage(control, total, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
					unique_ptr<SearchBudget::WorkScope> deadline;
					checks->on_request = [&]() {
						deadline = make_uniq<SearchBudget::WorkScope>(
						    control, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH, idx_t(0));
					};
					const auto before = control.GetConsumedWork();
					for (idx_t i = 0; i < requests.size(); i++) {
						REQUIRE_FALSE(candidate->pricing.Evaluate(*selected, control, false));
						REQUIRE(deadline);
						CHECK(deadline->IsTimedOut());
						REQUIRE(checks->requests.size() == i + 1);
						deadline.reset();
					}
					checks->on_request = {};
					auto finished = candidate->pricing.Evaluate(*selected, control, false);
					REQUIRE(finished);
					CHECK(finished->properties == serial->properties);
					CHECK(control.GetConsumedWork() - before == total);
					CHECK(checks->requests == requests);
				}
				checks->requests.clear();
				auto resumed = ResumeWindowFinalization(*candidate, *selected, control, total, *serial);
				CHECK(checks->requests == requests);
				auto replay = provider.GetParameters(resumed).GetProgram<NativeWindowRecipe>()->Copy();
				REQUIRE(replay.groups.size() == program.groups.size());
				for (idx_t i = 0; i < program.groups.size(); i++) {
					CHECK(replay.groups[i].mode == program.groups[i].mode);
					CHECK(replay.groups[i].partition_columns == program.groups[i].partition_columns);
				}
				for (auto &group : program.groups) {
					if (group.mode == NativeWindowMode::PARTITIONED) {
						partitioned++;
						CHECK(group.partition_columns ==
						      (pushdown ? vector<column_t> {0, 1} : vector<column_t> {1, 0}));
					} else {
						REQUIRE(group.mode == NativeWindowMode::BLOCKING);
						blocking++;
					}
				}
			}
			for (auto &child : selected->children) {
				pending.push_back(child);
			}
		}
		CHECK(partitioned == 1);
		CHECK(blocking == 2);
		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.properties.always_require_rebind = false;
		physical_root = owner.physical_plan->Root();
		if (!optional_work) {
			REQUIRE(budget.GetConsumedWork() == 0);
		}
	}
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			string tuple;
			for (idx_t col = 0; col < result.ColumnCount(); col++) {
				auto value = result.Collection().GetValue(col, row).ToString();
				tuple += std::to_string(value.size()) + ":" + value;
			}
			values.push_back(std::move(tuple));
		}
		std::sort(values.begin(), values.end());
		return values;
	};
	auto expected_tuples = tuples(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_tuples);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("CBO source-partitioned Window prices the native sort key on each input row",
          "[cbo][cbo_window_partition_fixed]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	WindowPartitionSourceFunction::Register(con, true);

	idx_t scanned = 0;
	auto probe = LowerFun::GetFunction();
	const auto convert = probe.GetFunctionCallback();
	probe.SetName("partition_window_lower");
	probe.SetStatisticsCallback(nullptr);
	probe.SetFunctionCallback([&scanned, convert](DataChunk &args, ExpressionState &state, Vector &result) {
		scanned += args.size();
		convert(args, state, result);
	});
	CreateScalarFunctionInfo probe_info(std::move(probe));
	con.context->RegisterFunction(probe_info);

	double short_work = 0;
	for (const auto width : {4, 260}) {
		CAPTURE(width);
		const auto sql =
		    "SELECT z,row_number() OVER w,rank() OVER w FROM window_part_pp(string_width=" + to_string(width) +
		    ") WINDOW w AS (PARTITION BY y ORDER BY partition_window_lower(s))";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		const auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto window = result.best;
		while (window->input.operation != CostOperation::WINDOW) {
			REQUIRE(window->children.size() == 1);
			window = window->children[0];
		}
		const auto &recipe = provider.GetParameters(*window).GetProgram<NativeWindowRecipe>();
		REQUIRE(recipe);
		const auto program = recipe->Copy();
		REQUIRE(program.groups.size() == 1);
		REQUIRE(program.groups[0].mode == NativeWindowMode::PARTITIONED);
		REQUIRE(window->input.window_stages[0].operation == CostOperation::SORT);
		const auto work = window->input.window_stages[0].extra_cpu_work;
		SearchBudget control(*con.context, 100000);
		auto candidate =
		    FirstSeedForTest(provider, window->key->group, window->key->required, window->key->environment, control);
		REQUIRE(candidate);
		REQUIRE(candidate->pricing);
		const auto start = control.GetConsumedWork();
		auto serial = candidate->pricing.Evaluate(*window, control, false);
		REQUIRE(serial);
		auto resumed =
		    ResumeWindowFinalization(*candidate, *window, control, control.GetConsumedWork() - start, *serial);
		CHECK(resumed.cost.window_stages[0].extra_cpu_work == work);
		if (width == 4) {
			short_work = work;
		} else {
			CHECK(work - short_work == 12 * 256 / sizeof(uint64_t));
		}

		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.properties.always_require_rebind = false;
		auto &physical_root = owner.physical_plan->Root();
		con.Commit();

		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == &physical_root);
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		scanned = 0;
		auto actual = prepared->Execute();
		config.get_result_collector = nullptr;
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Collection().Count() == 12);
		CHECK(scanned == 12);
		unordered_set<int64_t> keys;
		for (idx_t row = 0; row < 12; row++) {
			const auto key = actual->Collection().GetValue(0, row).GetValue<int64_t>();
			REQUIRE(key >= 0);
			REQUIRE(key < 12);
			CHECK(keys.insert(key).second);
			const auto rank = Value::BIGINT(key % 3 + 1);
			CHECK(actual->Collection().GetValue(1, row) == rank);
			CHECK(actual->Collection().GetValue(2, row) == rank);
		}
	}
}

TEST_CASE("Local function statistics resume each expression without replaying callbacks",
          "[cbo][cbo_metadata_resume]") {
	const bool window = GENERATE(false, true);
	CAPTURE(window);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE meta_resume(i INTEGER,j INTEGER); INSERT INTO meta_resume VALUES(1,2),(2,3),(3,4)"));
	auto metadata = make_shared_ptr<NativeWindowMetadataRows>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-window-rows", metadata);
	con.BeginTransaction();
	const string over = " OVER (PARTITION BY i ORDER BY j,i ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING)";
	const string sql = window ? "SELECT sum(i+j)" + over + ",sum(j+2)" + over + " FROM meta_resume"
	                          : "SELECT sum(i+j) FILTER (WHERE j>1),sum(j+2) FROM meta_resume GROUP BY i,j";
	auto run = [&](idx_t allowance) {
		metadata->rows.clear();
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto root = std::move(planner.plan);
		const auto type =
		    window ? LogicalOperatorType::LOGICAL_WINDOW : LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		while (root->type != type) {
			REQUIRE(root->children.size() == 1);
			auto child = std::move(root->children[0]);
			root = std::move(child);
		}
		REQUIRE(root->expressions.size() == 2);
		for (auto &expr : root->expressions) {
			if (window) {
				expr->Cast<BoundWindowExpression>().AggregateFunctionMutable()->SetStatisticsCallback(
				    NativeWindowMetadataRows::Statistics);
			} else {
				expr->Cast<BoundAggregateExpression>().FunctionMutable().SetStatisticsCallback(
				    NativeWindowMetadataRows::Statistics);
			}
		}
		root->ResolveOperatorTypes();
		auto bindings = root->children[0]->GetColumnBindings();
		auto types = root->children[0]->types;
		REQUIRE_FALSE(bindings.empty());
		REQUIRE(bindings.size() == types.size());
		column_binding_map_t<unique_ptr<BaseStatistics>> supplied;
		for (idx_t i = 0; i < bindings.size(); i++) {
			auto stats = make_uniq<BaseStatistics>(BaseStatistics::CreateUnknown(types[i]));
			stats->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
			supplied.emplace(bindings[i], std::move(stats));
		}
		root->children.clear();
		idx_t visits = 0;
		idx_t left = 0;
		StatisticsPropagator propagator(*con.context, [&]() {
			if (!left) {
				throw InterruptException();
			}
			left--;
			visits++;
		});
		StatisticsPropagator::OperatorProgress cursor;
		vector<bool> nullable;
		bool complete = false;
		for (idx_t step = 0; step < 128; step++) {
			left = allowance;
			try {
				if (!step) {
					propagator.PropagateOperatorExpressions(*root, bindings, types, std::move(supplied),
					                                        make_uniq<NodeStatistics>(3), &nullable, cursor);
				} else {
					propagator.ResumeOperatorExpressions(cursor);
				}
				complete = true;
				break;
			} catch (const InterruptException &) {
				REQUIRE(left == 0);
				StatisticsPropagator other(*con.context);
				REQUIRE_THROWS_WITH(other.ResumeOperatorExpressions(cursor), Catch::Contains("continuation"));
			}
		}
		REQUIRE(complete);
		REQUIRE_THROWS_WITH(propagator.ResumeOperatorExpressions(cursor), Catch::Contains("continuation"));
		CHECK(metadata->rows == vector<idx_t> {3, 3});
		if (window) {
			for (auto &expr : root->expressions) {
				auto &bound = expr->Cast<BoundWindowExpression>();
				REQUIRE(bound.PartitionsStats().size() == 1);
				REQUIRE(bound.PartitionsStats()[0]);
				REQUIRE(bound.ExprStats().size() == 2);
				for (auto &order : bound.OrderBy()) {
					CHECK(order.stats);
				}
			}
		} else {
			REQUIRE(nullable.size() == 2);
			CHECK_FALSE(nullable[0]);
			CHECK_FALSE(nullable[1]);
		}
		return visits;
	};
	const auto serial = run(10000);
	CHECK(run(1) == serial);
	CHECK(run(3) == serial);
	con.Rollback();
}

TEST_CASE("Native aggregate metadata uses supplied opaque child bounds and writes back function changes",
          "[cbo][cbo_aggregate_metadata_local]") {
	const auto standalone = GENERATE(false, true);
	const auto conditional = GENERATE(false, true);
	const auto window = GENERATE(false, true);
	const auto known = GENERATE(false, true);
	const auto nullable = GENERATE(false, true);
	const auto distinct = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cam_local(i INTEGER); INSERT INTO cam_local VALUES(1),(2),(NULL)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string argument = conditional ? "CASE WHEN i IS NOT NULL THEN i END" : "i";
	parser.ParseQuery("SELECT count(" + string(distinct ? "DISTINCT " : "") + argument + ")" +
	                  string(window ? " OVER (ORDER BY i ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW)" : "") +
	                  " FROM cam_local");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto root = std::move(planner.plan);
	const auto type =
	    window ? LogicalOperatorType::LOGICAL_WINDOW : LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
	while (root->type != type) {
		REQUIRE(root->children.size() == 1);
		auto child = std::move(root->children[0]);
		root = std::move(child);
	}
	root->ResolveOperatorTypes();
	auto bindings = root->children[0]->GetColumnBindings();
	auto types = root->children[0]->types;
	root->children[0] = make_uniq<LogicalEmptyResult>(types, bindings);
	column_binding_map_t<unique_ptr<BaseStatistics>> supplied;
	if (known) {
		auto stats = make_uniq<BaseStatistics>(BaseStatistics::CreateUnknown(types[0]));
		stats->Set(nullable ? StatsInfo::CAN_HAVE_NULL_VALUES : StatsInfo::CANNOT_HAVE_NULL_VALUES);
		supplied.emplace(bindings[0], std::move(stats));
	}
	Optimizer optimizer(*planner.binder, *con.context);
	auto propagator =
	    standalone ? make_uniq<StatisticsPropagator>(*con.context) : make_uniq<StatisticsPropagator>(optimizer, root);
	if (standalone) {
		root->children.clear();
	}
	propagator->PropagateOperatorExpressions(*root, bindings, types, std::move(supplied), make_uniq<NodeStatistics>(3));
	const auto expected = known && !nullable && !distinct && (!conditional || standalone) ? idx_t(0) : idx_t(1);
	if (window) {
		auto &expression = root->expressions[0]->Cast<BoundWindowExpression>();
		CHECK(expression.GetChildren().size() == expected);
		CHECK(expression.AggregateFunction()->GetName() == Identifier(expected ? "count" : "count_star"));
		CHECK(expression.OrderBy().size() == 1);
		CHECK(expression.ExprStats().size() == 2);
	} else {
		auto &expression = root->expressions[0]->Cast<BoundAggregateExpression>();
		CHECK(expression.GetChildren().size() == expected);
		CHECK(expression.Function().GetName() == Identifier(expected ? "count" : "count_star"));
	}
	if (standalone) {
		CHECK(root->children.empty());
		CHECK_THROWS_WITH(propagator->PropagateStatistics(root), Catch::Contains("requires an optimizer"));
	} else {
		CHECK(root->children[0]->type == LogicalOperatorType::LOGICAL_EMPTY_RESULT);
	}
	column_binding_map_t<unique_ptr<BaseStatistics>> foreign;
	foreign.emplace(ColumnBinding(TableIndex(999), ProjectionIndex(0)),
	                make_uniq<BaseStatistics>(BaseStatistics::CreateUnknown(types[0])));
	CHECK_THROWS_WITH(propagator->PropagateOperatorExpressions(*root, bindings, types, std::move(foreign), nullptr),
	                  Catch::Contains("input binding"));
	con.Rollback();
}

TEST_CASE("CBO ordered aggregates freeze their actual wrapper state", "[cbo][cbo_aggregate_memory]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cp_ordered_memory(k INTEGER,v INTEGER); "
	                          "INSERT INTO cp_ordered_memory VALUES(1,20),(1,10),(2,40)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT k,first(v ORDER BY v) FROM cp_ordered_memory GROUP BY k");
	GroupExpressionId aggregate_expression;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
			continue;
		}
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type ==
		    LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			aggregate_expression = expression;
		}
	}
	REQUIRE(aggregate_expression.IsValid());
	auto group = memo.GetExpressionGroup(aggregate_expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto seed = FirstSeedForTest(provider, group, required, {}, budget);
	REQUIRE(seed);
	auto expressions = provider.GetParameters(*seed).AggregateProgram().expressions->Copy();
	auto logical = memo.GetOperatorSnapshot(aggregate_expression).CopyOperatorWithoutChildren();
	auto &aggregate = logical->Cast<LogicalAggregate>();
	vector<BoundAggregateExpression *> bindings;
	for (auto &expr : expressions) {
		auto &bound = expr->Cast<BoundAggregateExpression>();
		REQUIRE_FALSE(bound.GetOrderBys());
		FunctionBinder::BindSortedAggregate(*con.context, bound, aggregate.groups, aggregate.grouping_sets);
		bindings.push_back(&bound);
	}
	auto layout = RadixPartitionedHashTable::CreateLayout({LogicalType::INTEGER},
	                                                      AggregateObject::CreateAggregateObjects(bindings),
	                                                      TupleDataValidityType::CAN_HAVE_NULL_VALUES);
	auto state = AggregateStateSpilling::DescribeStateMemory(*layout);
	REQUIRE(seed->cost.group_state_bytes == double(layout->GetRowWidth()));
	REQUIRE(state.kind != AggregateStateMemoryKind::FIXED);
	REQUIRE_FALSE(seed->cost.can_spill_while_scanning);
	REQUIRE(seed->cost.can_spill == (state.kind != AggregateStateMemoryKind::UNKNOWN));
	con.Rollback();
}

TEST_CASE("Selected native source metadata matches physical source order and batch support",
          "[cbo][cbo_sample_sources]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE sc_src AS SELECT i::TINYINT AS i,i::INTEGER AS j,"
	                          "i::VARCHAR AS s FROM range(12) t(i)"));
	const vector<string> queries {"SELECT 42",
	                              "SELECT * FROM sc_src",
	                              "SELECT i FROM sc_src WHERE j>3",
	                              "SELECT i FROM sc_src ORDER BY i",
	                              "SELECT i FROM sc_src ORDER BY i LIMIT 3",
	                              "SELECT i,count(*) FROM sc_src GROUP BY i",
	                              "SELECT s,count(*) FROM sc_src GROUP BY s",
	                              "SELECT sum(j) FROM sc_src",
	                              "SELECT unnest([1,2,3])",
	                              "SELECT a.i,b.j FROM sc_src a,sc_src b",
	                              "SELECT a.i,b.j FROM sc_src a JOIN sc_src b ON a.i=b.i",
	                              "SELECT a.i,b.j FROM sc_src a LEFT JOIN sc_src b ON a.j<b.j",
	                              "SELECT a.i,b.j FROM sc_src a FULL JOIN sc_src b ON a.i=b.i",
	                              "SELECT i FROM sc_src UNION ALL SELECT i FROM sc_src",
	                              "SELECT i FROM (SELECT i FROM sc_src ORDER BY i) UNION ALL "
	                              "SELECT i FROM sc_src GROUP BY i",
	                              "SELECT i FROM sc_src GROUP BY i UNION ALL "
	                              "SELECT i FROM (SELECT i FROM sc_src ORDER BY i)",
	                              "SELECT a.i,b.i FROM sc_src a CROSS JOIN "
	                              "(SELECT i FROM sc_src ORDER BY i) b",
	                              "SELECT i FROM sc_src UNION SELECT i FROM sc_src",
	                              "SELECT i FROM sc_src EXCEPT ALL SELECT i FROM sc_src",
	                              "SELECT i FROM sc_src INTERSECT ALL SELECT i FROM sc_src",
	                              "SELECT i FROM sc_src EXCEPT SELECT i FROM sc_src",
	                              "SELECT i FROM sc_src INTERSECT SELECT i FROM sc_src",
	                              "SELECT i,row_number() OVER () FROM sc_src",
	                              "SELECT i,sum(j) OVER (ORDER BY i) FROM sc_src",
	                              "SELECT i,sum(j) OVER (PARTITION BY i) FROM sc_src",
	                              "SELECT i,sum(j) OVER (),row_number() OVER () FROM sc_src",
	                              "SELECT i,sum(j) OVER (PARTITION BY i),sum(j) OVER (ORDER BY i) FROM sc_src",
	                              ""};
	idx_t inspected = 0;
	bool batch_without_single_source = false;
	unordered_set<uint8_t> implementations;
	bool fixed_with_preservation_disabled = false;
	bool insertion_with_preservation_disabled = false;
	bool unordered_source = false;
	for (auto preserve_setting : {true, false}) {
		REQUIRE_NO_FAIL(
		    con.Query(preserve_setting ? "SET preserve_insertion_order=true" : "SET preserve_insertion_order=false"));
		for (idx_t optional_work : {idx_t(0), idx_t(1000000)}) {
			for (auto &sql : queries) {
				CAPTURE(sql, optional_work, preserve_setting);
				con.BeginTransaction();
				Parser parser(*con.context);
				parser.ParseQuery(sql.empty() ? "SELECT 42" : sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				if (sql.empty()) {
					planner.plan =
					    make_uniq<LogicalEmptyResult>(vector<LogicalType> {LogicalType::INTEGER},
					                                  vector<ColumnBinding> {ColumnBinding(
					                                      planner.binder->GenerateTableIndex(), ProjectionIndex(0))});
				}
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, optional_work);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				SearchEngine engine(memo, statistics, budget, provider);
				engine.CreateIncumbent(root, required);
				NativeRuleRegistry registry;
				RegisterNativeTopNRules(registry);
				Optimizer optimizer(*planner.binder, *con.context);
				NativeRuleSearch rules(optimizer, memo, budget, registry);
				rules.Explore();
				auto result = engine.Optimize(root, required);
				REQUIRE(result.best);
				vector<shared_ptr<const CostContext>> pending {result.best};
				while (!pending.empty()) {
					auto selected = pending.back();
					pending.pop_back();
					auto &recipe = provider.GetParameters(*selected);
					implementations.insert(static_cast<uint8_t>(recipe.implementation));
					auto version = memo.GetVersion();
					auto before = budget.GetConsumedWork();
					RandomEngine expected(123);
					RandomEngine::Get(*con.context).SetSeed(123);
					auto caps = provider.GetSourceCapabilities(*selected, budget);
					if (!selected->enforcer) {
						const auto &definition = memo.GetPhysicalExpression(selected->physical_expression).op;
						REQUIRE(definition);
						REQUIRE(definition->family == recipe.physical_operator);
						const auto contract = definition->SourceProperties();
						if (contract.routing == cbo::SourceRouting::OWN &&
						    recipe.implementation != NativePhysicalImplementation::PUBLISHED &&
						    recipe.implementation != NativePhysicalImplementation::SAMPLE &&
						    recipe.implementation != NativePhysicalImplementation::SAMPLE_SCAN &&
						    recipe.implementation != NativePhysicalImplementation::COLUMN_DATA_SCAN) {
							CHECK(contract.capabilities.source_order == caps.source_order);
							CHECK(contract.capabilities.supports_batch_index == caps.supports_batch_index);
						}
					}
					REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected.NextRandomInteger64());
					REQUIRE(memo.GetVersion() == version);
					REQUIRE(budget.GetConsumedWork() == before);
					auto group = memo.GetExpressionGroup(selected->expression);
					auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, group, *selected, provider, budget,
					                                                         *planner.binder);
					auto physical = SealAndTranslate(*con.context, std::move(artifact));
					REQUIRE(caps.source_order == PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()));
					REQUIRE(caps.supports_batch_index == physical->Root().AllSourcesSupportBatchIndex());
					REQUIRE(selected->properties.native_source_order);
					REQUIRE(*selected->properties.native_source_order == caps.source_order);
					REQUIRE(selected->properties.native_source_batch_index);
					REQUIRE(*selected->properties.native_source_batch_index ==
					        physical->Root().AllSourcesSupportBatchIndex());
					REQUIRE(selected->properties.native_single_source);
					REQUIRE(*selected->properties.native_single_source == (physical->Root().GetSources().size() == 1));
					REQUIRE(selected->properties.source_batch_index == caps.supports_batch_index);
					REQUIRE(selected->properties.preserve_source_order ==
					        PhysicalPlanGenerator::PreserveInsertionOrder(*con.context, physical->Root()));
					fixed_with_preservation_disabled |= !preserve_setting &&
					                                    caps.source_order == OrderPreservationType::FIXED_ORDER &&
					                                    selected->properties.preserve_source_order;
					insertion_with_preservation_disabled |=
					    !preserve_setting && caps.source_order == OrderPreservationType::INSERTION_ORDER &&
					    !selected->properties.preserve_source_order;
					unordered_source |= caps.source_order == OrderPreservationType::NO_ORDER &&
					                    !selected->properties.preserve_source_order;
					batch_without_single_source |=
					    caps.supports_batch_index && physical->Root().GetSources().size() > 1;
					inspected++;
					for (auto &child : selected->children) {
						pending.push_back(child);
					}
				}
				auto foreign = *result.best;
				auto foreign_key = make_shared_ptr<OptimizationContextKey>(*foreign.key);
				foreign_key->implementations = 0;
				foreign.key = std::move(foreign_key);
				REQUIRE(provider.GetVersion() != 0);
				REQUIRE_THROWS_MATCHES(
				    provider.GetSourceCapabilities(foreign, budget), std::exception,
				    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale native source selection")));
				foreign = *result.best;
				auto stale_key = make_shared_ptr<OptimizationContextKey>(*foreign.key);
				stale_key->statistics = StatisticsVersion();
				foreign.key = std::move(stale_key);
				REQUIRE_FALSE(foreign.key->statistics == provider.GetStatisticsVersion());
				REQUIRE_THROWS_MATCHES(
				    provider.GetSourceCapabilities(foreign, budget), std::exception,
				    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale native source selection")));
				if (!result.best->children.empty()) {
					foreign = *result.best;
					auto child = make_shared_ptr<CostContext>(*foreign.children[0]);
					auto child_key = make_shared_ptr<OptimizationContextKey>(*child->key);
					child_key->implementations = 0;
					child->key = std::move(child_key);
					foreign.children[0] = child;
					REQUIRE_THROWS_MATCHES(
					    provider.GetSourceCapabilities(foreign, budget), std::exception,
					    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale native source selection")));
				}
				memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(99999)));
				REQUIRE_THROWS_MATCHES(provider.GetSourceCapabilities(*result.best, budget), std::exception,
				                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Stale")));
				con.Rollback();
			}
		}
	}
	REQUIRE(inspected > 200);
	REQUIRE(fixed_with_preservation_disabled);
	REQUIRE(insertion_with_preservation_disabled);
	REQUIRE(unordered_source);
	REQUIRE(batch_without_single_source);
	for (auto implementation : {NativePhysicalImplementation::TABLE_SCAN, NativePhysicalImplementation::DUMMY_SCAN,
	                            NativePhysicalImplementation::EMPTY_RESULT, NativePhysicalImplementation::UNION_ALL,
	                            NativePhysicalImplementation::WINDOW, NativePhysicalImplementation::ORDER,
	                            NativePhysicalImplementation::HASH_AGGREGATE, NativePhysicalImplementation::HASH_JOIN,
	                            NativePhysicalImplementation::NESTED_LOOP_JOIN, NativePhysicalImplementation::TOP_N}) {
		REQUIRE(implementations.count(static_cast<uint8_t>(implementation)) == 1);
	}
}

TEST_CASE("Selected join filters use scan work without changing the estimated output",
          "[cbo][cbo_join_filter_target]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE probes AS SELECT i FROM range(10000) t(i);"
	                          "CREATE TABLE builds AS SELECT i FROM range(500) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT p.i FROM probes p JOIN builds b ON p.i=b.i");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	auto &join = planner.plan->children.at(0)->Cast<LogicalComparisonJoin>();
	auto &probe = join.children.at(0)->Cast<LogicalGet>();
	probe.SetEstimatedCardinality(200);
	const idx_t rows = GENERATE(0, 10000);
	JoinFilterPushdownOptimizer::SelectedTargets selected;
	selected.emplace(join, 0);
	selected.emplace(probe, rows);
	Optimizer optimizer(*planner.binder, *con.context);
	JoinFilterPushdownOptimizer pushdown(optimizer, selected);
	pushdown.Optimize(*planner.plan);
	REQUIRE(join.filter_pushdown);
	REQUIRE(join.filter_pushdown->probe_info.size() == 1);
	CHECK(join.filter_pushdown->probe_info.front().estimated_scan_cardinality == MaxValue<idx_t>(200, rows));
	CHECK(probe.estimated_cardinality == 200);
	con.Rollback();
}

TEST_CASE("Native search observes global settings and local overrides across version checks",
          "[cbo][cbo_source_policy]") {
	DuckDB db(nullptr);
	Connection con(db);
	Connection other(db);
	REQUIRE_NO_FAIL(other.Query("SET GLOBAL perfect_ht_threshold=10"));
	con.BeginTransaction();
	Memo memo;
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto version = provider.GetVersion();
	REQUIRE(provider.GetVersion() == version);
	REQUIRE_NO_FAIL(other.Query("SET GLOBAL perfect_ht_threshold=11"));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("perfect hash threshold changed"));
	REQUIRE_NO_FAIL(con.Query("SET SESSION perfect_ht_threshold=10"));
	REQUIRE(provider.GetVersion() == version);
	REQUIRE_NO_FAIL(con.Query("RESET SESSION perfect_ht_threshold"));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("perfect hash threshold changed"));
	REQUIRE_NO_FAIL(other.Query("SET GLOBAL perfect_ht_threshold=10"));
	REQUIRE(provider.GetVersion() == version);
	REQUIRE_NO_FAIL(con.Query("SET SESSION perfect_ht_threshold=9"));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("perfect hash threshold changed"));
	con.Rollback();
}

TEST_CASE("Native source preservation policy invalidates an existing provider", "[cbo][cbo_source_policy]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET preserve_insertion_order=true"));
	con.BeginTransaction();
	Memo memo;
	auto root = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto version = provider.GetVersion();
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	REQUIRE_NO_FAIL(con.Query("SET preserve_insertion_order=false"));
	REQUIRE_THROWS_MATCHES(provider.GetVersion(), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("order policy changed")));
	REQUIRE_THROWS_MATCHES(engine.Optimize(root, required), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("order policy changed")));
	REQUIRE_THROWS_MATCHES(provider.GetSourceCapabilities(*selected.best, budget), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("order policy changed")));
	REQUIRE_NO_FAIL(con.Query("SET preserve_insertion_order=true"));
	REQUIRE(provider.GetVersion() == version);
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("Native source requests retain more expensive capable children at zero and normal budget",
          "[cbo][cbo_source_requests]") {
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true, "cap_fast", OrderPreservationType::NO_ORDER, false);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		CAPTURE(limit);
		vector<unique_ptr<PreparedStatement>> prepared;
		vector<optional_ptr<PhysicalOperator>> roots;
		for (idx_t i = 0; i < 3; i++) {
			prepared.push_back(con.Prepare("SELECT x,y,z FROM cap_fast()"));
			REQUIRE_FALSE(prepared.back()->HasError());
		}
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery("SELECT x,y,z FROM cap_fast()");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto source = memo.InsertLogicalPlan(std::move(planner.plan));
			auto original = memo.GetRepresentativeExpressionId(source);
			auto input = memo.GetChildGroups(original)[0];
			auto bindings = memo.GetOriginalOutputBindings(input);
			auto types = memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(input)).GetOperator().types;
			vector<BoundOrderByNode> keys;
			keys.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
			                  make_uniq<BoundColumnRefExpression>(types[2], bindings[2]));
			auto order = make_uniq<LogicalOrder>(std::move(keys));
			order->children.push_back(make_uniq<LogicalEmptyResult>(types, bindings));
			order->ResolveOperatorTypes();
			NativeCandidatePlan alternative;
			auto ordered = alternative.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(order)).snapshot,
			                                         {NativeCandidateInput::ExistingGroup(input)});
			auto projection = memo.GetOperatorSnapshot(original).CopyOperatorWithoutChildren();
			projection->children.push_back(make_uniq<LogicalEmptyResult>(types, bindings));
			projection->ResolveOperatorTypes();
			alternative.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(projection)).snapshot,
			                          {NativeCandidateInput::NewExpression(ordered)});
			REQUIRE(memo.InsertEquivalentPlan(source, std::move(alternative)));
			auto source_bindings = memo.GetOriginalOutputBindings(source);
			auto parent =
			    make_uniq<LogicalProjection>(planner.binder->GenerateTableIndex(), vector<unique_ptr<Expression>> {});
			for (idx_t i = 0; i < types.size(); i++) {
				parent->expressions.push_back(make_uniq<BoundColumnRefExpression>(types[i], source_bindings[i]));
			}
			parent->children.push_back(make_uniq<LogicalEmptyResult>(types, source_bindings));
			parent->ResolveOperatorTypes();
			auto root = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(parent)).snapshot,
			                                       {source})
			                .group;
			auto no_batch = BindCandidateQuery(con, memo,
			                                   "SELECT t.x,t.y,t.z FROM (SELECT 1 AS d) a CROSS JOIN "
			                                   "(SELECT x,y,z FROM cap_fast() ORDER BY z) t");
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties unconstrained;
			unconstrained.columns = provider.GetOutputColumns(root, budget);
			auto cheap = engine.Optimize(root, unconstrained);
			REQUIRE(cheap.best);
			REQUIRE(*cheap.best->properties.native_source_order == OrderPreservationType::NO_ORDER);
			REQUIRE_FALSE(cheap.best->properties.source_batch_index);
			vector<shared_ptr<const CostContext>> selected {cheap.best};
			vector<OptimizationContextId> contexts;
			for (idx_t mask : {idx_t(1), idx_t(2), idx_t(4), idx_t(7)}) {
				auto required = unconstrained;
				required.source_batch_index = bool(mask & 1);
				required.preserve_source_order = bool(mask & 2);
				if (mask & 4) {
					required.native_source_order = OrderPreservationType::FIXED_ORDER;
				}
				auto result = engine.Optimize(root, required);
				REQUIRE(result.best);
				REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
				REQUIRE(*result.best->properties.native_source_order == OrderPreservationType::FIXED_ORDER);
				REQUIRE(result.best->properties.source_batch_index);
				if (mask & 1) {
					REQUIRE(result.best->cost.total > cheap.best->cost.total);
				}
				for (auto context : contexts) {
					REQUIRE_FALSE(result.best->context == context);
				}
				contexts.push_back(result.best->context);
				REQUIRE(engine.Optimize(root, required).best->context == result.best->context);
				if (mask == 1) {
					selected.push_back(result.best);
				}
			}
			RequiredProperties no_batch_request;
			no_batch_request.columns = provider.GetOutputColumns(no_batch, budget);
			auto no_batch_result = engine.Optimize(no_batch, no_batch_request);
			REQUIRE(no_batch_result.best);
			REQUIRE(*no_batch_result.best->properties.native_source_order == OrderPreservationType::FIXED_ORDER);
			REQUIRE_FALSE(no_batch_result.best->properties.source_batch_index);
			selected.push_back(no_batch_result.best);
			auto impossible = unconstrained;
			impossible.native_source_order = OrderPreservationType::INSERTION_ORDER;
			REQUIRE_FALSE(engine.Optimize(root, impossible).best);
			impossible.native_source_order = OrderPreservationType::NO_ORDER;
			impossible.preserve_source_order = true;
			REQUIRE_FALSE(engine.Optimize(root, impossible).best);
			for (idx_t i = 0; i < selected.size(); i++) {
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, i == 2 ? no_batch : root, *selected[i],
				                                                         provider, budget, *planner.binder);
				auto physical = SealAndTranslate(*con.context, std::move(artifact));
				REQUIRE(physical->Root().AllSourcesSupportBatchIndex() == (i == 1));
				if (i) {
					REQUIRE(PhysicalPlanGenerator::PreserveInsertionOrder(*con.context, physical->Root()));
					SampleOptions options(42);
					options.method = SampleMethod::SYSTEM_SAMPLE;
					options.is_percentage = false;
					options.sample_size = Value::BIGINT(3);
					auto sample = CreateNativeSamplePlan(
					    options, 12, true, PhysicalPlanGenerator::UseBatchIndex(*con.context, physical->Root()));
					REQUIRE(sample.limit_mode ==
					        (i == 1 ? NativeSampleLimitMode::BATCH : NativeSampleLimitMode::STREAMING_ORDERED));
				}
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared[i]->GetName()));
				owner.physical_plan = std::move(physical);
				owner.properties.always_require_rebind = false;
				roots.push_back(owner.physical_plan->Root());
			}
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
		con.Commit();
		for (idx_t i = 0; i < prepared.size(); i++) {
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				REQUIRE(&data.physical_plan->Root() == roots[i].get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto result = prepared[i]->Execute();
				REQUIRE_NO_FAIL(*result);
				REQUIRE(result->Collection().Count() == 12);
				vector<string> actual;
				for (idx_t row = 0; row < 12; row++) {
					actual.push_back(result->Collection().GetValue(0, row).ToString() + "|" +
					                 result->Collection().GetValue(1, row).ToString() + "|" +
					                 result->Collection().GetValue(2, row).ToString());
				}
				vector<string> expected {"0|0|0", "0|0|1", "0|0|2", "1|1|3", "1|1|4",  "1|1|5",
				                         "0|2|6", "0|2|7", "0|2|8", "1|3|9", "1|3|10", "1|3|11"};
				std::sort(actual.begin(), actual.end());
				std::sort(expected.begin(), expected.end());
				REQUIRE(actual == expected);
			}
			config.get_result_collector = nullptr;
		}
	}
}

TEST_CASE("Native source order requests respect the first non-insertion child", "[cbo][cbo_source_requests]") {
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true, "cap_no", OrderPreservationType::NO_ORDER, false);
	WindowPartitionSourceFunction::Register(con, true, "cap_fixed", OrderPreservationType::FIXED_ORDER, true);
	WindowPartitionSourceFunction::Register(con, true, "cap_insert", OrderPreservationType::INSERTION_ORDER, true);
	struct SourceCase {
		string sql;
		OrderPreservationType order;
		bool batch;
	};
	vector<SourceCase> cases {
	    {"SELECT x,y,z FROM cap_fixed() UNION ALL SELECT x,y,z FROM cap_no()", OrderPreservationType::FIXED_ORDER,
	     false},
	    {"SELECT x,y,z FROM cap_no() UNION ALL SELECT x,y,z FROM cap_fixed()", OrderPreservationType::NO_ORDER, false},
	    {"SELECT x,y,z FROM cap_insert() UNION ALL SELECT x,y,z FROM cap_fixed() UNION ALL SELECT x,y,z FROM cap_no()",
	     OrderPreservationType::FIXED_ORDER, false},
	    {"SELECT x,y,z FROM cap_insert() UNION ALL SELECT x,y,z FROM cap_no() UNION ALL SELECT x,y,z FROM cap_fixed()",
	     OrderPreservationType::NO_ORDER, false},
	    {"SELECT a.x,a.y,a.z FROM cap_fixed() a CROSS JOIN cap_no() b", OrderPreservationType::FIXED_ORDER, true},
	    {"SELECT a.x,a.y,a.z FROM cap_insert() a CROSS JOIN cap_no() b", OrderPreservationType::NO_ORDER, true},
	    {"SELECT x,y,z FROM cap_fixed() WHERE z>3", OrderPreservationType::FIXED_ORDER, true},
	    {"SELECT x,y,z FROM cap_fixed() LIMIT 3", OrderPreservationType::FIXED_ORDER, true},
	    {"SELECT unnest([x,y]) FROM cap_fixed()", OrderPreservationType::FIXED_ORDER, true},
	    {"SELECT x,row_number() OVER () FROM cap_no()", OrderPreservationType::NO_ORDER, false},
	    {"SELECT sum(z) OVER () FROM cap_no()", OrderPreservationType::INSERTION_ORDER, true},
	    {"SELECT sum(z) OVER (ORDER BY z) FROM cap_no()", OrderPreservationType::FIXED_ORDER, true},
	    {"SELECT sum(z) OVER (PARTITION BY y) FROM cap_fixed()", OrderPreservationType::NO_ORDER, false},
	    {"SELECT a.x FROM cap_insert() a LEFT JOIN cap_no() b ON a.z<b.z", OrderPreservationType::NO_ORDER, true},
	    {"SELECT a.x FROM cap_fixed() a FULL JOIN cap_fixed() b ON a.z<b.z", OrderPreservationType::NO_ORDER, false},
	    {"SELECT a.x FROM cap_fixed() a JOIN cap_fixed() b ON a.z=b.z", OrderPreservationType::NO_ORDER, false},
	    {"SELECT a.x FROM cap_fixed() a JOIN cap_fixed() b ON a.z=b.z", OrderPreservationType::FIXED_ORDER, true},
	    {"SELECT sum(z) FROM cap_fixed()", OrderPreservationType::INSERTION_ORDER, false},
	    {"SELECT y,count(*) FROM cap_fixed() GROUP BY y", OrderPreservationType::NO_ORDER, false},
	    {"SELECT y,count(*) FROM cap_fixed() GROUP BY y", OrderPreservationType::INSERTION_ORDER, false}};
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (auto &entry : cases) {
			CAPTURE(limit, entry.sql);
			con.BeginTransaction();
			Parser parser(*con.context);
			parser.ParseQuery(entry.sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			required.native_source_order = entry.order;
			required.preserve_source_order = entry.order != OrderPreservationType::NO_ORDER;
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			auto artifact =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto physical = SealAndTranslate(*con.context, std::move(artifact));
			REQUIRE(PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()) == entry.order);
			REQUIRE(physical->Root().AllSourcesSupportBatchIndex() == entry.batch);
			required.source_batch_index = true;
			auto batch_result = engine.Optimize(root, required);
			REQUIRE(bool(batch_result.best) == entry.batch);
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
			con.Rollback();
		}
	}
}

namespace {
void AddExactSourceOrderAlternative(Memo &memo, GroupId source, Binder &binder, bool cross) {
	auto original = memo.GetRepresentativeExpressionId(source);
	auto input = memo.GetChildGroups(original)[0];
	auto bindings = memo.GetOriginalOutputBindings(input);
	auto types = memo.GetOperatorSnapshot(original).GetChildOutputTypes()[0];
	vector<BoundOrderByNode> keys;
	keys.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
	                  make_uniq<BoundColumnRefExpression>(types[2], bindings[2]));
	auto order = make_uniq<LogicalOrder>(std::move(keys));
	order->children.push_back(make_uniq<LogicalEmptyResult>(types, bindings));
	order->ResolveOperatorTypes();
	NativeCandidatePlan candidate;
	auto child = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(order)).snapshot,
	                                     {NativeCandidateInput::ExistingGroup(input)});
	auto child_types = types;
	auto child_bindings = bindings;
	if (cross) {
		auto dummy = make_uniq<LogicalDummyScan>(binder.GenerateTableIndex());
		dummy->ResolveOperatorTypes();
		auto dummy_types = dummy->types;
		auto dummy_bindings = dummy->GetColumnBindings();
		auto dummy_id = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(dummy)).snapshot, {});
		auto product = make_uniq<LogicalCrossProduct>(make_uniq<LogicalEmptyResult>(dummy_types, dummy_bindings),
		                                              make_uniq<LogicalEmptyResult>(types, bindings));
		product->ResolveOperatorTypes();
		child_types = product->types;
		child_bindings = product->GetColumnBindings();
		child = candidate.AddExpression(
		    NativeOperatorSnapshot::CaptureOperator(std::move(product)).snapshot,
		    {NativeCandidateInput::NewExpression(dummy_id), NativeCandidateInput::NewExpression(child)});
	}
	auto projection = memo.GetOperatorSnapshot(original).CopyOperatorWithoutChildren();
	projection->children.push_back(make_uniq<LogicalEmptyResult>(child_types, child_bindings));
	projection->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(projection)).snapshot,
	                        {NativeCandidateInput::NewExpression(child)});
	REQUIRE(memo.InsertEquivalentPlan(source, std::move(candidate)));
}

GroupId AddExactSourceMultiAlternative(Memo &memo, GroupId source, Binder &binder) {
	auto original = memo.GetRepresentativeExpressionId(source);
	auto input = memo.GetChildGroups(original)[0];
	auto bindings = memo.GetOriginalOutputBindings(input);
	auto types = memo.GetOperatorSnapshot(original).GetChildOutputTypes()[0];
	vector<ColumnBinding> empty_bindings;
	auto empty_index = binder.GenerateTableIndex();
	for (idx_t i = 0; i < types.size(); i++) {
		empty_bindings.emplace_back(empty_index, ProjectionIndex(i));
	}
	NativeCandidatePlan candidate;
	auto empty_node = make_uniq<LogicalEmptyResult>(types, empty_bindings);
	empty_node->ResolveOperatorTypes();
	auto empty = candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(empty_node)).snapshot, {});
	auto combined = make_uniq<LogicalSetOperation>(
	    binder.GenerateTableIndex(), types.size(), make_uniq<LogicalEmptyResult>(types, bindings),
	    make_uniq<LogicalEmptyResult>(types, empty_bindings), LogicalOperatorType::LOGICAL_UNION, true);
	combined->ResolveOperatorTypes();
	auto union_bindings = combined->GetColumnBindings();
	auto union_id = candidate.AddExpression(
	    NativeOperatorSnapshot::CaptureOperator(std::move(combined)).snapshot,
	    {NativeCandidateInput::ExistingGroup(input), NativeCandidateInput::NewExpression(empty)});
	auto index = memo.GetOperatorSnapshot(original).GetOperator().Cast<LogicalProjection>().table_index;
	auto projection = make_uniq<LogicalProjection>(index, vector<unique_ptr<Expression>> {});
	for (idx_t i = 0; i < types.size(); i++) {
		projection->expressions.push_back(make_uniq<BoundColumnRefExpression>(types[i], union_bindings[i]));
	}
	projection->children.push_back(make_uniq<LogicalEmptyResult>(types, union_bindings));
	projection->ResolveOperatorTypes();
	candidate.AddExpression(NativeOperatorSnapshot::CaptureOperator(std::move(projection)).snapshot,
	                        {NativeCandidateInput::NewExpression(union_id)});
	auto inserted = memo.InsertEquivalentPlan(source, std::move(candidate));
	REQUIRE(inserted);
	return memo.GetChildGroups(inserted->expression)[0];
}
} // namespace

TEST_CASE("Native exact source requests retain single and batch alternatives with shared scan occurrences",
          "[cbo][cbo_source_exact]") {
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true, "exact_src", OrderPreservationType::NO_ORDER, false);
	WindowPartitionSourceFunction::Register(con, true, "exact_batch", OrderPreservationType::NO_ORDER, true);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	const string sql = "SELECT x,y,z FROM (SELECT x,y,z FROM exact_src() UNION ALL "
	                   "SELECT x,y,z FROM exact_src()) t";
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		CAPTURE(limit);
		vector<unique_ptr<PreparedStatement>> prepared;
		vector<optional_ptr<PhysicalOperator>> roots;
		for (idx_t i = 0; i < 3; i++) {
			prepared.push_back(con.Prepare(sql));
			REQUIRE_FALSE(prepared.back()->HasError());
		}
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			REQUIRE(memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(root)).GetOperator().type ==
			        LogicalOperatorType::LOGICAL_PROJECTION);
			AddExactSourceOrderAlternative(memo, root, *planner.binder, false);
			AddExactSourceOrderAlternative(memo, root, *planner.binder, true);
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties any;
			any.columns = provider.GetOutputColumns(root, budget);
			auto cheap = engine.Optimize(root, any);
			REQUIRE(cheap.best);
			REQUIRE_FALSE(cheap.best->properties.single_source);
			auto single = any;
			single.single_source = true;
			auto ordered = engine.Optimize(root, single);
			REQUIRE(ordered.best);
			REQUIRE(ordered.best->cost.total > cheap.best->cost.total);
			REQUIRE(ordered.best->properties.source_batch_index);
			auto negative = any;
			negative.native_source_order = OrderPreservationType::FIXED_ORDER;
			negative.native_source_batch_index = false;
			negative.native_single_source = true;
			auto non_batch = engine.Optimize(root, negative);
			REQUIRE(non_batch.best);
			REQUIRE(non_batch.best->cost.total > ordered.best->cost.total);
			REQUIRE_FALSE(non_batch.best->properties.source_batch_index);
			REQUIRE(non_batch.best->properties.single_source);
			REQUIRE_FALSE(non_batch.best->context == ordered.best->context);
			REQUIRE(engine.Optimize(root, negative).best->context == non_batch.best->context);
			auto multi = any;
			multi.native_single_source = false;
			multi.native_source_batch_index = false;
			auto multiple = engine.Optimize(root, multi);
			REQUIRE(multiple.best);
			REQUIRE(multiple.best->cost.total == cheap.best->cost.total);
			REQUIRE_FALSE(multiple.best->context == cheap.best->context);
			auto impossible = negative;
			impossible.native_single_source = false;
			REQUIRE_FALSE(engine.Optimize(root, impossible).best);
			vector<shared_ptr<const CostContext>> selected {cheap.best, ordered.best, non_batch.best};
			for (idx_t i = 0; i < selected.size(); i++) {
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected[i], provider, budget,
				                                                         *planner.binder);
				auto physical = SealAndTranslate(*con.context, std::move(artifact));
				REQUIRE(physical->Root().AllSourcesSupportBatchIndex() == (i == 1));
				REQUIRE((physical->Root().GetSources().size() == 1) == (i != 0));
				REQUIRE(selected[i]->properties.native_source_batch_index);
				REQUIRE(*selected[i]->properties.native_source_batch_index == (i == 1));
				REQUIRE(selected[i]->properties.native_single_source);
				REQUIRE(*selected[i]->properties.native_single_source == (i != 0));
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared[i]->GetName()));
				owner.physical_plan = std::move(physical);
				owner.properties.always_require_rebind = false;
				roots.push_back(owner.physical_plan->Root());
			}
			for (auto reversed : {false, true}) {
				auto mixed = BindCandidateQuery(
				    con, memo,
				    string("SELECT x,y,z FROM ") + (reversed ? "exact_src()" : "exact_batch()") +
				        " UNION ALL SELECT x,y,z FROM " + (reversed ? "exact_batch()" : "exact_src()"));
				SearchBudget mixed_budget(*con.context, limit);
				NativeStatisticsProvider mixed_statistics(*con.context, memo, mixed_budget);
				PhysicalSearchSession mixed_provider(*con.context, memo, mixed_statistics);
				SearchEngine mixed_engine(memo, mixed_statistics, mixed_budget, mixed_provider);
				RequiredProperties mixed_required;
				mixed_required.columns = mixed_provider.GetOutputColumns(mixed, mixed_budget);
				mixed_required.native_source_batch_index = false;
				mixed_required.native_single_source = false;
				auto mixed_result = mixed_engine.Optimize(mixed, mixed_required);
				REQUIRE(mixed_result.best);
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, mixed, *mixed_result.best,
				                                                         mixed_provider, mixed_budget, *planner.binder);
				auto physical = SealAndTranslate(*con.context, std::move(artifact));
				REQUIRE_FALSE(physical->Root().AllSourcesSupportBatchIndex());
				REQUIRE(physical->Root().GetSources().size() > 1);
				if (!limit) {
					REQUIRE(mixed_budget.GetConsumedWork() == 0);
				}
			}
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
		con.Commit();
		for (idx_t i = 0; i < prepared.size(); i++) {
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				REQUIRE(&data.physical_plan->Root() == roots[i].get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto result = prepared[i]->Execute();
				REQUIRE_NO_FAIL(*result);
				REQUIRE(result->Collection().Count() == 24);
				vector<string> actual;
				for (idx_t row = 0; row < 24; row++) {
					actual.push_back(result->Collection().GetValue(0, row).ToString() + "|" +
					                 result->Collection().GetValue(1, row).ToString() + "|" +
					                 result->Collection().GetValue(2, row).ToString());
				}
				vector<string> expected {"0|0|0", "0|0|1", "0|0|2", "1|1|3", "1|1|4",  "1|1|5",
				                         "0|2|6", "0|2|7", "0|2|8", "1|3|9", "1|3|10", "1|3|11"};
				auto copy = expected;
				expected.insert(expected.end(), copy.begin(), copy.end());
				std::sort(actual.begin(), actual.end());
				std::sort(expected.begin(), expected.end());
				REQUIRE(actual == expected);
			}
			config.get_result_collector = nullptr;
		}
	}
}

TEST_CASE("Native Window source requests retain the more expensive multiple-source child", "[cbo][cbo_source_exact]") {
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true, "exact_window", OrderPreservationType::NO_ORDER, false);
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		CAPTURE(limit);
		auto prepared = con.Prepare("SELECT x,y,z,row_number() OVER () rn FROM exact_window()");
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> fixed_root;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery("SELECT x,y,z FROM exact_window()");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto source = memo.InsertLogicalPlan(std::move(planner.plan));
			auto multi_group = AddExactSourceMultiAlternative(memo, source, *planner.binder);
			Parser window_parser(*con.context);
			window_parser.ParseQuery("SELECT row_number() OVER () FROM exact_window()");
			Planner window_planner(*con.context);
			window_planner.CreatePlan(std::move(window_parser.statements[0]));
			optional_ptr<LogicalOperator> bound = *window_planner.plan;
			while (bound->type != LogicalOperatorType::LOGICAL_WINDOW) {
				REQUIRE(bound->children.size() == 1);
				bound = *bound->children[0];
			}
			auto window = make_uniq<LogicalWindow>(planner.binder->GenerateTableIndex(), optional_idx());
			window->expressions.push_back(bound->expressions[0]->Copy());
			auto source_types =
			    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(source)).GetOperator().types;
			window->children.push_back(
			    make_uniq<LogicalEmptyResult>(source_types, memo.GetOriginalOutputBindings(source)));
			window->ResolveOperatorTypes();
			auto root = memo.InsertGroupExpression(NativeOperatorSnapshot::CaptureOperator(std::move(window)).snapshot,
			                                       {source})
			                .group;
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties multi;
			multi.columns = provider.GetOutputColumns(multi_group, budget);
			auto multi_result = engine.Optimize(multi_group, multi);
			REQUIRE(multi_result.best);
			auto multi_artifact = NativePlanSelection::ExtractPhysicalTree(memo, multi_group, *multi_result.best,
			                                                               provider, budget, *planner.binder);
			auto multi_physical = SealAndTranslate(*con.context, std::move(multi_artifact));
			REQUIRE(multi_physical->Root().GetSources().size() > 1);
			RequiredProperties any;
			any.columns = provider.GetOutputColumns(root, budget);
			auto cheap = engine.Optimize(root, any);
			REQUIRE(cheap.best);
			REQUIRE(*cheap.best->properties.native_source_order == OrderPreservationType::NO_ORDER);
			auto required = any;
			required.native_source_order = OrderPreservationType::INSERTION_ORDER;
			required.source_batch_index = true;
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			REQUIRE(result.best->cost.total > cheap.best->cost.total);
			REQUIRE(result.best->children[0]->properties.native_single_source);
			REQUIRE_FALSE(*result.best->children[0]->properties.native_single_source);
			auto artifact =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto physical = SealAndTranslate(*con.context, std::move(artifact));
			REQUIRE(physical->Root().GetSources().size() == 1);
			REQUIRE(physical->Root().AllSourcesSupportBatchIndex());
			REQUIRE(PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()) ==
			        OrderPreservationType::INSERTION_ORDER);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			owner.properties.always_require_rebind = false;
			fixed_root = owner.physical_plan->Root();
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == fixed_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 12);
			vector<int64_t> ranks;
			vector<string> tuples;
			for (idx_t row = 0; row < 12; row++) {
				ranks.push_back(result->Collection().GetValue(3, row).GetValue<int64_t>());
				tuples.push_back(result->Collection().GetValue(0, row).ToString() + "|" +
				                 result->Collection().GetValue(1, row).ToString() + "|" +
				                 result->Collection().GetValue(2, row).ToString());
			}
			vector<string> expected {"0|0|0", "0|0|1", "0|0|2", "1|1|3", "1|1|4",  "1|1|5",
			                         "0|2|6", "0|2|7", "0|2|8", "1|3|9", "1|3|10", "1|3|11"};
			std::sort(ranks.begin(), ranks.end());
			std::sort(tuples.begin(), tuples.end());
			std::sort(expected.begin(), expected.end());
			REQUIRE(tuples == expected);
			for (idx_t i = 0; i < 12; i++) {
				REQUIRE(ranks[i] == int64_t(i + 1));
			}
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO same-family SAMPLE transforms keep different request conditions and seed provenance",
          "[cbo][cbo_shared_family][cbo_sample_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto group = BindCandidateQuery(con, memo, "SELECT * FROM range(100) t(i) USING SAMPLE 50 PERCENT (bernoulli,42)");
	auto source = memo.GetRepresentativeExpressionId(group);
	while (memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		group = memo.GetChildGroups(source).at(0);
		source = memo.GetRepresentativeExpressionId(group);
	}
	REQUIRE(memo.GetOperatorSnapshot(source).GetOperator().type == LogicalOperatorType::LOGICAL_SAMPLE);
	NativeRuleRegistry registry;
	for (auto rule : DefaultImplementationRules().Implementations()) {
		if (rule.name != "SampleToOperator") {
			registry.RegisterImplementation(std::move(rule));
			continue;
		}
		rule.additional_families.clear();
		for (bool ordered : {true, false}) {
			auto copy = rule;
			if (!ordered) {
				copy.id = nullopt;
				copy.name = "ordinary_sample";
			}
			copy.generate = [ordered, family = rule.family](const Memo &owner, const MemoBinding &binding,
			                                                idx_t) -> cbo::ImplementationResult {
				ImplementationTemplate entry;
				entry.children = owner.GetChildGroups(binding.expression);
				entry.physical.op = make_shared_ptr<cbo::PhysicalSample>(
				    family, owner.GetLogicalExpressionIdentity(binding.expression),
				    owner.GetOperatorSnapshotOwner(binding.expression), false, ordered);
				return {std::move(entry), false};
			};
			registry.RegisterImplementation(std::move(copy));
		}
	}
	registry.Freeze();
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics, registry);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto batch = CollectTemplatesForTest(provider, source, budget);
	REQUIRE(batch.complete);
	REQUIRE(batch.expressions.size() == 2);
	const auto &first = batch.expressions[0];
	const auto &second = batch.expressions[1];
	REQUIRE(first.physical.implementation == second.physical.implementation);
	REQUIRE(first.physical.source_transform != second.physical.source_transform);
	REQUIRE_FALSE(first.physical.op->Matches(*second.physical.op));
	auto a = memo.InsertPhysicalExpression(first.physical, first.children);
	auto b = memo.InsertPhysicalExpression(second.physical, second.children);
	REQUIRE(a);
	REQUIRE(b);
	REQUIRE(a->expression != b->expression);
	CHECK(provider.PrepareCandidate(a->expression, required, {}, budget).candidates.empty());
	CHECK(provider.PrepareCandidate(b->expression, required, {}, budget).candidates.size() == 1);
	SearchBudget zero(*con.context, 0);
	auto seed = FirstSeedForTest(provider, group, required, {}, zero);
	REQUIRE(seed);
	CHECK(seed->source_transform == second.physical.source_transform);
	CHECK(seed->op->Matches(*second.physical.op));
	CHECK(zero.GetConsumedWork() == 0);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(group, required);
	REQUIRE(result.best);
	CHECK(result.best->physical_expression == b->expression);
	con.Rollback();
}

TEST_CASE("Native SAMPLE candidates freeze all methods and execute the actual selected roots",
          "[cbo][cbo_sample_candidates]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET disabled_optimizers='sampling_pushdown'; CREATE TABLE "
	                          "sample_cbo_data AS SELECT i::BIGINT AS i,"
	                          "CASE WHEN i%3=0 THEN NULL ELSE repeat('x',i+1) END s,"
	                          "CASE WHEN i%4=0 THEN NULL ELSE [i,NULL] END a FROM range(24) t(i)"));
	struct SampleCase {
		string method;
		bool percentage;
	};
	vector<SampleCase> cases {
	    {"reservoir", false}, {"reservoir", true}, {"bernoulli", true}, {"system", true}, {"system", false}};
	for (idx_t threads : {idx_t(1), idx_t(2)}) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
		CAPTURE(threads);
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			for (auto &entry : cases) {
				for (idx_t size :
				     {idx_t(0), entry.percentage ? idx_t(50) : idx_t(5), entry.percentage ? idx_t(100) : idx_t(96)}) {
					for (auto seeded : {true, false}) {
						string sql = "SELECT * FROM sample_cbo_data USING SAMPLE " + std::to_string(size) +
						             (entry.percentage ? " PERCENT (" : " ROWS (") + entry.method +
						             (seeded ? ",42)" : ")");
						CAPTURE(sql, limit);
						auto prepared = con.Prepare(sql);
						auto reference = con.Prepare(sql);
						REQUIRE_FALSE(prepared->HasError());
						REQUIRE_FALSE(reference->HasError());
						optional_ptr<PhysicalOperator> fixed_root;
						con.BeginTransaction();
						{
							Parser parser(*con.context);
							parser.ParseQuery(sql);
							Planner planner(*con.context);
							planner.CreatePlan(std::move(parser.statements[0]));
							REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
							Memo memo;
							auto root = memo.InsertLogicalPlan(std::move(planner.plan));
							SearchBudget budget(*con.context, limit);
							NativeStatisticsProvider statistics(*con.context, memo, budget);
							PhysicalSearchSession provider(*con.context, memo, statistics);
							SearchEngine engine(memo, statistics, budget, provider);
							RequiredProperties required;
							required.columns = provider.GetOutputColumns(root, budget);
							RandomEngine expected(123);
							RandomEngine::Get(*con.context).SetSeed(123);
							auto selected = engine.Optimize(root, required);
							REQUIRE(selected.best);
							REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
							        expected.NextRandomInteger64());
							idx_t samples = 0;
							vector<shared_ptr<const CostContext>> pending {selected.best};
							while (!pending.empty()) {
								auto node = pending.back();
								pending.pop_back();
								auto &recipe = provider.GetParameters(*node);
								if (recipe.implementation == NativePhysicalImplementation::SAMPLE) {
									samples++;
									REQUIRE(recipe.GetProgram<NativeSampleRecipe>());
									auto program = recipe.GetProgram<NativeSampleRecipe>()->Copy();
									REQUIRE(program.options);
									REQUIRE(program.options->seed.IsValid() == seeded);
									const auto fraction = entry.percentage ? double(size) / 100.0
									                      : entry.method == "system"
									                          ? MinValue(1.0, program.options->sample_rate)
									                          : 1.0;
									const auto expected_global =
									    entry.percentage
									        ? node->children[0]->cost.global_rows * fraction
									        : MinValue(double(size), node->children[0]->cost.global_rows *fraction);
									const auto expected_local =
									    entry.percentage
									        ? node->children[0]->cost.local_rows * fraction
									        : MinValue(double(size), node->children[0]->cost.local_rows *fraction);
									REQUIRE(node->cost.global_rows == Approx(expected_global));
									REQUIRE(node->cost.local_rows == Approx(expected_local));
									if (entry.method == "system" && !entry.percentage) {
										auto card = provider.GetParameters(*node->children[0]).estimated_cardinality;
										REQUIRE(program.options->sample_rate ==
										        (card ? double(size) / double(card) : 1.0));
									}
								}
								for (auto &child : node->children)
									pending.push_back(child);
							}
							REQUIRE(samples == 1);
							auto direct = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider,
							                                                       budget, *planner.binder);
							idx_t selected_samples = 0;
							vector<duckdb::reference<const cbo::PhysicalExpression>> selected_nodes {*direct};
							while (!selected_nodes.empty()) {
								const auto &node = selected_nodes.back().get();
								selected_nodes.pop_back();
								if (NativeBinding(node).implementation == NativePhysicalImplementation::SAMPLE) {
									selected_samples++;
									const auto &program = NativeBinding(node).Require<NativeSampleRecipe>();
									REQUIRE(program);
									CHECK(program->Copy().options->seed.IsValid() == seeded);
								}
								for (const auto &child : node.children) {
									selected_nodes.emplace_back(*child);
								}
							}
							CHECK(selected_samples == 1);
							auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best,
							                                                         provider, budget, *planner.binder);
							if (!seeded)
								expected.NextSeed32();
							auto &owner =
							    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
							owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
							REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
							        expected.NextRandomInteger64());
							owner.properties.always_require_rebind = false;
							fixed_root = owner.physical_plan->Root();
							Parser raw_parser(*con.context);
							raw_parser.ParseQuery(sql);
							Planner raw_planner(*con.context);
							raw_planner.CreatePlan(std::move(raw_parser.statements[0]));
							PhysicalPlanGenerator generator(*con.context);
							auto &native =
							    *ClientData::Get(*con.context).prepared_statements.at(Identifier(reference->GetName()));
							native.physical_plan = generator.Plan(std::move(raw_planner.plan));
							native.properties.always_require_rebind = false;
							if (!limit)
								REQUIRE(budget.GetConsumedWork() == 0);
						}
						con.Commit();
						auto tuples = [](QueryResult &result) {
							vector<string> values;
							for (idx_t row = 0; row < result.Collection().Count(); row++) {
								string value;
								for (idx_t col = 0; col < result.ColumnCount(); col++) {
									auto field = result.Collection().GetValue(col, row).ToString();
									value += std::to_string(field.size()) + ":" + field;
								}
								values.push_back(value);
							}
							std::sort(values.begin(), values.end());
							return values;
						};
						for (idx_t repeat = 0; repeat < 2; repeat++) {
							auto &config = ClientConfig::GetConfig(*con.context);
							config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
								REQUIRE(&data.physical_plan->Root() == fixed_root.get());
								return PhysicalResultCollector::GetResultCollector(context, data);
							};
							auto result = prepared->Execute();
							REQUIRE_NO_FAIL(*result);
							config.get_result_collector = nullptr;
							REQUIRE(result->Collection().Count() <= 24);
							unordered_set<int64_t> members;
							for (idx_t row = 0; row < result->Collection().Count(); row++) {
								auto value = result->Collection().GetValue(0, row).GetValue<int64_t>();
								REQUIRE(value >= 0);
								REQUIRE(value < 24);
								REQUIRE(members.insert(value).second);
								auto text = result->Collection().GetValue(1, row);
								REQUIRE(text.IsNull() == (value % 3 == 0));
								if (!text.IsNull()) {
									REQUIRE(text.GetValue<string>() == string(value + 1, 'x'));
								}
								auto nested = result->Collection().GetValue(2, row);
								REQUIRE(nested.IsNull() == (value % 4 == 0));
								if (!nested.IsNull()) {
									auto &children = ListValue::GetChildren(nested);
									REQUIRE(children.size() == 2);
									REQUIRE(children[0].GetValue<int64_t>() == value);
									REQUIRE(children[1].IsNull());
								}
							}
							if (!size)
								REQUIRE(result->Collection().Count() == 0);
							if (entry.percentage && size == 100)
								REQUIRE(result->Collection().Count() == 24);
							if (!entry.percentage)
								REQUIRE(result->Collection().Count() == MinValue<idx_t>(size, 24));
							if (seeded) {
								auto native = reference->Execute();
								REQUIRE_NO_FAIL(*native);
								REQUIRE(tuples(*result) == tuples(*native));
							}
						}
					}
				}
			}
		}
	}
}

TEST_CASE("Native SAMPLE memory metadata includes eager reservoirs even with empty input",
          "[cbo][cbo_sample_candidates]") {
	SampleOptions options(42);
	options.method = SampleMethod::RESERVOIR_SAMPLE;
	options.is_percentage = false;
	options.sample_size = Value::BIGINT(1000000);
	auto plan = CreateNativeSamplePlan(options, 0, false, false);
	auto empty = DescribeNativeSampleMemory(plan, 0, 8, 1, 1, true);
	REQUIRE(empty.initial_bytes >= 1000000.0 * sizeof(sel_t));
	REQUIRE(empty.peak_bytes >= empty.initial_bytes);
	CostInput cost;
	cost.operation = CostOperation::SAMPLE;
	cost.inputs = {CostRelation()};
	cost.output = CostRelation();
	cost.fixed_memory_bytes = empty.initial_bytes;
	cost.sample_memory_bytes = empty.peak_bytes;
	cost.sample_blocking = true;
	CostResources resources;
	resources.memory_limit_bytes = 1024 * 1024;
	auto rejected = NativeCostModel().Estimate(cost, resources, {CostEstimate()});
	REQUIRE_FALSE(rejected.feasible);
	REQUIRE(rejected.rejection == CostRejection::MEMORY);
	options.is_percentage = true;
	options.sample_size = Value::DOUBLE(50);
	options.sample_rate = 0.000001;
	plan = CreateNativeSamplePlan(options, 0, false, false);
	empty = DescribeNativeSampleMemory(plan, 0, 8, 1, 1, true);
	REQUIRE(empty.initial_bytes >= 50000.0 * sizeof(sel_t));
	auto nonempty = DescribeNativeSampleMemory(plan, 24, 8, 1, 1, false);
	REQUIRE(nonempty.initial_bytes == empty.initial_bytes);
	REQUIRE(nonempty.peak_bytes > empty.peak_bytes);
}

TEST_CASE("Native SAMPLE selected source modes execute fixed roots at zero and normal budgets",
          "[cbo][cbo_sample_modes]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_modes AS SELECT i::BIGINT i FROM range(24) t(i)"));
	struct ModeCase {
		idx_t threads;
		bool preserve;
		string input;
		NativeSampleLimitMode mode;
		bool require_single;
	};
	vector<ModeCase> cases {
	    {2, true, "sample_modes", NativeSampleLimitMode::BATCH, false},
	    {1, true, "sample_modes", NativeSampleLimitMode::STREAMING_ORDERED, false},
	    {2, false, "sample_modes", NativeSampleLimitMode::STREAMING_PARALLEL, false},
	    {2, false, "(SELECT * FROM sample_modes ORDER BY i DESC)", NativeSampleLimitMode::BATCH, false},
	    {2, true, "(SELECT b.i FROM (SELECT 1) a CROSS JOIN (SELECT * FROM sample_modes ORDER BY i) b)",
	     NativeSampleLimitMode::STREAMING_ORDERED, false},
	    {2, true, "(SELECT i FROM sample_modes UNION ALL SELECT i+24 FROM sample_modes)", NativeSampleLimitMode::BATCH,
	     true},
	    {2, true, "(SELECT i FROM sample_modes GROUP BY i)", NativeSampleLimitMode::STREAMING_PARALLEL, false}};
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (auto &entry : cases) {
			CAPTURE(entry.input, entry.threads, entry.preserve, entry.require_single, limit);
			REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(entry.threads) +
			                          "; SET preserve_insertion_order=" + (entry.preserve ? "true" : "false")));
			string sql = "SELECT * FROM " + entry.input + " USING SAMPLE 5 ROWS (system,42)";
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			optional_ptr<PhysicalOperator> fixed_root;
			con.BeginTransaction();
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, limit);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				SearchEngine engine(memo, statistics, budget, provider);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				required.single_source = entry.require_single;
				if (entry.mode == NativeSampleLimitMode::BATCH) {
					required.native_source_batch_index = false;
				}
				auto selected = engine.Optimize(root, required);
				REQUIRE(selected.best);
				idx_t samples = 0;
				vector<shared_ptr<const CostContext>> pending {selected.best};
				while (!pending.empty()) {
					auto node = pending.back();
					pending.pop_back();
					auto &recipe = provider.GetParameters(*node);
					if (recipe.GetProgram<NativeSampleRecipe>()) {
						samples++;
						REQUIRE(recipe.GetProgram<NativeSampleRecipe>());
						REQUIRE(recipe.GetProgram<NativeSampleRecipe>()->Copy().limit_mode == entry.mode);
						if (entry.require_single) {
							REQUIRE(node->properties.single_source);
							REQUIRE_FALSE(node->children[0]->properties.single_source);
							REQUIRE(node->children[0]->properties.native_single_source);
							REQUIRE_FALSE(*node->children[0]->properties.native_single_source);
						}
					}
					for (auto &child : node->children) {
						pending.push_back(child);
					}
				}
				REQUIRE(samples == 1);
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget,
				                                                         *planner.binder);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
				owner.properties.always_require_rebind = false;
				fixed_root = owner.physical_plan->Root();
				if (!limit) {
					REQUIRE(budget.GetConsumedWork() == 0);
				}
			}
			con.Commit();
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto &config = ClientConfig::GetConfig(*con.context);
				config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
					REQUIRE(&data.physical_plan->Root() == fixed_root.get());
					return PhysicalResultCollector::GetResultCollector(context, data);
				};
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				config.get_result_collector = nullptr;
				REQUIRE(result->Collection().Count() <= 5);
				unordered_set<int64_t> seen;
				for (idx_t row = 0; row < result->Collection().Count(); row++) {
					auto value = result->Collection().GetValue(0, row).GetValue<int64_t>();
					REQUIRE(value >= 0);
					REQUIRE(value < (entry.require_single ? 48 : 24));
					REQUIRE(seen.insert(value).second);
				}
			}
		}
	}
}

TEST_CASE("Native SAMPLE partition provenance matches its actual source boundary", "[cbo][cbo_sample_partition]") {
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true);
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (idx_t threads : {idx_t(1), idx_t(2)}) {
			REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
			for (const string method :
			     {"", "5 ROWS (system,42)", "50 PERCENT (bernoulli,42)", "5 ROWS (reservoir,42)"}) {
				CAPTURE(limit, threads, method);
				con.BeginTransaction();
				Parser parser(*con.context);
				parser.ParseQuery("SELECT y FROM window_part_pp()" +
				                  (method.empty() ? string() : " USING SAMPLE " + method));
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, limit);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				SearchEngine engine(memo, statistics, budget, provider);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				auto selected = engine.Optimize(root, required);
				REQUIRE(selected.best);
				auto logical_columns = provider.GetSingleValuePartitionColumns(*selected.best, {0}, budget);
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget,
				                                                         *planner.binder);
				auto physical = SealAndTranslate(*con.context, std::move(artifact));
				vector<unique_ptr<Expression>> keys;
				keys.push_back(make_uniq<BoundReferenceExpression>(LogicalType::BIGINT, 0));
				vector<column_t> native_columns;
				auto available = PhysicalPlanGenerator::HasSingleValuePartitions(*con.context, keys, physical->Root(),
				                                                                 native_columns);
				const bool expected = method.empty();
				REQUIRE(available == expected);
				REQUIRE(bool(logical_columns) == available);
				if (available) {
					REQUIRE(*logical_columns == native_columns);
				}
				required.single_value_partitions = {0};
				auto partitioned = engine.Optimize(root, required);
				REQUIRE(bool(partitioned.best) == available);
				if (!limit) {
					REQUIRE(budget.GetConsumedWork() == 0);
				}
				con.Rollback();
			}
		}
	}
}

TEST_CASE("Native SAMPLE blocking startup includes its complete input execution", "[cbo][cbo_sample_startup]") {
	CostInput sample;
	sample.operation = CostOperation::SAMPLE;
	sample.inputs = {{1000, 1000, 8, false, false}};
	sample.output = {5, 5, 8, false, false};
	sample.extra_cpu_work = 1000;
	sample.sample_memory_bytes = 4096;
	CostEstimate child;
	child.total = 100;
	child.startup = 1;
	NativeCostModel model;
	auto streaming = model.Estimate(sample, CostResources(), {child});
	REQUIRE(streaming.feasible);
	REQUIRE(streaming.startup < streaming.total);
	sample.sample_blocking = true;
	auto blocking = model.Estimate(sample, CostResources(), {child});
	REQUIRE(blocking.feasible);
	REQUIRE(blocking.startup == blocking.total);
}

TEST_CASE("Native row reservoir estimates retain eager allocation without inventing unpopulated queues",
          "[cbo][cbo_sample_fill_memory]") {
	SampleOptions options(42);
	options.method = SampleMethod::RESERVOIR_SAMPLE;
	options.is_percentage = false;
	options.sample_size = Value::BIGINT(1000000);
	auto plan = CreateNativeSamplePlan(options, 5, true, false);
	auto memory = DescribeNativeSampleMemory(plan, 5, 4, 1, 1, false);
	REQUIRE(memory.initial_bytes >= 1000000.0 * sizeof(sel_t));
	CostInput sample;
	sample.operation = CostOperation::SAMPLE;
	sample.inputs = {{5, 5, 4, false, false}};
	sample.output = {5, 5, 4, false, false};
	sample.fixed_memory_bytes = memory.initial_bytes;
	sample.sample_memory_bytes = memory.peak_bytes;
	sample.sample_blocking = true;
	sample.variable_state = true;
	CostResources resources;
	resources.memory_limit_bytes = 16 * 1024 * 1024;
	auto fitting = NativeCostModel().Estimate(sample, resources, {CostEstimate()});
	REQUIRE(fitting.feasible);
	REQUIRE(fitting.memory_is_estimate);
	REQUIRE(fitting.peak_memory_bytes >= memory.initial_bytes);
	resources.memory_limit_bytes = 1024 * 1024;
	auto too_small = NativeCostModel().Estimate(sample, resources, {CostEstimate()});
	REQUIRE_FALSE(too_small.feasible);
	REQUIRE(too_small.rejection == CostRejection::MEMORY);
	auto empty = DescribeNativeSampleMemory(plan, 0, 4, 1, 1, true);
	REQUIRE(empty.initial_bytes == memory.initial_bytes);
	REQUIRE(empty.peak_bytes == empty.initial_bytes);
}

TEST_CASE("Native SYSTEM scan recipes preserve fixed execution and sampling policy boundaries",
          "[cbo][cbo_sample_scan]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_scan_data AS SELECT i::BIGINT i,"
	                          "CASE WHEN i%3=0 THEN NULL ELSE repeat('x',i+1) END s FROM range(24) t(i)"));
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (idx_t threads : {idx_t(1), idx_t(2)}) {
			for (bool disabled : {false, true}) {
				REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads) + "; SET disabled_optimizers='" +
				                          (disabled ? "sampling_pushdown" : "") + "'"));
				for (bool filtered : {false, true}) {
					for (bool percentage : {false, true}) {
						for (idx_t size :
						     {idx_t(0), percentage ? idx_t(50) : idx_t(5), percentage ? idx_t(100) : idx_t(96)}) {
							for (bool seeded : {true, false}) {
								const string input =
								    filtered ? "(SELECT * FROM sample_scan_data WHERE i>7)" : "sample_scan_data";
								const string sql = "SELECT * FROM " + input + " USING SAMPLE " + std::to_string(size) +
								                   (percentage ? " PERCENT (system" : " ROWS (system") +
								                   (seeded ? ",42)" : ")");
								CAPTURE(limit, threads, disabled, filtered, sql);
								auto prepared = con.Prepare(sql);
								auto native_reference = con.Prepare(sql);
								REQUIRE_FALSE(prepared->HasError());
								REQUIRE_FALSE(native_reference->HasError());
								optional_ptr<PhysicalOperator> fixed_root;
								con.BeginTransaction();
								{
									Parser parser(*con.context);
									parser.ParseQuery(sql);
									Planner planner(*con.context);
									planner.CreatePlan(std::move(parser.statements[0]));
									Memo memo;
									auto root = memo.InsertLogicalPlan(std::move(planner.plan));
									SearchBudget budget(*con.context, limit);
									NativeStatisticsProvider statistics(*con.context, memo, budget);
									PhysicalSearchSession provider(*con.context, memo, statistics);
									SearchEngine engine(memo, statistics, budget, provider);
									RequiredProperties required;
									required.columns = provider.GetOutputColumns(root, budget);
									RandomEngine expected(123);
									RandomEngine::Get(*con.context).SetSeed(123);
									auto selected = engine.Optimize(root, required);
									REQUIRE(selected.best);
									idx_t selected_input_rows = 0, sample_recipes = 0;
									vector<shared_ptr<const CostContext>> sample_pending {selected.best};
									while (!sample_pending.empty()) {
										auto node = sample_pending.back();
										sample_pending.pop_back();
										auto &recipe = provider.GetParameters(*node);
										if (recipe.GetProgram<NativeSampleRecipe>()) {
											sample_recipes++;
											REQUIRE(node->children.size() == 1);
											selected_input_rows =
											    recipe.GetProgram<NativeSampleRecipe>()->Copy().input_cardinality;
											auto program = recipe.GetProgram<NativeSampleRecipe>()->Copy();
											REQUIRE(program.scan_pushdown == (!disabled && !filtered));
											if (!percentage) {
												REQUIRE(program.options->sample_rate ==
												        (selected_input_rows
												             ? double(size) / double(selected_input_rows)
												             : 1.0));
											}
										}
										for (auto &child : node->children) {
											sample_pending.push_back(child);
										}
									}
									REQUIRE(sample_recipes == 1);
									REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
									        expected.NextRandomInteger64());
									auto artifact = NativePlanSelection::ExtractPhysicalTree(
									    memo, root, *selected.best, provider, budget, *planner.binder);
									auto &owner = *ClientData::Get(*con.context)
									                   .prepared_statements.at(Identifier(prepared->GetName()));
									owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
									if (!seeded) {
										expected.NextSeed32();
									}
									REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() ==
									        expected.NextRandomInteger64());
									owner.properties.always_require_rebind = false;
									fixed_root = owner.physical_plan->Root();
									vector<reference<PhysicalOperator>> pending {owner.physical_plan->Root()};
									idx_t scans = 0, limits = 0, streaming = 0;
									while (!pending.empty()) {
										auto &node = pending.back().get();
										pending.pop_back();
										limits += node.type == PhysicalOperatorType::LIMIT ||
										          node.type == PhysicalOperatorType::STREAMING_LIMIT;
										streaming += node.type == PhysicalOperatorType::STREAMING_SAMPLE;
										if (node.type == PhysicalOperatorType::TABLE_SCAN) {
											scans++;
											auto &sample = node.Cast<PhysicalTableScan>().extra_info.sample_options;
											REQUIRE(bool(sample) == (!disabled && !filtered));
											if (sample) {
												REQUIRE(sample->seed.IsValid());
												REQUIRE(sample->is_percentage == percentage);
												REQUIRE(sample->sample_size.GetValue<idx_t>() == size);
												if (!percentage) {
													REQUIRE(sample->sample_rate == double(size) / 24.0);
												}
											}
										}
										for (auto &child : node.children) {
											pending.push_back(child.get());
										}
									}
									REQUIRE(scans == 1);
									REQUIRE(limits == (percentage ? 0 : 1));
									REQUIRE(streaming == (disabled || filtered ? 1 : 0));
									Parser raw_parser(*con.context);
									raw_parser.ParseQuery(sql);
									Planner raw_planner(*con.context);
									raw_planner.CreatePlan(std::move(raw_parser.statements[0]));
									optional_ptr<LogicalOperator> raw_sample = *raw_planner.plan;
									while (raw_sample->type != LogicalOperatorType::LOGICAL_SAMPLE) {
										REQUIRE(raw_sample->children.size() == 1);
										raw_sample = *raw_sample->children[0];
									}
									REQUIRE(raw_sample->children[0]->EstimateCardinality(*con.context) ==
									        selected_input_rows);
									if (!disabled) {
										SamplingPushdown pushdown(*con.context);
										raw_planner.plan = pushdown.Optimize(std::move(raw_planner.plan));
									}
									PhysicalPlanGenerator generator(*con.context);
									auto &native =
									    *ClientData::Get(*con.context)
									         .prepared_statements.at(Identifier(native_reference->GetName()));
									native.physical_plan = generator.Plan(std::move(raw_planner.plan));
									native.properties.always_require_rebind = false;
									if (!limit) {
										REQUIRE(budget.GetConsumedWork() == 0);
									}
								}
								con.Commit();
								auto tuples = [](QueryResult &result) {
									vector<string> rows;
									for (idx_t row = 0; row < result.Collection().Count(); row++) {
										rows.push_back(result.Collection().GetValue(0, row).ToString() + ":" +
										               result.Collection().GetValue(1, row).ToString());
									}
									std::sort(rows.begin(), rows.end());
									return rows;
								};
								for (idx_t repeat = 0; repeat < 2; repeat++) {
									auto &config = ClientConfig::GetConfig(*con.context);
									config.get_result_collector = [&](ClientContext &context,
									                                  PreparedStatementData &data) {
										REQUIRE(&data.physical_plan->Root() == fixed_root.get());
										return PhysicalResultCollector::GetResultCollector(context, data);
									};
									auto result = prepared->Execute();
									REQUIRE_NO_FAIL(*result);
									config.get_result_collector = nullptr;
									REQUIRE(result->Collection().Count() <= (filtered ? 16 : 24));
									if (!percentage) {
										REQUIRE(result->Collection().Count() <= size);
									}
									if (seeded) {
										auto native = native_reference->Execute();
										REQUIRE_NO_FAIL(*native);
										REQUIRE(tuples(*result) == tuples(*native));
									}
								}
							}
						}
					}
				}
			}
		}
	}
}

TEST_CASE("Aggregate update policies invalidate frozen provider metadata", "[cbo][cbo_distinct_updates]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT sum(0.1::DOUBLE),count(DISTINCT i) FROM range(128) t(i) GROUP BY i%2");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto version = provider.GetVersion();
	for (string disabled : {"distinct_aggregate_rewrite", "grouping_sets"}) {
		CAPTURE(disabled);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		CHECK_THROWS_WITH(provider.GetVersion(), Catch::Contains("aggregate update policy"));
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers=''"));
		CHECK(provider.GetVersion() == version);
	}
	con.Rollback();
}

TEST_CASE("Native SYSTEM scan sampling policy invalidates frozen provider metadata", "[cbo][cbo_sample_scan]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_scan_policy(i INTEGER)"));
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT * FROM sample_scan_policy USING SAMPLE 50 PERCENT (system,42)");
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	auto version = provider.GetVersion();
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='sampling_pushdown'"));
	REQUIRE_THROWS_WITH(provider.GetVersion(), Catch::Contains("sampling"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers=''"));
	REQUIRE(provider.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("Native sample scan input requests retain only eligible leaves and distinct cache contexts",
          "[cbo][cbo_sample_scan_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE sample_scan_input(i INTEGER); INSERT INTO sample_scan_input VALUES(1),(2)"));
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT * FROM sample_scan_input");
	auto scan = root;
	while (memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(scan)).GetOperator().type !=
	       LogicalOperatorType::LOGICAL_GET) {
		auto &children = memo.GetChildGroups(memo.GetRepresentativeExpressionId(scan));
		REQUIRE(children.size() == 1);
		scan = children[0];
	}
	REQUIRE(scan != root);
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		SearchBudget budget(*con.context, limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		RequiredProperties leaf;
		leaf.columns = provider.GetOutputColumns(scan, budget);
		leaf.sample_scan_input = true;
		auto chosen = engine.Optimize(scan, leaf);
		REQUIRE(chosen.best);
		REQUIRE(chosen.best->properties.sample_scan_input);
		REQUIRE(provider.GetParameters(*chosen.best).implementation == NativePhysicalImplementation::TABLE_SCAN);
		RequiredProperties projected;
		projected.columns = provider.GetOutputColumns(root, budget);
		auto ordinary = engine.Optimize(root, projected);
		REQUIRE(ordinary.best);
		projected.sample_scan_input = true;
		REQUIRE_FALSE(engine.Optimize(root, projected).best);
		projected.sample_scan_input = false;
		REQUIRE(engine.Optimize(root, projected).best == ordinary.best);
		if (!limit) {
			REQUIRE(budget.GetConsumedWork() == 0);
		}
	}
	con.Rollback();
}

TEST_CASE("Native SYSTEM row sampling does not reinterpret cost selectivity as its native rate input",
          "[cbo][cbo_sample_rate_native]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE sample_rate_native AS SELECT i::BIGINT i FROM range(10000) t(i)"));
	const string sql =
	    "SELECT i FROM (SELECT * FROM sample_rate_native WHERE i%2=0) t USING SAMPLE 200 ROWS (system,42)";
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		auto prepared = con.Prepare(sql);
		auto native_reference = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		REQUIRE_FALSE(native_reference->HasError());
		optional_ptr<PhysicalOperator> fixed_root;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			SearchEngine engine(memo, statistics, budget, provider);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			auto selected = engine.Optimize(root, required);
			REQUIRE(selected.best);
			idx_t samples = 0;
			vector<shared_ptr<const CostContext>> pending {selected.best};
			while (!pending.empty()) {
				auto node = pending.back();
				pending.pop_back();
				auto &recipe = provider.GetParameters(*node);
				if (recipe.GetProgram<NativeSampleRecipe>()) {
					samples++;
					REQUIRE(provider.GetParameters(*node->children[0]).estimated_cardinality < 10000);
					REQUIRE(recipe.GetProgram<NativeSampleRecipe>()->Copy().options->sample_rate == 0.02);
					const auto expected_global = node->children[0]->cost.global_rows * 0.02;
					const auto expected_local = node->children[0]->cost.local_rows * 0.02;
					REQUIRE(node->cost.global_rows == Approx(expected_global));
					REQUIRE(node->cost.local_rows == Approx(expected_local));
					REQUIRE(recipe.estimated_cardinality == idx_t(std::ceil(expected_global)));
					REQUIRE(selected.best->cost.global_rows == Approx(expected_global));
					REQUIRE(node->statistics);
					REQUIRE(node->baseline_statistics);
					REQUIRE(node->statistics->GetCardinalityForCost().GetDouble() == Approx(expected_global));
					REQUIRE(selected.best->statistics->GetCardinalityForCost().GetDouble() == Approx(expected_global));
				}
				for (auto &child : node->children) {
					pending.push_back(child);
				}
			}
			REQUIRE(samples == 1);
			auto artifact =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
			owner.properties.always_require_rebind = false;
			fixed_root = owner.physical_plan->Root();
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
		con.Commit();
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto &config = ClientConfig::GetConfig(*con.context);
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				REQUIRE(&data.physical_plan->Root() == fixed_root.get());
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			config.get_result_collector = nullptr;
			auto native = native_reference->Execute();
			REQUIRE_NO_FAIL(*native);
			REQUIRE(result->Collection().Count() == 100);
			vector<int64_t> actual, expected;
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				actual.push_back(result->Collection().GetValue(0, row).GetValue<int64_t>());
			}
			for (idx_t row = 0; row < native->Collection().Count(); row++) {
				expected.push_back(native->Collection().GetValue(0, row).GetValue<int64_t>());
			}
			std::sort(actual.begin(), actual.end());
			std::sort(expected.begin(), expected.end());
			REQUIRE(actual == expected);
		}
	}
}

TEST_CASE("Native sampling scan preserves unsupported readers and already sampled leaves",
          "[cbo][cbo_sample_scan_guards]") {
	DuckDB db(nullptr);
	Connection con(db);
	WindowPartitionSourceFunction::Register(con, true, "sample_scan_no_reader");
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE sample_scan_existing AS SELECT i::BIGINT i FROM range(24) t(i)"));
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (bool existing : {false, true}) {
			CAPTURE(limit, existing);
			const string sql = existing ? "SELECT * FROM (SELECT * FROM sample_scan_existing USING SAMPLE 100 PERCENT "
			                              "(system,42)) t USING SAMPLE 100 PERCENT (system,84)"
			                            : "SELECT * FROM sample_scan_no_reader() USING SAMPLE 100 PERCENT (system,84)";
			auto prepared = con.Prepare(sql);
			auto native_reference = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			REQUIRE_FALSE(native_reference->HasError());
			optional_ptr<PhysicalOperator> fixed_root;
			con.BeginTransaction();
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				SamplingPushdown pushdown(*con.context);
				planner.plan = pushdown.Optimize(std::move(planner.plan));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, limit);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				SearchEngine engine(memo, statistics, budget, provider);
				GroupId scan;
				vector<GroupId> groups {root};
				while (!groups.empty()) {
					auto group = groups.back();
					groups.pop_back();
					auto expr = memo.GetRepresentativeExpressionId(group);
					auto &op = memo.GetOperatorSnapshot(expr).GetOperator();
					if (op.type == LogicalOperatorType::LOGICAL_GET) {
						scan = group;
						auto &get = op.Cast<LogicalGet>();
						REQUIRE(get.function.sampling_pushdown == existing);
						REQUIRE(bool(get.extra_info.sample_options) == existing);
						break;
					}
					for (auto child : memo.GetChildGroups(expr)) {
						groups.push_back(child);
					}
				}
				REQUIRE(scan.IsValid());
				RequiredProperties leaf;
				leaf.columns = provider.GetOutputColumns(scan, budget);
				leaf.sample_scan_input = true;
				REQUIRE_FALSE(engine.Optimize(scan, leaf).best);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				RandomEngine expected(123);
				RandomEngine::Get(*con.context).SetSeed(123);
				auto chosen = engine.Optimize(root, required);
				REQUIRE(chosen.best);
				REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected.NextRandomInteger64());
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen.best, provider, budget,
				                                                         *planner.binder);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
				owner.properties.always_require_rebind = false;
				fixed_root = owner.physical_plan->Root();
				REQUIRE(RandomEngine::Get(*con.context).NextRandomInteger64() == expected.NextRandomInteger64());
				vector<duckdb::reference<PhysicalOperator>> pending {owner.physical_plan->Root()};
				idx_t scans = 0, streams = 0;
				while (!pending.empty()) {
					auto &op = pending.back().get();
					pending.pop_back();
					streams += op.type == PhysicalOperatorType::STREAMING_SAMPLE;
					if (op.type == PhysicalOperatorType::TABLE_SCAN) {
						scans++;
						auto &sample = op.Cast<PhysicalTableScan>().extra_info.sample_options;
						REQUIRE(bool(sample) == existing);
						if (sample) {
							REQUIRE(sample->seed.GetIndex() == 42);
						}
					}
					for (auto &child : op.children) {
						pending.push_back(child.get());
					}
				}
				REQUIRE(scans == 1);
				REQUIRE(streams == 1);
				if (!limit) {
					REQUIRE(budget.GetConsumedWork() == 0);
				}
			}
			con.Commit();
			auto tuples = [](QueryResult &result) {
				vector<string> rows;
				for (idx_t row = 0; row < result.Collection().Count(); row++) {
					string value;
					for (idx_t col = 0; col < result.ColumnCount(); col++) {
						auto field = result.Collection().GetValue(col, row).ToString();
						value += std::to_string(field.size()) + ":" + field;
					}
					rows.push_back(value);
				}
				std::sort(rows.begin(), rows.end());
				return rows;
			};
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto &config = ClientConfig::GetConfig(*con.context);
				config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
					REQUIRE(&data.physical_plan->Root() == fixed_root.get());
					return PhysicalResultCollector::GetResultCollector(context, data);
				};
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				config.get_result_collector = nullptr;
				auto native = native_reference->Execute();
				REQUIRE_NO_FAIL(*native);
				REQUIRE(result->Collection().Count() == (existing ? 24 : 12));
				REQUIRE(tuples(*result) == tuples(*native));
			}
		}
	}
}

TEST_CASE("Native nonrepeatable scan percentages preserve independent execution random streams",
          "[cbo][cbo_sample_state_lifecycle]") {
	SampleOptions sample(42);
	sample.method = SampleMethod::SYSTEM_SAMPLE;
	sample.is_percentage = true;
	sample.sample_size = Value::DOUBLE(50);
	sample.repeatable = false;
	TableScanState first, second;
	first.table_state.GetRandomEngine().SetSeed(123);
	second.table_state.GetRandomEngine().SetSeed(456);
	first.Initialize(TableScanInput(), nullptr, sample, 10000);
	second.Initialize(TableScanInput(), nullptr, sample, 10000);
	RandomEngine first_expected(123), second_expected(456);
	REQUIRE(&first.table_state.GetRandomEngine() != &second.table_state.GetRandomEngine());
	REQUIRE(first.table_state.GetRandomEngine().NextRandomInteger64() == first_expected.NextRandomInteger64());
	REQUIRE(second.table_state.GetRandomEngine().NextRandomInteger64() == second_expected.NextRandomInteger64());
}

TEST_CASE("Native repeatable scan percentages continue one reader stream across both storages",
          "[cbo][cbo_sample_state_lifecycle]") {
	SampleOptions sample(42);
	sample.method = SampleMethod::SYSTEM_SAMPLE;
	sample.is_percentage = true;
	sample.sample_size = Value::DOUBLE(50);
	sample.repeatable = true;
	TableScanState first, second;
	first.Initialize(TableScanInput(), nullptr, sample, 10000);
	second.Initialize(TableScanInput(), nullptr, sample, 10000);
	REQUIRE(&first.table_state.GetRandomEngine() == &first.local_state.GetRandomEngine());
	REQUIRE(&first.table_state.GetRandomEngine() != &second.table_state.GetRandomEngine());
	RandomEngine expected(42), other_expected(42);
	REQUIRE(first.table_state.GetRandomEngine().NextRandomInteger64() == expected.NextRandomInteger64());
	REQUIRE(first.local_state.GetRandomEngine().NextRandomInteger64() == expected.NextRandomInteger64());
	REQUIRE(second.table_state.GetRandomEngine().NextRandomInteger64() == other_expected.NextRandomInteger64());
}

TEST_CASE("Native table scan sampling initialization clears previous sampling configuration",
          "[cbo][cbo_sample_state_lifecycle]") {
	SampleOptions sample(42);
	sample.method = SampleMethod::SYSTEM_SAMPLE;
	sample.is_percentage = false;
	sample.sample_size = Value::BIGINT(5);
	for (bool repeatable : {false, true}) {
		sample.repeatable = repeatable;
		TableScanState state;
		state.Initialize(TableScanInput(), nullptr, sample, 24);
		RandomEngine phase(42), random(42);
		REQUIRE(state.GetSamplingInfo().do_system_sample);
		REQUIRE(state.GetSamplingInfo().sample_rate == Approx(5.0 / 24.0));
		REQUIRE(state.GetSamplingInfo().sample_phase == phase.NextRandom());
		REQUIRE(state.table_state.GetRandomEngine().NextRandomInteger64() == random.NextRandomInteger64());
		state.Initialize(TableScanInput());
		REQUIRE_FALSE(state.GetSamplingInfo().do_system_sample);
		REQUIRE(state.GetSamplingInfo().target_sample_rows == 0);
	}
}

TEST_CASE("Fixed native sample roots scan mixed transaction storage and survive rollback",
          "[cbo][cbo_sample_state_lifecycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE sample_lifecycle AS SELECT i::BIGINT i FROM range(5000) t(i)"));
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (bool percentage : {false, true}) {
			CAPTURE(limit, percentage);
			con.BeginTransaction();
			REQUIRE_NO_FAIL(con.Query("INSERT INTO sample_lifecycle SELECT i+5000 FROM range(5000) t(i)"));
			const string sql = "SELECT i FROM sample_lifecycle USING SAMPLE " +
			                   string(percentage ? "50 PERCENT" : "5000 ROWS") + " (system,42)";
			auto prepared = con.Prepare(sql);
			auto native_reference = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			REQUIRE_FALSE(native_reference->HasError());
			optional_ptr<PhysicalOperator> fixed_root;
			optional_ptr<PhysicalOperator> native_root;
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, limit);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				SearchEngine engine(memo, statistics, budget, provider);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				auto selected = engine.Optimize(root, required);
				REQUIRE(selected.best);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget,
				                                                     *planner.binder);
				owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
				owner.properties.always_require_rebind = false;
				fixed_root = owner.physical_plan->Root();
				auto &native =
				    *ClientData::Get(*con.context).prepared_statements.at(Identifier(native_reference->GetName()));
				Parser native_parser(*con.context);
				native_parser.ParseQuery(sql);
				Planner native_planner(*con.context);
				native_planner.CreatePlan(std::move(native_parser.statements[0]));
				native_planner.Optimize();
				PhysicalPlanGenerator native_generator(*con.context);
				native.physical_plan = native_generator.Plan(std::move(native_planner.plan));
				native.properties.always_require_rebind = false;
				native_root = native.physical_plan->Root();
				if (!limit) {
					REQUIRE(budget.GetConsumedWork() == 0);
				}
			}
			for (bool local_present : {true, false}) {
				CAPTURE(local_present);
				if (!local_present) {
					con.Rollback();
				}
				vector<int64_t> expected;
				RandomEngine random(42);
				if (percentage) {
					for (idx_t storage = 0; storage < (local_present ? 2 : 1); storage++) {
						for (idx_t offset = 0; offset < 5000; offset += STANDARD_VECTOR_SIZE) {
							if (random.NextRandom() > 0.5) {
								continue;
							}
							for (idx_t row = offset; row < MinValue<idx_t>(offset + STANDARD_VECTOR_SIZE, 5000);
							     row++) {
								expected.push_back(int64_t(storage * 5000 + row));
							}
						}
					}
				} else {
					auto parity = random.NextRandom() >= 0.5 ? 0 : 1;
					for (int64_t row = parity; row < (local_present ? 10000 : 5000); row += 2) {
						expected.push_back(row);
					}
				}
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					auto &config = ClientConfig::GetConfig(*con.context);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == fixed_root.get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto result = prepared->Execute();
					REQUIRE_NO_FAIL(*result);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == native_root.get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto native = native_reference->Execute();
					REQUIRE_NO_FAIL(*native);
					config.get_result_collector = nullptr;
					CAPTURE(repeat, result->Collection().Count(), native->Collection().Count(), expected.size());
					auto ids = [](QueryResult &input) {
						vector<int64_t> rows;
						for (idx_t row = 0; row < input.Collection().Count(); row++) {
							rows.push_back(input.Collection().GetValue(0, row).GetValue<int64_t>());
						}
						std::sort(rows.begin(), rows.end());
						return rows;
					};
					REQUIRE(result->Collection().Count() == expected.size());
					REQUIRE(native->Collection().Count() == expected.size());
					REQUIRE(ids(*result) == expected);
					REQUIRE(ids(*native) == expected);
				}
			}
		}
	}
}

TEST_CASE("Fixed native SAMPLE roots execute multi row group inputs with two configured threads",
          "[cbo][cbo_sample_large_inputs]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t population = 524288;
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE sample_large AS SELECT i::BIGINT i,"
	                          "CASE WHEN i%3=0 THEN NULL ELSE repeat('x',i%31+1) END s,"
	                          "CASE WHEN i%4=0 THEN NULL ELSE [i,NULL] END a FROM range(524288) t(i)"));
	struct SampleCase {
		string spec;
		bool exact_count;
		idx_t count;
	};
	vector<SampleCase> cases {{"1000 ROWS (reservoir,42)", true, 1000}, {"1 PERCENT (reservoir,42)", false, 0},
	                          {"1 PERCENT (bernoulli,42)", false, 0},   {"1 PERCENT (system,42)", false, 0},
	                          {"1000 ROWS (system,42)", true, 1000},    {"1000 ROWS (reservoir)", true, 1000}};
	for (bool pushdown : {false, true}) {
		REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + (pushdown ? "" : "sampling_pushdown") + "'"));
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			for (auto &entry : cases) {
				CAPTURE(pushdown, limit, entry.spec);
				const string sql = "SELECT i,s,a FROM sample_large USING SAMPLE " + entry.spec;
				auto prepared = con.Prepare(sql);
				auto reference = con.Prepare(sql);
				REQUIRE_FALSE(prepared->HasError());
				REQUIRE_FALSE(reference->HasError());
				optional_ptr<PhysicalOperator> fixed_root, native_root;
				con.BeginTransaction();
				{
					Parser parser(*con.context);
					parser.ParseQuery(sql);
					Planner planner(*con.context);
					planner.CreatePlan(std::move(parser.statements[0]));
					Memo memo;
					auto root = memo.InsertLogicalPlan(std::move(planner.plan));
					SearchBudget budget(*con.context, limit);
					NativeStatisticsProvider statistics(*con.context, memo, budget);
					PhysicalSearchSession provider(*con.context, memo, statistics);
					SearchEngine engine(memo, statistics, budget, provider);
					RequiredProperties required;
					required.columns = provider.GetOutputColumns(root, budget);
					auto selected = engine.Optimize(root, required);
					REQUIRE(selected.best);
					auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider,
					                                                         budget, *planner.binder);
					auto &owner =
					    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
					owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
					owner.properties.always_require_rebind = false;
					fixed_root = owner.physical_plan->Root();
					Parser native_parser(*con.context);
					native_parser.ParseQuery(sql);
					Planner native_planner(*con.context);
					native_planner.CreatePlan(std::move(native_parser.statements[0]));
					native_planner.Optimize();
					PhysicalPlanGenerator generator(*con.context);
					auto &native =
					    *ClientData::Get(*con.context).prepared_statements.at(Identifier(reference->GetName()));
					native.physical_plan = generator.Plan(std::move(native_planner.plan));
					native.properties.always_require_rebind = false;
					native_root = native.physical_plan->Root();
					if (!limit) {
						REQUIRE(budget.GetConsumedWork() == 0);
					}
				}
				con.Commit();
				auto check_rows = [&](QueryResult &result) {
					auto count = result.Collection().Count();
					REQUIRE(count <= population);
					if (entry.exact_count) {
						REQUIRE(count == entry.count);
					} else {
						REQUIRE(count > 0);
						REQUIRE(count < population / 4);
					}
					auto rows = result.Collection().GetRows();
					vector<int64_t> ids;
					for (idx_t row = 0; row < count; row++) {
						auto i = rows.GetValue(0, row).GetValue<int64_t>();
						REQUIRE(i >= 0);
						REQUIRE(i < int64_t(population));
						const auto expected_string =
						    i % 3 == 0 ? Value(LogicalType::VARCHAR) : Value(string(i % 31 + 1, 'x'));
						const auto expected_list =
						    i % 4 == 0
						        ? Value(LogicalType::LIST(LogicalType::BIGINT))
						        : Value::LIST(LogicalType::BIGINT, {Value::BIGINT(i), Value(LogicalType::BIGINT)});
						CAPTURE(i, rows.GetValue(1, row).ToString(), rows.GetValue(2, row).ToString());
						REQUIRE(Value::NotDistinctFrom(rows.GetValue(1, row), expected_string));
						REQUIRE(Value::NotDistinctFrom(rows.GetValue(2, row), expected_list));
						ids.push_back(i);
					}
					std::sort(ids.begin(), ids.end());
					REQUIRE(std::adjacent_find(ids.begin(), ids.end()) == ids.end());
					return ids;
				};
				vector<int64_t> previous_ids;
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					auto &config = ClientConfig::GetConfig(*con.context);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == fixed_root.get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto result = prepared->Execute();
					REQUIRE_NO_FAIL(*result);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == native_root.get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto native = reference->Execute();
					REQUIRE_NO_FAIL(*native);
					config.get_result_collector = nullptr;
					auto ids = check_rows(*result);
					auto native_ids = check_rows(*native);
					if (entry.spec.find(",42") != string::npos) {
						REQUIRE(ids == native_ids);
						if (repeat) {
							REQUIRE(ids == previous_ids);
						}
						previous_ids = std::move(ids);
					}
				}
			}
		}
	}
}

TEST_CASE("Fixed SAMPLE roots recover after execution interruption and conversion errors",
          "[cbo][cbo_sample_error_cleanup]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE sample_fault AS SELECT 'bad'::VARCHAR v FROM range(10000)"));
	vector<string> samples {"100 ROWS (reservoir,42)", "50 PERCENT (reservoir,42)", "50 PERCENT (bernoulli,42)",
	                        "50 PERCENT (system,42)", "100 ROWS (system,42)"};
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (auto &sample : samples) {
			CAPTURE(limit, sample);
			const string sql = "SELECT v::BIGINT FROM sample_fault USING SAMPLE " + sample;
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			optional_ptr<PhysicalOperator> fixed_root;
			con.BeginTransaction();
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, limit);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				SearchEngine engine(memo, statistics, budget, provider);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				auto selected = engine.Optimize(root, required);
				REQUIRE(selected.best);
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget,
				                                                         *planner.binder);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
				owner.properties.always_require_rebind = false;
				fixed_root = owner.physical_plan->Root();
				if (!limit) {
					REQUIRE(budget.GetConsumedWork() == 0);
				}
			}
			con.Commit();
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				CAPTURE(repeat);
				auto &config = ClientConfig::GetConfig(*con.context);
				bool interrupt = true;
				config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
					REQUIRE(&data.physical_plan->Root() == fixed_root.get());
					if (interrupt) {
						context.Interrupt();
					}
					return PhysicalResultCollector::GetResultCollector(context, data);
				};
				{
					auto cancelled = prepared->Execute();
					REQUIRE(cancelled->HasError());
					REQUIRE(cancelled->GetErrorObject().Type() == ExceptionType::INTERRUPT);
				}
				interrupt = false;
				{
					auto failed = prepared->Execute();
					REQUIRE(failed->HasError());
					REQUIRE(failed->GetErrorObject().Type() == ExceptionType::CONVERSION);
				}
				config.get_result_collector = nullptr;
				REQUIRE_NO_FAIL(con.Query("UPDATE sample_fault SET v='7'"));
				config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
					REQUIRE(&data.physical_plan->Root() == fixed_root.get());
					return PhysicalResultCollector::GetResultCollector(context, data);
				};
				{
					auto recovered = prepared->Execute();
					REQUIRE_NO_FAIL(*recovered);
					auto count = recovered->Collection().Count();
					REQUIRE(count > 0);
					REQUIRE(count <= 10000);
					if (sample.find("ROWS") != string::npos) {
						REQUIRE(count == 100);
					}
					auto rows = recovered->Collection().GetRows();
					for (idx_t row = 0; row < count; row++) {
						REQUIRE(rows.GetValue(0, row).GetValue<int64_t>() == 7);
					}
				}
				config.get_result_collector = nullptr;
				REQUIRE_NO_FAIL(con.Query("UPDATE sample_fault SET v='bad'"));
			}
		}
	}
}

namespace {
struct SampleCancellationSource {
	static constexpr idx_t ROWS = 100000;
	struct Control {
		atomic<idx_t> active {0};
		atomic<idx_t> initialized {0};
		atomic<idx_t> emitted {0};
		atomic<idx_t> memory_at_cancel {0};
		atomic<bool> cancel {false};
	};
	struct Info : TableFunctionInfo {
		explicit Info(shared_ptr<Control> control_p) : control(std::move(control_p)) {
		}
		shared_ptr<Control> control;
	};
	struct Data : TableFunctionData {
		explicit Data(shared_ptr<Control> control_p) : control(std::move(control_p)) {
		}
		shared_ptr<Control> control;
		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<Data>(control);
		}
		bool Equals(const FunctionData &other) const override {
			return control.get() == other.Cast<Data>().control.get();
		}
	};
	struct State : GlobalTableFunctionState {
		explicit State(shared_ptr<Control> control_p) : control(std::move(control_p)) {
			control->active++;
			control->initialized++;
			control->emitted = 0;
			control->memory_at_cancel = 0;
		}
		~State() override {
			control->active--;
		}
		shared_ptr<Control> control;
		idx_t offset = 0;
	};
	static unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
	                                     vector<Identifier> &names) {
		types = {LogicalType::BIGINT, LogicalType::VARCHAR};
		names = {"i", "s"};
		return make_uniq<Data>(input.info->Cast<Info>().control);
	}
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &input) {
		return make_uniq<State>(input.bind_data->Cast<Data>().control);
	}
	static void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
		auto &state = input.global_state->Cast<State>();
		if (state.control->cancel && state.offset >= 3 * STANDARD_VECTOR_SIZE) {
			state.control->memory_at_cancel = BufferManager::GetBufferManager(context).GetUsedMemory();
			context.Interrupt();
			context.InterruptCheck();
		}
		auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, ROWS - state.offset);
		{
			auto integers = FlatVector::Writer<int64_t>(output.data[0], count);
			auto strings = FlatVector::Writer<string_t>(output.data[1], count);
			for (idx_t row = 0; row < count; row++) {
				auto i = state.offset + row;
				integers.WriteValue(int64_t(i));
				auto payload = string(64 + i % 127, 'x');
				strings.WriteValue(string_t(payload));
			}
		}
		state.offset += count;
		state.control->emitted = state.offset;
		output.SetChildCardinality(count);
	}
	static shared_ptr<Control> Register(Connection &con) {
		auto control = make_shared_ptr<Control>();
		con.BeginTransaction();
		TableFunction function("sample_cancel_source", {}, Scan, Bind);
		function.init_global = Init;
		function.function_info = make_shared_ptr<Info>(control);
		function.cardinality = [](ClientContext &, const FunctionData *) {
			return make_uniq<NodeStatistics>(ROWS);
		};
		CreateTableFunctionInfo info(function);
		Catalog::GetSystemCatalog(*con.context).CreateTableFunction(*con.context, info);
		con.Commit();
		return control;
	}
};
} // namespace

TEST_CASE("Fixed SAMPLE roots release their source after mid consumption cancellation and execute again",
          "[cbo][cbo_sample_mid_cancel]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	auto control = SampleCancellationSource::Register(con);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	vector<string> samples {"1000 ROWS (reservoir,42)", "50 PERCENT (reservoir,42)", "50 PERCENT (bernoulli,42)",
	                        "50 PERCENT (system,42)", "1000 ROWS (system,42)"};
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (auto &sample : samples) {
			for (bool cbo : {false, true}) {
				CAPTURE(limit, sample, cbo);
				const auto baseline = buffers.GetUsedMemory();
				const auto initializations = control->initialized.load();
				const string sql = "SELECT * FROM sample_cancel_source() USING SAMPLE " + sample;
				auto prepared = con.Prepare(sql);
				REQUIRE_FALSE(prepared->HasError());
				optional_ptr<PhysicalOperator> fixed_root;
				con.BeginTransaction();
				{
					Parser parser(*con.context);
					parser.ParseQuery(sql);
					Planner planner(*con.context);
					planner.CreatePlan(std::move(parser.statements[0]));
					auto &owner =
					    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
					if (cbo) {
						Memo memo;
						auto root = memo.InsertLogicalPlan(std::move(planner.plan));
						SearchBudget budget(*con.context, limit);
						NativeStatisticsProvider statistics(*con.context, memo, budget);
						PhysicalSearchSession provider(*con.context, memo, statistics);
						SearchEngine engine(memo, statistics, budget, provider);
						RequiredProperties required;
						required.columns = provider.GetOutputColumns(root, budget);
						auto selected = engine.Optimize(root, required);
						REQUIRE(selected.best);
						auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider,
						                                                         budget, *planner.binder);
						owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
						if (!limit) {
							REQUIRE(budget.GetConsumedWork() == 0);
						}
					} else {
						planner.Optimize();
						PhysicalPlanGenerator generator(*con.context);
						owner.physical_plan = generator.Plan(std::move(planner.plan));
					}
					owner.properties.always_require_rebind = false;
					fixed_root = owner.physical_plan->Root();
				}
				con.Commit();
				REQUIRE(control->initialized == initializations);
				REQUIRE(control->active == 0);
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					CAPTURE(repeat);
					auto &config = ClientConfig::GetConfig(*con.context);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == fixed_root.get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					control->cancel = true;
					{
						auto result = prepared->Execute();
						REQUIRE(result->HasError());
						REQUIRE(result->GetErrorObject().Type() == ExceptionType::INTERRUPT);
					}
					REQUIRE(control->emitted == 3 * STANDARD_VECTOR_SIZE);
					REQUIRE(control->active == 0);
					if (sample.find("reservoir") != string::npos) {
						REQUIRE(control->memory_at_cancel > baseline);
					}
					control->cancel = false;
					{
						auto result = prepared->Execute();
						REQUIRE_NO_FAIL(*result);
						auto count = result->Collection().Count();
						REQUIRE(count > 0);
						REQUIRE(count <= SampleCancellationSource::ROWS);
						if (sample.find("ROWS") != string::npos) {
							REQUIRE(count == 1000);
						}
						auto rows = result->Collection().GetRows();
						for (idx_t row = 0; row < count; row++) {
							auto i = rows.GetValue(0, row).GetValue<int64_t>();
							REQUIRE(i >= 0);
							REQUIRE(i < int64_t(SampleCancellationSource::ROWS));
							REQUIRE(rows.GetValue(1, row).ToString() == string(64 + i % 127, 'x'));
						}
					}
					REQUIRE(control->emitted == SampleCancellationSource::ROWS);
					REQUIRE(control->active == 0);
					config.get_result_collector = nullptr;
				}
				REQUIRE(control->initialized == initializations + 4);
				prepared.reset();
				REQUIRE(buffers.GetUsedMemory() == baseline);
			}
		}
	}
}

namespace {
class SampleBatchConsumerProvider : public PhysicalSearchSession {
public:
	SampleBatchConsumerProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                            bool require_batch)
	    : PhysicalSearchSession(context, memo, statistics), memo(memo), require_batch(require_batch) {
	}
	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		auto result = PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous);
		Restrict(result);
		return result;
	}
	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		auto result = PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
		Restrict(result.candidates);
		return result;
	}
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                  optional_ptr<RequestCursor> cursor = nullptr) override {
		auto result = PhysicalSearchSession::GetEnforcers(selected, budget, cursor);
		Restrict(result.candidates);
		return result;
	}

private:
	const Memo &memo;
	bool require_batch;
	void Restrict(vector<SearchCandidate> &candidates) {
		if (!require_batch) {
			return;
		}
		for (auto &candidate : candidates) {
			auto children = candidate.children;
			auto request = candidate.inputs;
			candidate.inputs = cbo::MakeFixtureInputs([this, children,
			                                           request](idx_t index, const OptimizationContextKey &context_key,
			                                                    const vector<shared_ptr<const CostContext>> &previous) {
				const auto &required = context_key.required;
				auto result = request->Request(index, context_key, previous);
				auto expression = memo.GetRepresentativeExpressionId(children[index]);
				if (memo.GetOperatorSnapshot(expression).GetOperator().type == LogicalOperatorType::LOGICAL_SAMPLE) {
					result.required.native_source_batch_index = false;
				}
				return result;
			});
		}
	}
};
} // namespace

TEST_CASE("Fixed SYSTEM scan samples cancel after observable native scan progress in all limit modes",
          "[cbo][cbo_sample_scan_cancel]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t population = 4194304;
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET external_threads=1; CREATE TABLE sample_cancel_scan AS "
	                          "SELECT i::BIGINT i FROM range(4194304) t(i)"));
	struct Mode {
		idx_t threads;
		bool preserve;
	};
	vector<Mode> modes {{1, true}, {2, true}, {2, false}};
	for (auto mode : modes) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(mode.threads) +
		                          "; SET external_threads=" + std::to_string(mode.threads) +
		                          "; SET preserve_insertion_order=" + string(mode.preserve ? "true" : "false")));
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			for (bool percentage : {false, true}) {
				for (bool cbo : {false, true}) {
					CAPTURE(mode.threads, mode.preserve, limit, percentage, cbo);
					const string sql = "SELECT count(*),sum(i) FROM sample_cancel_scan USING SAMPLE " +
					                   string(percentage ? "50 PERCENT" : "2097152 ROWS") + " (system,42)";
					auto prepared = con.Prepare(sql);
					REQUIRE_FALSE(prepared->HasError());
					optional_ptr<PhysicalOperator> fixed_root;
					double scan_complete_bound = 0;
					con.BeginTransaction();
					{
						Parser parser(*con.context);
						parser.ParseQuery(sql);
						Planner planner(*con.context);
						planner.CreatePlan(std::move(parser.statements[0]));
						auto &owner =
						    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
						if (cbo) {
							Memo memo;
							auto root = memo.InsertLogicalPlan(std::move(planner.plan));
							SearchBudget budget(*con.context, limit);
							NativeStatisticsProvider statistics(*con.context, memo, budget);
							SampleBatchConsumerProvider provider(*con.context, memo, statistics,
							                                     mode.threads > 1 && mode.preserve && !percentage);
							SearchEngine engine(memo, statistics, budget, provider);
							RequiredProperties required;
							required.columns = provider.GetOutputColumns(root, budget);
							SearchEnvironment environment;
							environment.resources.max_threads = mode.threads;
							environment.topology.workers_per_host = mode.threads;
							auto selected = engine.Optimize(root, required, environment);
							REQUIRE(selected.best);
							auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best,
							                                                         provider, budget, *planner.binder);
							owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
							if (!limit) {
								REQUIRE(budget.GetConsumedWork() == 0);
							}
						} else {
							planner.Optimize();
							PhysicalPlanGenerator generator(*con.context);
							owner.physical_plan = generator.Plan(std::move(planner.plan));
						}
						owner.properties.always_require_rebind = false;
						fixed_root = owner.physical_plan->Root();
						vector<duckdb::reference<PhysicalOperator>> pending {owner.physical_plan->Root()};
						idx_t scans = 0, limits = 0;
						while (!pending.empty()) {
							auto &op = pending.back().get();
							pending.pop_back();
							REQUIRE(op.type != PhysicalOperatorType::STREAMING_SAMPLE);
							if (op.type == PhysicalOperatorType::TABLE_SCAN) {
								scans++;
								scan_complete_bound = double(MaxValue<idx_t>(op.estimated_cardinality, 1));
								REQUIRE(op.Cast<PhysicalTableScan>().extra_info.sample_options);
							}
							if (op.type == PhysicalOperatorType::LIMIT ||
							    op.type == PhysicalOperatorType::STREAMING_LIMIT) {
								limits++;
								REQUIRE((op.type == PhysicalOperatorType::LIMIT) ==
								        (cbo && mode.threads > 1 && mode.preserve));
								if (op.type == PhysicalOperatorType::STREAMING_LIMIT) {
									REQUIRE(op.Cast<PhysicalStreamingLimit>().parallel == !mode.preserve);
								}
							}
							for (auto &child : op.children) {
								pending.push_back(child.get());
							}
						}
						REQUIRE(scans == 1);
						REQUIRE(limits == (percentage ? 0 : 1));
					}
					con.Commit();
					int64_t expected_count = 0, expected_sum = 0;
					RandomEngine random(42);
					if (percentage) {
						for (idx_t offset = 0; offset < population; offset += STANDARD_VECTOR_SIZE) {
							if (random.NextRandom() <= 0.5) {
								expected_count += STANDARD_VECTOR_SIZE;
								expected_sum +=
								    int64_t(STANDARD_VECTOR_SIZE) * int64_t(2 * offset + STANDARD_VECTOR_SIZE - 1) / 2;
							}
						}
					} else {
						const auto parity = random.NextRandom() >= 0.5 ? 0 : 1;
						expected_count = population / 2;
						expected_sum = expected_count * (expected_count - 1 + parity);
					}
					for (idx_t repeat = 0; repeat < 2; repeat++) {
						CAPTURE(repeat);
						auto &config = ClientConfig::GetConfig(*con.context);
						config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
							REQUIRE(&data.physical_plan->Root() == fixed_root.get());
							return PhysicalResultCollector::GetResultCollector(context, data);
						};
						{
							auto result = prepared->Submit();
							result->Materialize();
							bool progressed = false;
							for (idx_t step = 0; step < 1000; step++) {
								auto state = result->ExecuteTask();
								REQUIRE(!IsTerminal(state));
								ProgressData progress;
								auto &executor = Executor::Get(*con.context);
								auto unknown = executor.GetPipelinesProgress(progress);
								// A finished scan contributes its full source cardinality to the summed progress.
								if (!unknown && progress.IsValid() && progress.done > 0 &&
								    progress.done < MinValue(progress.total, scan_complete_bound) &&
								    executor.GetCompletedPipelines() == 0) {
									progressed = true;
									break;
								}
							}
							REQUIRE(progressed);
							con.Interrupt();
							result->Complete();
							REQUIRE(result->HasError());
							REQUIRE(result->GetErrorObject().Type() == ExceptionType::INTERRUPT);
						}
						{
							auto result = prepared->Execute();
							REQUIRE_NO_FAIL(*result);
							auto rows = result->Collection().GetRows();
							REQUIRE(result->Collection().Count() == 1);
							REQUIRE(rows.GetValue(0, 0).GetValue<int64_t>() == expected_count);
							REQUIRE(rows.GetValue(1, 0).GetValue<int64_t>() == expected_sum);
						}
						config.get_result_collector = nullptr;
					}
				}
			}
		}
	}
}

TEST_CASE("SYSTEM row sampling can stream the same batch capable input under a small memory budget",
          "[cbo][cbo_sample_mode_competition]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE sample_mode_memory AS SELECT i::BIGINT i FROM "
	                          "range(1000000) t(i); SET memory_limit='4MB'"));
	const string sql = "SELECT count(*),sum(i) FROM sample_mode_memory USING SAMPLE 500000 ROWS (system,42)";
	for (bool pushdown : {false, true}) {
		REQUIRE_NO_FAIL(con.Query(string("SET disabled_optimizers='") + (pushdown ? "" : "sampling_pushdown") + "'"));
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			CAPTURE(pushdown, limit);
			auto prepared = con.Prepare(sql);
			auto reference = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			REQUIRE_FALSE(reference->HasError());
			optional_ptr<PhysicalOperator> fixed_root, native_root;
			con.BeginTransaction();
			{
				Parser parser(*con.context);
				parser.ParseQuery(sql);
				Planner planner(*con.context);
				planner.CreatePlan(std::move(parser.statements[0]));
				Memo memo;
				auto root = memo.InsertLogicalPlan(std::move(planner.plan));
				SearchBudget budget(*con.context, limit);
				NativeStatisticsProvider statistics(*con.context, memo, budget);
				PhysicalSearchSession provider(*con.context, memo, statistics);
				SearchEngine engine(memo, statistics, budget, provider);
				RequiredProperties required;
				required.columns = provider.GetOutputColumns(root, budget);
				SearchEnvironment environment;
				environment.resources.memory_limit_bytes = 1024 * 1024;
				environment.resources.max_threads = 2;
				environment.topology.workers_per_host = 2;
				auto selected = engine.Optimize(root, required, environment);
				REQUIRE(selected.best);
				REQUIRE(selected.best->cost.peak_memory_bytes <= environment.resources.memory_limit_bytes);
				idx_t samples = 0;
				vector<shared_ptr<const CostContext>> pending {selected.best};
				while (!pending.empty()) {
					auto node = pending.back();
					pending.pop_back();
					auto &recipe = provider.GetParameters(*node);
					if (recipe.GetProgram<NativeSampleRecipe>()) {
						samples++;
						auto program = recipe.GetProgram<NativeSampleRecipe>()->Copy();
						const auto &winner = memo.GetPhysicalExpression(node->physical_expression);
						SearchBudget probe_budget(*con.context, 100000);
						NativeStatisticsProvider probe_stats(*con.context, memo, probe_budget);
						PhysicalSearchSession probe(*con.context, memo, probe_stats);
						auto alternatives = CollectTemplatesForTest(probe, winner.origin, probe_budget);
						REQUIRE(alternatives.complete);
						REQUIRE(alternatives.expressions.size() == 4);
						for (idx_t i = 0; i < alternatives.expressions.size(); i++) {
							const auto &entry = alternatives.expressions[i];
							auto variant = entry.physical.op->TryCast<cbo::PhysicalSample>();
							REQUIRE(variant);
							CHECK(variant->pushed == (i < 2));
							CHECK(variant->ordered == (i % 2 == 1));
							CHECK(entry.children == memo.GetChildGroups(winner.origin));
						}
						REQUIRE(node->cost.total >= node->children.at(0)->cost.total);
						const auto &definition = winner.op;
						REQUIRE(definition);
						const auto sample = definition->TryCast<cbo::PhysicalSample>();
						REQUIRE(sample);
						REQUIRE(sample->CostModel());
						CHECK(sample->ordered);
						CHECK(sample->SerialInput());
						CHECK(sample->pushed == program.scan_pushdown);
						REQUIRE(program.limit_mode == NativeSampleLimitMode::STREAMING_ORDERED);
						REQUIRE(node->children[0]->properties.native_source_batch_index);
						REQUIRE(*node->children[0]->properties.native_source_batch_index);
						REQUIRE(node->children[0]->key->environment.resources.max_threads == 1);
						REQUIRE(provider.GetParameters(*node->children[0]).implementation ==
						        NativePhysicalImplementation::TABLE_SCAN);
						RequiredProperties batch_required;
						batch_required.columns = provider.GetOutputColumns(node->key->group, budget);
						batch_required.native_source_batch_index = false;
						auto roomy = environment;
						roomy.resources.memory_limit_bytes = 64 * 1024 * 1024;
						auto batch = engine.Optimize(node->key->group, batch_required, roomy);
						REQUIRE(batch.best);
						const auto &batch_definition = memo.GetPhysicalExpression(batch.best->physical_expression).op;
						REQUIRE(batch_definition);
						REQUIRE(batch_definition->TryCast<cbo::PhysicalSample>());
						CHECK_FALSE(batch_definition->TryCast<cbo::PhysicalSample>()->ordered);
						CHECK_FALSE(batch_definition->Matches(*definition));
						REQUIRE(
						    provider.GetParameters(*batch.best).GetProgram<NativeSampleRecipe>()->Copy().limit_mode ==
						    NativeSampleLimitMode::BATCH);
						REQUIRE(*batch.best->children[0]->properties.native_source_batch_index);
					}
					for (auto &child : node->children) {
						pending.push_back(child);
					}
				}
				REQUIRE(samples == 1);
				auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget,
				                                                         *planner.binder);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
				owner.properties.always_require_rebind = false;
				fixed_root = owner.physical_plan->Root();
				Parser native_parser(*con.context);
				native_parser.ParseQuery(sql);
				Planner native_planner(*con.context);
				native_planner.CreatePlan(std::move(native_parser.statements[0]));
				native_planner.Optimize();
				PhysicalPlanGenerator generator(*con.context);
				auto &native = *ClientData::Get(*con.context).prepared_statements.at(Identifier(reference->GetName()));
				native.physical_plan = generator.Plan(std::move(native_planner.plan));
				native.properties.always_require_rebind = false;
				native_root = native.physical_plan->Root();
				if (!limit) {
					REQUIRE(budget.GetConsumedWork() == 0);
				}
			}
			con.Commit();
			RandomEngine random(42);
			const int64_t parity = random.NextRandom() >= 0.5 ? 0 : 1;
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				for (bool native : {false, true}) {
					auto &config = ClientConfig::GetConfig(*con.context);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == (native ? native_root.get() : fixed_root.get()));
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto result = native ? reference->Execute() : prepared->Execute();
					REQUIRE_NO_FAIL(*result);
					config.get_result_collector = nullptr;
					REQUIRE(result->Collection().Count() == 1);
					auto rows = result->Collection().GetRows();
					REQUIRE(rows.GetValue(0, 0).GetValue<int64_t>() == 500000);
					REQUIRE(rows.GetValue(1, 0).GetValue<int64_t>() == 500000LL * (499999 + parity));
				}
			}
		}
	}
}

#ifndef DUCKDB_NO_THREADS
namespace {
struct ParallelSampleSource {
	static constexpr idx_t ROWS = 65536;
	struct Control {
		std::mutex lock;
		std::condition_variable started;
		std::map<std::thread::id, idx_t> produced;
		atomic<idx_t> active {0};
		idx_t initialized = 0;
		idx_t pipeline_threads = 0;
		bool await_parallel = false;
		bool timed_out = false;
	};
	struct Info : TableFunctionInfo {
		explicit Info(shared_ptr<Control> control_p) : control(std::move(control_p)) {
		}
		shared_ptr<Control> control;
	};
	struct Data : TableFunctionData {
		explicit Data(shared_ptr<Control> control_p) : control(std::move(control_p)) {
		}
		shared_ptr<Control> control;
		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<Data>(control);
		}
		bool Equals(const FunctionData &other) const override {
			return control.get() == other.Cast<Data>().control.get();
		}
	};
	struct State : GlobalTableFunctionState {
		explicit State(shared_ptr<Control> control_p) : control(std::move(control_p)) {
			control->active++;
			control->initialized++;
			control->produced.clear();
			control->timed_out = false;
			control->pipeline_threads = 0;
		}
		~State() override {
			control->active--;
		}
		idx_t MaxThreads() const override {
			return 2;
		}
		shared_ptr<Control> control;
		atomic<idx_t> next {0};
	};
	static unique_ptr<FunctionData> Bind(ClientContext &, TableFunctionBindInput &input, vector<LogicalType> &types,
	                                     vector<Identifier> &names) {
		types = {LogicalType::BIGINT, LogicalType::VARCHAR};
		names = {"i", "s"};
		return make_uniq<Data>(input.info->Cast<Info>().control);
	}
	static unique_ptr<GlobalTableFunctionState> Init(ClientContext &, TableFunctionInitInput &input) {
		return make_uniq<State>(input.bind_data->Cast<Data>().control);
	}
	static unique_ptr<LocalTableFunctionState> InitLocal(ExecutionContext &, TableFunctionInitInput &input,
	                                                     GlobalTableFunctionState *global) {
		auto &control = *global->Cast<State>().control;
		std::lock_guard<std::mutex> guard(control.lock);
		control.pipeline_threads = input.max_threads;
		return make_uniq<LocalTableFunctionState>();
	}
	static void Scan(ClientContext &, TableFunctionInput &input, DataChunk &output) {
		auto &state = input.global_state->Cast<State>();
		const auto offset = state.next.fetch_add(STANDARD_VECTOR_SIZE);
		if (offset >= ROWS) {
			output.SetChildCardinality(0);
			return;
		}
		const auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, ROWS - offset);
		{
			std::unique_lock<std::mutex> guard(state.control->lock);
			auto &produced = state.control->produced[std::this_thread::get_id()];
			if (!produced && state.control->await_parallel) {
				state.control->started.notify_all();
				if (!state.control->started.wait_for(guard, std::chrono::seconds(5),
				                                     [&] { return state.control->produced.size() == 2; })) {
					state.control->timed_out = true;
				}
			}
			produced += count;
		}
		{
			auto integers = FlatVector::Writer<int64_t>(output.data[0], count);
			auto strings = FlatVector::Writer<string_t>(output.data[1], count);
			for (idx_t row = 0; row < count; row++) {
				const auto i = offset + row;
				integers.WriteValue(int64_t(i));
				if (i % 11 == 0) {
					strings.WriteNull();
				} else {
					const auto payload = string(32 + i % 61, 'x');
					strings.WriteValue(string_t(payload));
				}
			}
		}
		output.SetChildCardinality(count);
	}
	static shared_ptr<Control> Register(Connection &con) {
		auto control = make_shared_ptr<Control>();
		con.BeginTransaction();
		TableFunction function("sample_parallel_source", {}, Scan, Bind);
		function.init_global = Init;
		function.init_local = InitLocal;
		function.order_preservation_type = OrderPreservationType::NO_ORDER;
		function.function_info = make_shared_ptr<Info>(control);
		function.cardinality = [](ClientContext &, const FunctionData *) {
			return make_uniq<NodeStatistics>(ROWS);
		};
		CreateTableFunctionInfo info(function);
		Catalog::GetSystemCatalog(*con.context).CreateTableFunction(*con.context, info);
		con.Commit();
		return control;
	}
};
} // namespace

TEST_CASE("Fixed SAMPLE execution uses real workers and preserves mandatory serial streams",
          "[cbo][cbo_sample_workers]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET external_threads=1; SET preserve_insertion_order=false"));
	auto control = ParallelSampleSource::Register(con);
	struct SampleCase {
		string spec;
		bool parallel;
		idx_t exact_count;
	};
	const vector<SampleCase> cases {{"1000 ROWS (reservoir)", true, 1000},
	                                {"50 PERCENT (reservoir)", true, ParallelSampleSource::ROWS / 2},
	                                {"50 PERCENT (bernoulli)", true, 0},
	                                {"50 PERCENT (system)", true, 0},
	                                {"1000 ROWS (system)", false, 1000},
	                                {"1000 ROWS (reservoir,42)", false, 1000},
	                                {"50 PERCENT (reservoir,42)", false, ParallelSampleSource::ROWS / 2},
	                                {"50 PERCENT (bernoulli,42)", false, 0},
	                                {"50 PERCENT (system,42)", false, 0},
	                                {"1000 ROWS (system,42)", false, 1000}};
	for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
		for (auto &entry : cases) {
			for (bool cbo : {false, true}) {
				CAPTURE(limit, entry.spec, cbo);
				const auto initializations = control->initialized;
				const string sql = "SELECT * FROM sample_parallel_source() USING SAMPLE " + entry.spec;
				auto prepared = con.Prepare(sql);
				REQUIRE_FALSE(prepared->HasError());
				optional_ptr<PhysicalOperator> fixed_root;
				con.BeginTransaction();
				{
					Parser parser(*con.context);
					parser.ParseQuery(sql);
					Planner planner(*con.context);
					planner.CreatePlan(std::move(parser.statements[0]));
					auto &owner =
					    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
					if (cbo) {
						Memo memo;
						auto root = memo.InsertLogicalPlan(std::move(planner.plan));
						SearchBudget budget(*con.context, limit);
						NativeStatisticsProvider statistics(*con.context, memo, budget);
						PhysicalSearchSession provider(*con.context, memo, statistics);
						SearchEngine engine(memo, statistics, budget, provider);
						RequiredProperties required;
						required.columns = provider.GetOutputColumns(root, budget);
						auto selected = engine.Optimize(root, required);
						REQUIRE(selected.best);
						auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider,
						                                                         budget, *planner.binder);
						owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
						if (!limit) {
							REQUIRE(budget.GetConsumedWork() == 0);
						}
					} else {
						planner.Optimize();
						PhysicalPlanGenerator generator(*con.context);
						owner.physical_plan = generator.Plan(std::move(planner.plan));
					}
					owner.properties.always_require_rebind = false;
					fixed_root = owner.physical_plan->Root();
					vector<reference<PhysicalOperator>> pending {owner.physical_plan->Root()};
					idx_t samplers = 0;
					while (!pending.empty()) {
						auto &op = pending.back().get();
						pending.pop_back();
						if (op.type == PhysicalOperatorType::STREAMING_SAMPLE ||
						    op.type == PhysicalOperatorType::RESERVOIR_SAMPLE) {
							samplers++;
							REQUIRE(op.children.size() == 1);
							REQUIRE((*op.children.begin()).get().type == PhysicalOperatorType::TABLE_SCAN);
						}
						for (auto &child : op.children) {
							pending.push_back(child);
						}
					}
					REQUIRE(samplers == 1);
				}
				con.Commit();
				REQUIRE(control->initialized == initializations);
				vector<bool> previous;
				for (idx_t repeat = 0; repeat < 2; repeat++) {
					CAPTURE(repeat);
					control->await_parallel = entry.parallel;
					auto &config = ClientConfig::GetConfig(*con.context);
					config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
						REQUIRE(&data.physical_plan->Root() == fixed_root.get());
						return PhysicalResultCollector::GetResultCollector(context, data);
					};
					auto result = prepared->Execute();
					config.get_result_collector = nullptr;
					REQUIRE_NO_FAIL(*result);
					REQUIRE_FALSE(control->timed_out);
					REQUIRE(control->active == 0);
					REQUIRE(control->pipeline_threads == (entry.parallel ? 2 : 1));
					REQUIRE(control->produced.size() == (entry.parallel ? 2 : 1));
					idx_t input_rows = 0;
					for (auto &worker : control->produced) {
						REQUIRE(worker.second > 0);
						input_rows += worker.second;
					}
					REQUIRE(input_rows <= ParallelSampleSource::ROWS);
					if (entry.spec.find("PERCENT") != string::npos || entry.spec.find("reservoir") != string::npos) {
						REQUIRE(input_rows == ParallelSampleSource::ROWS);
					}
					const auto count = result->Collection().Count();
					REQUIRE(count <= ParallelSampleSource::ROWS);
					if (entry.exact_count) {
						REQUIRE(count == entry.exact_count);
					}
					vector<bool> seen(ParallelSampleSource::ROWS, false);
					auto rows = result->Collection().GetRows();
					for (idx_t row = 0; row < count; row++) {
						const auto i = rows.GetValue(0, row).GetValue<int64_t>();
						REQUIRE(i >= 0);
						REQUIRE(i < int64_t(ParallelSampleSource::ROWS));
						REQUIRE_FALSE(seen[idx_t(i)]);
						seen[idx_t(i)] = true;
						const auto payload = rows.GetValue(1, row);
						if (i % 11 == 0) {
							REQUIRE(payload.IsNull());
						} else {
							REQUIRE(payload.ToString() == string(32 + idx_t(i) % 61, 'x'));
						}
					}
					if (repeat && entry.spec.find(",42") != string::npos) {
						REQUIRE(seen == previous);
					}
					previous = std::move(seen);
				}
				REQUIRE(control->initialized == initializations + 2);
			}
		}
	}
}

#endif

#ifndef DUCKDB_NO_THREADS
namespace {
struct SampleScanWorkerObserver : ClientContextState {
	table_function_t original_scan = nullptr;
	table_function_init_local_t original_init = nullptr;
	std::mutex lock;
	std::condition_variable started;
	std::map<std::thread::id, idx_t> produced;
	idx_t pipeline_threads = 0;
	idx_t rows = 0;
	int64_t sum = 0;
	bool expect_parallel = false;
	bool timed_out = false;
	bool inconsistent_cap = false;

	static shared_ptr<SampleScanWorkerObserver> Get(ClientContext &context) {
		return context.GetContext().GetRegisteredState().Get<SampleScanWorkerObserver>("cbo-sample-scan-workers");
	}
	static unique_ptr<LocalTableFunctionState> Init(ExecutionContext &context, TableFunctionInitInput &input,
	                                                GlobalTableFunctionState *global) {
		auto observer = Get(context.client);
		auto result = observer->original_init(context, input, global);
		std::lock_guard<std::mutex> guard(observer->lock);
		if (observer->pipeline_threads && observer->pipeline_threads != input.max_threads) {
			observer->inconsistent_cap = true;
		}
		observer->pipeline_threads = input.max_threads;
		return result;
	}
	static void Scan(ClientContext &context, TableFunctionInput &input, DataChunk &output) {
		auto observer = Get(context);
		observer->original_scan(context, input, output);
		if (!output.size()) {
			return;
		}
		int64_t chunk_sum = 0;
		auto values = output.data[0].Values<int64_t>();
		for (auto value : values) {
			chunk_sum += value.GetValue();
		}
		std::unique_lock<std::mutex> guard(observer->lock);
		auto &produced = observer->produced[std::this_thread::get_id()];
		if (!produced && observer->expect_parallel) {
			observer->started.notify_all();
			if (!observer->started.wait_for(guard, std::chrono::seconds(5),
			                                [&] { return observer->produced.size() == 2; })) {
				observer->timed_out = true;
			}
		}
		produced += output.size();
		observer->rows += output.size();
		observer->sum += chunk_sum;
	}
	void Reset(bool parallel) {
		std::lock_guard<std::mutex> guard(lock);
		produced.clear();
		pipeline_threads = 0;
		rows = 0;
		sum = 0;
		expect_parallel = parallel;
		timed_out = false;
		inconsistent_cap = false;
	}
};
} // namespace

TEST_CASE("Fused SYSTEM sampling costs the workers used by the built in scan", "[cbo][cbo_sample_scan_workers]") {
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t population = 4194304;
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET external_threads=1; CREATE TABLE sample_worker_scan AS "
	                          "SELECT i::BIGINT i FROM range(4194304) t(i)"));
	auto observer = make_shared_ptr<SampleScanWorkerObserver>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-sample-scan-workers", observer);
	struct Mode {
		idx_t threads;
		bool preserve;
	};
	const vector<Mode> modes {{1, true}, {2, true}, {2, false}};
	for (auto mode : modes) {
		REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(mode.threads) +
		                          "; SET preserve_insertion_order=" + string(mode.preserve ? "true" : "false")));
		for (idx_t limit : {idx_t(0), idx_t(1000000)}) {
			for (bool percentage : {true, false}) {
				for (bool cbo : {false, true}) {
					CAPTURE(mode.threads, mode.preserve, limit, percentage, cbo);
					const string sql = "SELECT count(*),sum(i) FROM sample_worker_scan USING SAMPLE " +
					                   string(percentage ? "50 PERCENT" : "2097152 ROWS") + " (system,42)";
					auto prepared = con.Prepare(sql);
					REQUIRE_FALSE(prepared->HasError());
					optional_ptr<PhysicalOperator> fixed_root;
					idx_t cost_threads = 0;
					con.BeginTransaction();
					{
						Parser parser(*con.context);
						parser.ParseQuery(sql);
						Planner planner(*con.context);
						planner.CreatePlan(std::move(parser.statements[0]));
						auto &owner =
						    *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
						if (cbo) {
							Memo memo;
							auto root = memo.InsertLogicalPlan(std::move(planner.plan));
							SearchBudget budget(*con.context, limit);
							NativeStatisticsProvider statistics(*con.context, memo, budget);
							SampleBatchConsumerProvider provider(*con.context, memo, statistics,
							                                     mode.threads > 1 && mode.preserve && !percentage);
							SearchEngine engine(memo, statistics, budget, provider);
							RequiredProperties required;
							required.columns = provider.GetOutputColumns(root, budget);
							SearchEnvironment environment;
							environment.resources.max_threads = mode.threads;
							environment.topology.workers_per_host = mode.threads;
							auto selected = engine.Optimize(root, required, environment);
							REQUIRE(selected.best);
							vector<shared_ptr<const CostContext>> pending {selected.best};
							idx_t samples = 0;
							while (!pending.empty()) {
								auto node = pending.back();
								pending.pop_back();
								if (provider.GetParameters(*node).GetProgram<NativeSampleRecipe>()) {
									samples++;
									REQUIRE(provider.GetParameters(*node).implementation ==
									        NativePhysicalImplementation::SAMPLE_SCAN);
									cost_threads = node->cost.threads;
								}
								for (auto &child : node->children) {
									pending.push_back(child);
								}
							}
							REQUIRE(samples == 1);
							auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best,
							                                                         provider, budget, *planner.binder);
							owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
							if (!limit) {
								REQUIRE(budget.GetConsumedWork() == 0);
							}
						} else {
							planner.Optimize();
							PhysicalPlanGenerator generator(*con.context);
							owner.physical_plan = generator.Plan(std::move(planner.plan));
						}
						owner.properties.always_require_rebind = false;
						fixed_root = owner.physical_plan->Root();
						vector<reference<PhysicalOperator>> pending {owner.physical_plan->Root()};
						idx_t scans = 0, limits = 0;
						while (!pending.empty()) {
							auto &op = pending.back().get();
							pending.pop_back();
							REQUIRE(op.type != PhysicalOperatorType::STREAMING_SAMPLE);
							if (op.type == PhysicalOperatorType::TABLE_SCAN) {
								scans++;
								auto &scan = op.Cast<PhysicalTableScan>();
								REQUIRE(scan.extra_info.sample_options);
								REQUIRE(scan.extra_info.sample_options->is_percentage == percentage);
								REQUIRE(scan.function.function);
								REQUIRE(scan.function.init_local);
								observer->original_scan = scan.function.function;
								observer->original_init = scan.function.init_local;
								scan.function.function = SampleScanWorkerObserver::Scan;
								scan.function.init_local = SampleScanWorkerObserver::Init;
							}
							if (op.type == PhysicalOperatorType::LIMIT ||
							    op.type == PhysicalOperatorType::STREAMING_LIMIT) {
								limits++;
								REQUIRE((op.type == PhysicalOperatorType::LIMIT) ==
								        (cbo && mode.threads > 1 && mode.preserve));
							}
							for (auto &child : op.children) {
								pending.push_back(child);
							}
						}
						REQUIRE(scans == 1);
						REQUIRE(limits == (percentage ? 0 : 1));
					}
					con.Commit();
					const auto expected_threads = mode.threads > 1 && (percentage || !mode.preserve || cbo) ? 2 : 1;
					for (idx_t repeat = 0; repeat < 2; repeat++) {
						CAPTURE(repeat);
						observer->Reset(expected_threads == 2);
						auto &config = ClientConfig::GetConfig(*con.context);
						config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
							REQUIRE(&data.physical_plan->Root() == fixed_root.get());
							return PhysicalResultCollector::GetResultCollector(context, data);
						};
						auto result = prepared->Execute();
						config.get_result_collector = nullptr;
						REQUIRE_NO_FAIL(*result);
						REQUIRE_FALSE(observer->timed_out);
						REQUIRE_FALSE(observer->inconsistent_cap);
						REQUIRE(observer->pipeline_threads == expected_threads);
						REQUIRE(observer->produced.size() == idx_t(expected_threads));
						for (auto &worker : observer->produced) {
							REQUIRE(worker.second > 0);
						}
						auto rows = result->Collection().GetRows();
						REQUIRE(result->Collection().Count() == 1);
						const auto count = rows.GetValue(0, 0).GetValue<int64_t>();
						const auto sum = rows.GetValue(1, 0).GetValue<int64_t>();
						if (percentage) {
							REQUIRE(count == int64_t(observer->rows));
							REQUIRE(sum == observer->sum);
						} else {
							RandomEngine random(42);
							const auto parity = random.NextRandom() >= 0.5 ? 0 : 1;
							REQUIRE(count == int64_t(population / 2));
							REQUIRE(sum == count * (count - 1 + parity));
						}
						if (cbo) {
							REQUIRE(cost_threads == observer->pipeline_threads);
						}
					}
				}
			}
		}
	}
	con.context->GetContext().GetRegisteredState().Remove("cbo-sample-scan-workers");
}
#endif

TEST_CASE("Native source optimization requests reserve zero for the generic template request",
          "[cbo][cbo_context_lifecycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT 42 x");
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.native_source_order = OrderPreservationType::INSERTION_ORDER;
	auto seeds = provider.GetSeedCandidates(root, required, {}, budget);
	REQUIRE_FALSE(seeds.empty());
	for (auto &seed : seeds) {
		REQUIRE(seed.optimization_request > 0);
	}
	auto generic = CollectCandidatesForTest(provider, memo, root, required, {}, budget);
	REQUIRE(generic.complete);
	REQUIRE_FALSE(generic.candidates.empty());
	for (auto &candidate : generic.candidates) {
		REQUIRE(candidate.optimization_request == 0);
	}
	con.Rollback();
}

TEST_CASE("Native SAMPLE recipes retain native cardinality without changing sampling programs",
          "[cbo][cbo_a5_sample_hint]") {
	const auto shape = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(shape, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=false; "
	                          "CREATE TABLE sample_hint AS SELECT CASE WHEN i=3 THEN NULL ELSE i::INTEGER END i "
	                          "FROM range(1,6) t(i)"));
	if (shape != 3) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='sampling_pushdown'"));
	}
	string sql = "SELECT * FROM sample_hint USING SAMPLE 50 PERCENT (";
	sql += shape == 1 || shape == 3 ? "system,42)" : (shape == 2 ? "reservoir,42)" : "bernoulli,42)");
	if (shape >= 4) {
		sql = "SELECT * FROM (SELECT * FROM (" + sql + ") q LIMIT 10) t USING SAMPLE ";
		sql += shape == 4 ? "50 PERCENT (bernoulli,43)" : "1 ROWS (system,43)";
	}
	auto prepared = con.Prepare(sql);
	auto reference = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	REQUIRE_FALSE(reference->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	vector<shared_ptr<const CostContext>> pending {selected.best};
	idx_t samples = 0;
	idx_t scans = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		const auto &recipe = provider.GetParameters(*plan);
		if (recipe.implementation == NativePhysicalImplementation::SAMPLE ||
		    recipe.implementation == NativePhysicalImplementation::SAMPLE_SCAN) {
			const bool outer = shape >= 4 && samples == 0;
			samples++;
			scans += recipe.implementation == NativePhysicalImplementation::SAMPLE_SCAN;
			REQUIRE(plan->statistics);
			REQUIRE(plan->baseline_statistics);
			REQUIRE(recipe.GetProgram<NativeSampleRecipe>());
			const double rows = outer ? (shape == 4 ? 1.25 : 1.0) : 2.5;
			const idx_t plan_rows = outer ? 1 : 2;
			CHECK(plan->statistics->GetCardinalityForCost().GetDouble() == rows);
			CHECK(plan->baseline_statistics->GetCardinalityForCost().GetDouble() == rows);
			CHECK(plan->input.output.global_rows == rows);
			CHECK(plan->statistics->GetCardinalityForPlan() == plan_rows);
			CHECK(recipe.estimated_cardinality == plan_rows);
			auto program = recipe.GetProgram<NativeSampleRecipe>()->Copy();
			CHECK(program.input_cardinality == (outer ? 2 : 5));
			if (outer && shape == 5) {
				CHECK(program.row_limit == 1);
				CHECK(program.options->sample_rate == 0.5);
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	CHECK(samples == (shape >= 4 ? 2 : 1));
	CHECK(scans == (shape == 3 ? 1 : 0));
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	Parser native_parser(*con.context);
	native_parser.ParseQuery(sql);
	Planner native_planner(*con.context);
	native_planner.CreatePlan(std::move(native_parser.statements[0]));
	PhysicalPlanGenerator generator(*con.context);
	auto &native = *ClientData::Get(*con.context).prepared_statements.at(Identifier(reference->GetName()));
	native.physical_plan = generator.Plan(std::move(native_planner.plan));
	native.properties.always_require_rebind = false;
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			rows.push_back(result.Collection().GetValue(0, row).ToString());
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto expected = reference->Execute();
		REQUIRE_NO_FAIL(*expected);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == physical_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		auto actual = prepared->Execute();
		config.get_result_collector = nullptr;
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == tuples(*expected));
	}
}

TEST_CASE("Native SAMPLE prices fractional selected statistics after LIMIT", "[cbo][cbo_review_r5]") {
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_fractional(i INTEGER); "
	                          "INSERT INTO sample_fractional VALUES (1),(2),(3),(4),(5)"));
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo,
	                               "SELECT * FROM (SELECT * FROM (SELECT * FROM sample_fractional "
	                               "USING SAMPLE 50 PERCENT (bernoulli,42)) q LIMIT 10) t "
	                               "USING SAMPLE 50 PERCENT (bernoulli,43)");
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t samples = 0;
	bool fractional_input = false;
	while (!pending.empty()) {
		auto plan = std::move(pending.back());
		pending.pop_back();
		if (plan->input.operation == CostOperation::SAMPLE) {
			samples++;
			REQUIRE(plan->children.size() == 1);
			REQUIRE(plan->input.inputs.size() == 1);
			auto rows = plan->children[0]->statistics->GetCardinalityForCost().GetDouble();
			REQUIRE(plan->input.inputs[0].global_rows == rows);
			REQUIRE(plan->input.inputs[0].local_rows == rows);
			REQUIRE(plan->input.output.global_rows == rows * 0.5);
			REQUIRE(plan->input.output.local_rows == rows * 0.5);
			REQUIRE(plan->statistics->GetCardinalityForCost().GetDouble() == rows * 0.5);
			fractional_input |= rows == 2.5;
		}
		for (const auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(samples == 2);
	REQUIRE(fractional_input);
	if (!limit) {
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("Native scaled cross product statistics stay intact at finite cost boundaries", "[cbo][cbo_review_r6]") {
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE scaled_cost_source(i BIGINT); INSERT INTO scaled_cost_source VALUES (1)"));
	con.BeginTransaction();
	string sql = "SELECT 1 FROM ";
	for (idx_t i = 0; i < 18; i++) {
		if (i) {
			sql += " CROSS JOIN ";
		}
		sql += "scaled_cost_source t" + std::to_string(i);
	}
	sql += " LIMIT 1";
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	vector<reference<LogicalOperator>> sources {*planner.plan};
	while (!sources.empty()) {
		auto &node = sources.back().get();
		sources.pop_back();
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			// Only source estimates are enlarged; native cross product derivation remains unchanged.
			node.Cast<LogicalGet>().function.cardinality = [](ClientContext &, const FunctionData *) {
				return make_uniq<NodeStatistics>(idx_t(1) << 60);
			};
		}
		for (const auto &child : node.children) {
			sources.push_back(*child);
		}
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	vector<shared_ptr<const NativeStatisticsSnapshot>> scaled;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto expression = GroupExpressionId(i);
		if (memo.GetOperatorSnapshot(expression).GetOperator().type != LogicalOperatorType::LOGICAL_CROSS_PRODUCT) {
			continue;
		}
		auto snapshot = statistics.GetGroupStatisticsSnapshot(memo.GetExpressionGroup(expression));
		if (std::isinf(snapshot->GetCardinalityForCost().GetDouble())) {
			scaled.push_back(std::move(snapshot));
		}
	}
	REQUIRE_FALSE(scaled.empty());
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
	REQUIRE(result.best->statistics->GetCardinalityForCost().GetDouble() == 1);
	REQUIRE(result.best->baseline_statistics->GetCardinalityForCost().GetDouble() == 1);
	REQUIRE(result.best->input.output.global_rows == 1);
	REQUIRE(result.best->input.output.local_rows == 1);
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t saturated = 0;
	while (!pending.empty()) {
		auto plan = std::move(pending.back());
		pending.pop_back();
		REQUIRE(plan->IsExecutable());
		REQUIRE(std::isfinite(plan->cost.total));
		REQUIRE(std::isfinite(plan->cost.cpu_work));
		REQUIRE(std::isfinite(plan->cost.read_bytes));
		REQUIRE(std::isfinite(plan->cost.write_bytes));
		REQUIRE(std::isfinite(plan->cost.peak_memory_bytes));
		REQUIRE(std::isfinite(plan->input.output.global_rows));
		REQUIRE(plan->input.output.local_rows == plan->input.output.global_rows);
		for (const auto &input : plan->input.inputs) {
			REQUIRE(std::isfinite(input.global_rows));
			REQUIRE(input.local_rows == input.global_rows);
		}
		for (const auto &snapshot : scaled) {
			if (snapshot->group == plan->key->group) {
				saturated++;
				REQUIRE(
				    plan->statistics->GetCardinalityForCost().HasSameRepresentation(snapshot->GetCardinalityForCost()));
				REQUIRE(plan->input.output.global_rows == std::numeric_limits<double>::max());
			}
		}
		for (const auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(saturated == scaled.size());
	if (!limit) {
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

namespace {
class SelectedEnforcerProvider : public PhysicalSearchSession {
public:
	SelectedEnforcerProvider(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics)
	    : PhysicalSearchSession(context, memo, statistics), memo(memo) {
	}
	SearchCandidateBatch GetEnforcers(const CostContext &selected, SearchBudget &budget,
	                                  optional_ptr<RequestCursor> cursor = nullptr) override {
		requests++;
		CHECK(selected.state == CostContextState::COSTING);
		REQUIRE(selected.statistics);
		REQUIRE(selected.baseline_statistics);
		CHECK_FALSE(selected.properties.Satisfies(selected.key->required, selected.key->environment.topology));
		for (const auto &child : selected.children) {
			CHECK(child->IsExecutable());
		}
		for (auto id : memo.GetGroupExpressions(selected.key->group)) {
			seed_metadata |= !memo.IsLogicalExpression(id) && memo.GetPhysicalExpression(id).enforcer;
		}
		return PhysicalSearchSession::GetEnforcers(selected, budget, cursor);
	}
	SearchCandidateBatch PrepareCandidate(GroupExpressionId expression, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		prepared += memo.GetPhysicalExpression(expression).enforcer;
		return PhysicalSearchSession::PrepareCandidate(expression, required, environment, budget, cursor);
	}
	const Memo &memo;
	idx_t requests = 0;
	idx_t prepared = 0;
	bool seed_metadata = false;
};
} // namespace

TEST_CASE("Native enforcer jobs activate existing seed templates only after selected property checks",
          "[cbo][cbo_review_r2]") {
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE native_enforcer_source(i INTEGER); "
	                          "INSERT INTO native_enforcer_source VALUES (3),(1),(2)"));
	con.BeginTransaction();
	Memo memo;
	auto root = BindCandidateQuery(con, memo, "SELECT i FROM native_enforcer_source");
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	SelectedEnforcerProvider provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.best->properties.Satisfies(required, LocalTopology()));
	REQUIRE(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
	idx_t enforcers = 0;
	for (const auto &event : engine.GetJobEvents()) {
		enforcers += event.key.type == SearchTaskType::ENFORCE && event.type == SearchEventType::COMPLETED;
	}
	if (limit) {
		REQUIRE(provider.requests > 0);
		REQUIRE(provider.prepared > 0);
		REQUIRE(provider.seed_metadata);
		REQUIRE(enforcers > 0);
	} else {
		REQUIRE(provider.requests == 0);
		REQUIRE(provider.prepared == 0);
		REQUIRE(enforcers == 0);
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("Native generic finalizers retain selected statistics across supported families",
          "[cbo][cbo_a5_generic_contract]") {
	const auto shape =
	    GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6), idx_t(7), idx_t(8), idx_t(9));
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(shape, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=false; "
	                          "CREATE TABLE generic_left AS SELECT i::INTEGER i FROM range(1,6) t(i); "
	                          "CREATE TABLE generic_right AS SELECT * FROM generic_left; "
	                          "CREATE TABLE generic_two AS SELECT i::INTEGER i FROM range(1,3) t(i)"));
	const string sampled = "(SELECT i FROM generic_left USING SAMPLE 50 PERCENT (bernoulli,42))";
	const vector<string> queries {"SELECT i FROM generic_left",
	                              "SELECT 42",
	                              "SELECT i FROM generic_left WHERE FALSE",
	                              "SELECT i FROM " + sampled + " q WHERE i>=1",
	                              "SELECT i FROM " + sampled + " q",
	                              "SELECT i+1 FROM " + sampled + " q",
	                              "SELECT i FROM " + sampled + " q ORDER BY i",
	                              "SELECT l.i,r.i FROM " + sampled + " l CROSS JOIN generic_two r",
	                              "SELECT l.i,r.i FROM " + sampled + " l JOIN generic_right r ON l.i=r.i",
	                              "SELECT l.i,r.i FROM " + sampled + " l JOIN generic_right r ON l.i>r.i"};
	const NativePhysicalImplementation kinds[] = {
	    NativePhysicalImplementation::TABLE_SCAN,   NativePhysicalImplementation::DUMMY_SCAN,
	    NativePhysicalImplementation::EMPTY_RESULT, NativePhysicalImplementation::FILTER,
	    NativePhysicalImplementation::PROJECTION,   NativePhysicalImplementation::PROJECTION,
	    NativePhysicalImplementation::ORDER,        NativePhysicalImplementation::CROSS_PRODUCT,
	    NativePhysicalImplementation::HASH_JOIN,    NativePhysicalImplementation::NESTED_LOOP_JOIN};
	const auto &sql = queries[shape];
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (shape == 2) {
		Optimizer optimizer(*planner.binder, *con.context);
		planner.plan = optimizer.Optimize(std::move(planner.plan));
	}
	if (shape >= 8) {
		planner.plan->ResolveOperatorTypes();
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
		const auto bindings = planner.plan->children[0]->GetColumnBindings();
		REQUIRE(planner.plan->expressions.size() == bindings.size());
		for (idx_t col = 0; col < bindings.size(); col++) {
			REQUIRE(planner.plan->expressions[col]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
			REQUIRE(planner.plan->expressions[col]->Cast<BoundColumnRefExpression>().Binding() == bindings[col]);
		}
		auto join = std::move(planner.plan->children[0]);
		planner.plan = std::move(join);
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	// Reference records retain every fully priced implementation, independently of frontier pruning.
	SearchEngine engine(memo, statistics, budget, provider, false);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	shared_ptr<const CostContext> chosen = result.best;
	if (shape >= 8) {
		chosen.reset();
		for (const auto &record : engine.GetOptimizationContext(OptimizationContextId(0)).cost_contexts) {
			if (record->IsExecutable() && provider.GetParameters(*record).implementation == kinds[shape]) {
				chosen = record;
			}
		}
		REQUIRE(chosen);
		CHECK(result.best->cost.total <= chosen->cost.total);
	}
	vector<shared_ptr<const CostContext>> pending {chosen};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		const auto &recipe = provider.GetParameters(*plan);
		const bool projection = recipe.implementation == NativePhysicalImplementation::PROJECTION;
		const bool expected_projection =
		    !projection || plan->input.operation == (shape == 5   ? CostOperation::PROJECTION
		                                             : shape == 4 ? CostOperation::PASS_THROUGH
		                                                          : CostOperation::VECTOR_PROJECTION);
		if (recipe.implementation == kinds[shape] && expected_projection) {
			checked++;
			REQUIRE(plan->statistics);
			REQUIRE(plan->baseline_statistics);
			const auto rows = plan->statistics->GetCardinalityForCost().GetDouble();
			CHECK(plan->input.output.global_rows == rows);
			CHECK(plan->input.output.local_rows == rows);
			CHECK(plan->input.output.width_bytes == plan->statistics->width_bytes);
			CHECK(recipe.estimated_cardinality == plan->statistics->GetCardinalityForPlan());
			if (shape < 8) {
				const double expected_rows =
				    shape == 0 ? 5 : (shape == 1 || shape == 3 ? 1 : (shape == 2 ? 0 : (shape == 7 ? 5 : 2.5)));
				CHECK(rows == expected_rows);
				if (shape == 3) {
					CHECK(plan->statistics->CopyStatistics(budget).relation.cardinality.GetDouble() == 0.5);
				}
			}
			if (shape >= 3) {
				REQUIRE_FALSE(plan->input.inputs.empty());
				CHECK(plan->input.inputs[0].global_rows == 2.5);
				CHECK(plan->input.inputs[0].local_rows == 2.5);
			}
			if (shape >= 7) {
				REQUIRE(plan->input.inputs.size() == 2);
				CHECK(plan->input.inputs[1].global_rows == (shape == 7 ? 2 : 5));
			}
			auto candidate =
			    FirstSeedForTest(provider, plan->key->group, plan->key->required, plan->key->environment, budget);
			REQUIRE(candidate);
			REQUIRE(candidate->pricing);
			for (const auto baseline : {false, true}) {
				auto owner = *plan;
				if (baseline) {
					owner.baseline_statistics.reset();
				} else {
					owner.statistics.reset();
				}
				REQUIRE_THROWS_WITH(candidate->pricing.Evaluate(owner, budget, true), Catch::Contains("statistics"));
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked > 0);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto artifact = NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			string tuple;
			for (idx_t col = 0; col < result.ColumnCount(); col++) {
				auto field = result.Collection().GetValue(col, row).ToString();
				tuple += std::to_string(field.size()) + ":" + field;
			}
			rows.push_back(std::move(tuple));
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	const auto expected_rows = tuples(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_rows);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native unary costs retain fractional selected plan statistics", "[cbo][cbo_a5_plan_cost]") {
	const auto implementation = GENERATE(NativePhysicalImplementation::STREAMING_LIMIT,
	                                     NativePhysicalImplementation::TOP_N, NativePhysicalImplementation::UNNEST);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(implementation, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE unary_plan_stats(i INTEGER,a INTEGER[]); "
	                          "INSERT INTO unary_plan_stats VALUES "
	                          "(1,[1,11]),(2,[2,12]),(3,[3,13]),(4,[4,14]),(5,[5,15])"));
	con.BeginTransaction();
	const bool unnest = implementation == NativePhysicalImplementation::UNNEST;
	string sql = unnest ? "SELECT unnest(a) FROM " : "SELECT i FROM ";
	sql += "(SELECT * FROM unary_plan_stats USING SAMPLE 50 PERCENT (bernoulli,42)) t";
	if (implementation == NativePhysicalImplementation::STREAMING_LIMIT) {
		sql += " LIMIT 10";
	}
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (implementation == NativePhysicalImplementation::TOP_N) {
		auto bindings = planner.plan->GetColumnBindings();
		REQUIRE(bindings.size() == 1);
		vector<BoundOrderByNode> orders;
		orders.emplace_back(OrderType::ASCENDING, OrderByNullType::NULLS_LAST,
		                    make_uniq<BoundColumnRefExpression>(LogicalType::INTEGER, bindings[0]));
		auto topn = make_uniq<LogicalTopN>(std::move(orders), 10, 0);
		topn->children.push_back(std::move(planner.plan));
		planner.plan = std::move(topn);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	REQUIRE(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = std::move(pending.back());
		pending.pop_back();
		auto &recipe = provider.GetParameters(*plan);
		if (recipe.implementation == implementation) {
			checked++;
			REQUIRE(plan->children.size() == 1);
			REQUIRE(plan->input.inputs.size() == 1);
			CHECK(plan->children[0]->statistics->GetCardinalityForCost().GetDouble() == 2.5);
			CHECK(plan->children[0]->baseline_statistics->GetCardinalityForCost().GetDouble() == 2.5);
			CHECK(plan->input.inputs[0].global_rows == 2.5);
			CHECK(plan->input.inputs[0].local_rows == 2.5);
			const double expected_output = unnest ? plan->statistics->GetCardinalityForCost().GetDouble() : 2.5;
			if (!unnest) {
				CHECK(plan->statistics->GetCardinalityForCost().GetDouble() == 2.5);
			}
			CHECK(plan->baseline_statistics->GetCardinalityForCost().GetDouble() == expected_output);
			CHECK(plan->input.output.global_rows == expected_output);
			CHECK(plan->input.output.local_rows == expected_output);
			CHECK(plan->cost.global_rows == expected_output);
			CHECK(plan->cost.local_rows == expected_output);
			CHECK(recipe.estimated_cardinality == (unnest ? plan->statistics->GetCardinalityForPlan() : 2));
		}
		for (const auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked == 1);
	if (!limit) {
		REQUIRE(budget.GetConsumedWork() == 0);
	}
	con.Rollback();
}

TEST_CASE("Native UNNEST consumes source list totals through selected statistics", "[cbo][cbo_a5_unnest_source]") {
	const auto shape = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5), idx_t(6), idx_t(7));
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(shape, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=false"));
	const string lists = shape == 6 ? "CASE WHEN i=1 THEN [] WHEN i=2 THEN NULL "
	                                  "WHEN i=4 THEN [i::INTEGER,NULL] ELSE [i::INTEGER,i::INTEGER+10] END"
	                                : "[i::INTEGER,i::INTEGER+10]";
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE unnest_source_stats AS SELECT i::INTEGER i," + lists + " a FROM range(5) t(i)"));
	if (shape == 7) {
		REQUIRE_NO_FAIL(con.Query("UPDATE unnest_source_stats SET a=[99] WHERE i=0"));
	}
	if (shape == 2) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE unnest_repeat AS SELECT j FROM range(2) t(j)"));
	}
	const string source = shape == 1
	                          ? "(SELECT * FROM unnest_source_stats USING SAMPLE 50 PERCENT (bernoulli,42)) t"
	                          : (shape == 2 ? "unnest_source_stats CROSS JOIN unnest_repeat" : "unnest_source_stats");
	const string sql = string("SELECT unnest(") + (shape == 3 ? "list_sort(a)" : "a") + ") FROM " + source +
	                   (shape == 5 ? " WHERE i<2" : "");
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	if (shape != 1) {
		const idx_t counts[] = {10, 0, 20, 10, 10, 4, 6, 9};
		REQUIRE(expected->Collection().Count() == counts[shape]);
	}
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (shape == 4) {
		vector<reference<LogicalOperator>> nodes {*planner.plan};
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_GET) {
				auto &get = node.Cast<LogicalGet>();
				get.function.statistics_extended = nullptr;
				get.function.statistics = nullptr;
			}
			for (auto &child : node.children) {
				nodes.emplace_back(*child);
			}
		}
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	vector<shared_ptr<const CostContext>> pending {selected.best};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		const auto &recipe = provider.GetParameters(*plan);
		if (recipe.implementation == NativePhysicalImplementation::UNNEST) {
			checked++;
			REQUIRE(plan->children.size() == 1);
			const double rows = shape == 2 ? 20 : (shape == 4 ? 5 : (shape == 6 ? 6 : (shape == 7 ? 11 : 10)));
			CHECK(plan->statistics->GetCardinalityForCost().GetDouble() == rows);
			CHECK(plan->baseline_statistics->GetCardinalityForCost().GetDouble() == rows);
			CHECK(plan->input.output.global_rows == rows);
			CHECK(plan->input.output.local_rows == rows);
			CHECK(recipe.estimated_cardinality == idx_t(rows));
			auto input = plan->children[0]->statistics->CopyStatistics(budget);
			idx_t lists_checked = 0;
			for (idx_t col = 0; col < input.columns.size(); col++) {
				if (input.columns[col].type.id() != LogicalTypeId::LIST) {
					continue;
				}
				lists_checked++;
				auto &list = input.relation.columns[col].list_stats;
				if (shape == 4) {
					CHECK_FALSE(list);
				} else {
					REQUIRE(list);
					REQUIRE(ListStats::TotalListLength(*list).IsValid());
					CHECK(ListStats::TotalListLength(*list).GetIndex() == idx_t(rows));
				}
			}
			REQUIRE(lists_checked == 1);
			if (shape == 1) {
				CHECK(plan->input.inputs[0].global_rows == 2.5);
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked == 1);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			rows.push_back(result.Collection().GetValue(0, row).ToString());
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	const auto expected_rows = tuples(*expected);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_rows);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native Window costs and recipes consume the selected statistics pair", "[cbo][cbo_a5_window_cost]") {
	const auto blocking = GENERATE(false, true);
	const auto enabled = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(blocking, enabled, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE window_plan_stats AS SELECT i::INTEGER i FROM range(1,6) t(i)"));
	if (!enabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	}
	const string sql = string("SELECT i,") + (blocking ? "sum(i) OVER(ORDER BY i)" : "row_number() OVER()") +
	                   " FROM (SELECT * FROM window_plan_stats USING SAMPLE 50 PERCENT (bernoulli,42)) t";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto metadata = make_shared_ptr<NativeWindowMetadataRows>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-window-rows", metadata);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	if (blocking && enabled) {
		vector<reference<LogicalOperator>> nodes {*planner.plan};
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			if (node.type == LogicalOperatorType::LOGICAL_WINDOW) {
				node.expressions[0]->Cast<BoundWindowExpression>().AggregateFunctionMutable()->SetStatisticsCallback(
				    NativeWindowMetadataRows::Statistics);
			}
			for (auto &child : node.children) {
				nodes.emplace_back(*child);
			}
		}
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		const auto &recipe = provider.GetParameters(*plan);
		if (recipe.implementation == NativePhysicalImplementation::WINDOW) {
			checked++;
			REQUIRE(plan->children.size() == 1);
			REQUIRE(plan->statistics);
			REQUIRE(plan->baseline_statistics);
			CHECK(plan->statistics->GetCardinalityForCost().GetDouble() == 2.5);
			CHECK(plan->baseline_statistics->GetCardinalityForCost().GetDouble() == 2.5);
			CHECK(recipe.estimated_cardinality == 2);
			auto check_rows = [](const CostInput &cost) {
				REQUIRE(cost.inputs.size() == 1);
				CHECK(cost.inputs[0].global_rows == 2.5);
				CHECK(cost.inputs[0].local_rows == 2.5);
				CHECK(cost.output.global_rows == 2.5);
				CHECK(cost.output.local_rows == 2.5);
				REQUIRE_FALSE(cost.window_stages.empty());
				for (const auto &stage : cost.window_stages) {
					CHECK(stage.inputs[0].global_rows == 2.5);
					CHECK(stage.output.global_rows == 2.5);
				}
			};
			check_rows(plan->input);
			SearchBudget control_budget(*con.context, 100000);
			auto candidate = FirstSeedForTest(provider, plan->key->group, plan->key->required, plan->key->environment,
			                                  control_budget);
			REQUIRE(candidate);
			REQUIRE(candidate->pricing);
			auto child = make_shared_ptr<CostContext>(*plan->children[0]);
			// Full selected snapshots own the estimate, even when a cost record has a different row hint.
			child->cost.global_rows = 1000;
			child->cost.local_rows = 1000;
			auto owner = *plan;
			owner.children = {child};
			metadata->rows.clear();
			auto finalized = candidate->pricing.Evaluate(owner, control_budget, true);
			REQUIRE(finalized);
			check_rows(finalized->cost);
			if (blocking && enabled) {
				REQUIRE_FALSE(metadata->rows.empty());
				for (auto rows : metadata->rows) {
					CHECK(rows == 2);
				}
			}
			CHECK(provider.GetParameters(*finalized).estimated_cardinality == 2);
			metadata->rows.clear();
			const auto start = control_budget.GetConsumedWork();
			auto serial = candidate->pricing.Evaluate(owner, control_budget, false);
			REQUIRE(serial);
			const auto total = control_budget.GetConsumedWork() - start;
			auto callbacks = metadata->rows;
			if (blocking && enabled) {
				REQUIRE(callbacks == vector<idx_t> {2});
			}
			metadata->rows.clear();
			auto resumed = ResumeWindowFinalization(*candidate, owner, control_budget, total, *serial);
			check_rows(resumed.cost);
			CHECK(metadata->rows == callbacks);
			for (idx_t missing = 0; missing < 4; missing++) {
				owner = *plan;
				child = make_shared_ptr<CostContext>(*plan->children[0]);
				owner.children = {child};
				if (missing == 0) {
					owner.statistics.reset();
				} else if (missing == 1) {
					owner.baseline_statistics.reset();
				} else if (missing == 2) {
					child->statistics.reset();
				} else {
					child->baseline_statistics.reset();
				}
				REQUIRE_THROWS_WITH(candidate->pricing.Evaluate(owner, control_budget, true),
				                    Catch::Contains("statistics"));
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked == 1);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> rows;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			rows.push_back(result.Collection().GetValue(0, row).ToString() + ":" +
			               result.Collection().GetValue(1, row).ToString());
		}
		std::sort(rows.begin(), rows.end());
		return rows;
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	const auto expected_rows = tuples(*expected);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_rows);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native aggregate costs consume fractional selected inputs", "[cbo][cbo_a5_aggregate_cost]") {
	const auto shape = GENERATE(idx_t(0), idx_t(1), idx_t(2), idx_t(3), idx_t(4), idx_t(5));
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(shape, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET perfect_ht_threshold=0; "
	                          "CREATE TABLE aggregate_plan_stats AS "
	                          "SELECT i::INTEGER i,CASE WHEN i=3 THEN NULL ELSE i::VARCHAR END s,"
	                          "[i::INTEGER,NULL] a FROM range(1,6) t(i)"));
	string sql = shape == 0 ? "SELECT count(*) FROM " : "SELECT i,count(*) FROM ";
	if (shape == 2) {
		sql = "SELECT i,count(DISTINCT i) FROM ";
	}
	if (shape == 3) {
		sql = "SELECT s,count(*) FROM ";
	} else if (shape == 4) {
		sql = "SELECT a,count(*) FROM ";
	} else if (shape == 5) {
		sql = "SELECT i,string_agg(s,',' ORDER BY s) FROM ";
	}
	sql += "(SELECT * FROM aggregate_plan_stats USING SAMPLE 50 PERCENT (bernoulli,42)) t";
	if (shape) {
		sql += shape == 3 ? " GROUP BY s" : (shape == 4 ? " GROUP BY a" : " GROUP BY i");
	}
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		auto &recipe = provider.GetParameters(*plan);
		if (recipe.implementation == NativePhysicalImplementation::HASH_AGGREGATE ||
		    recipe.implementation == NativePhysicalImplementation::UNGROUPED_AGGREGATE) {
			checked++;
			REQUIRE(plan->children.size() == 1);
			REQUIRE(plan->input.inputs.size() == 1);
			CHECK(plan->children[0]->statistics->GetCardinalityForCost().GetDouble() == 2.5);
			CHECK(plan->input.inputs[0].global_rows == 2.5);
			CHECK(plan->input.inputs[0].local_rows == 2.5);
			const auto rows = plan->statistics->GetCardinalityForCost().GetDouble();
			CHECK(plan->input.output.local_rows == rows);
			CHECK(plan->input.groups == rows);
			CHECK(recipe.estimated_cardinality == plan->statistics->GetCardinalityForPlan());
			REQUIRE(recipe.AggregateProgram().expressions);
			CHECK(recipe.AggregateProgram().expressions->Copy().size() == 1);
			if (shape) {
				REQUIRE(plan->input.aggregate_memory_bytes);
				CHECK(plan->input.group_state_bytes > 0);
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked == 1);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto tuples = [](QueryResult &result) {
		vector<string> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			string tuple;
			for (idx_t col = 0; col < result.ColumnCount(); col++) {
				auto value = result.Collection().GetValue(col, row).ToString();
				tuple += std::to_string(value.size()) + ":" + value;
			}
			values.push_back(std::move(tuple));
		}
		std::sort(values.begin(), values.end());
		return values;
	};
	auto expected_tuples = tuples(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == expected_tuples);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native aggregate recipes retain selected column metadata at equal cardinality",
          "[cbo][cbo_a5_aggregate_metadata]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_column_stats(i INTEGER); "
	                          "INSERT INTO aggregate_column_stats VALUES (1),(2),(3),(4),(5)"));
	con.BeginTransaction();
	Memo memo;
	BindCandidateQuery(con, memo, "SELECT i,count(i) FROM aggregate_column_stats GROUP BY i");
	GroupExpressionId expression;
	for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
		auto id = GroupExpressionId(i);
		if (memo.IsLogicalExpression(id) &&
		    memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			expression = id;
		}
	}
	REQUIRE(expression.IsValid());
	auto group = memo.GetExpressionGroup(expression);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(group, budget);
	auto candidates = CollectCandidatesForTest(provider, memo, group, required, {}, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto selected = engine.Optimize(group, required);
	REQUIRE(selected.best);
	idx_t checked = 0;
	for (auto &candidate : candidates.candidates) {
		auto kind = provider.GetParameters(candidate).implementation;
		if (kind != NativePhysicalImplementation::HASH_AGGREGATE &&
		    kind != NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
			continue;
		}
		REQUIRE(candidate.pricing);
		vector<shared_ptr<const NativeCandidateParameters>> retained_parameters;
		for (auto nullable : {false, true}) {
			auto child = make_shared_ptr<CostContext>(*selected.best->children[0]);
			auto view = child->statistics->CopyStatistics(budget);
			REQUIRE(view.columns.size() == 1);
			// Controlled column facts distinguish equal-row requests to the native metadata service.
			auto column = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
			column->Set(nullable ? StatsInfo::CAN_HAVE_NULL_VALUES : StatsInfo::CANNOT_HAVE_NULL_VALUES);
			NumericStats::SetMin(*column, Value::INTEGER(nullable ? 32 : 0));
			NumericStats::SetMax(*column, Value::INTEGER(nullable ? 39 : 7));
			view.columns[0].statistics = column;
			view.relation.columns[0].base_stats = column;
			view.relation.columns[0].value_bounds = column;
			child->statistics = statistics.CreateSnapshot(child->key->group, view, budget);
			auto owner = *selected.best;
			owner.children = {child};
			owner.statistics = statistics.GetPlanStatisticsSnapshot(expression, group, {child->statistics});
			owner.baseline_statistics =
			    statistics.GetPlanStatisticsSnapshot(expression, group, {child->baseline_statistics});
			auto finalized = candidate.pricing.Evaluate(owner, budget, true);
			REQUIRE(finalized);
			retained_parameters.push_back(NativeParameters(finalized->parameters));
			auto &recipe = provider.GetParameters(*finalized);
			REQUIRE(recipe.AggregateProgram().expressions);
			auto program = recipe.AggregateProgram().expressions->Copy();
			REQUIRE(program.size() == 1);
			auto &aggregate = program[0]->Cast<BoundAggregateExpression>();
			CHECK(aggregate.Function().GetName() == Identifier(nullable ? "count" : "count_star"));
			CHECK(aggregate.GetChildren().size() == (nullable ? 1 : 0));
			if (kind == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
				REQUIRE(recipe.AggregateProgram().group_statistics.size() == 1);
				CHECK(NumericStats::Min(*recipe.AggregateProgram().group_statistics[0]) ==
				      Value::INTEGER(nullable ? 32 : 0));
				CHECK(NumericStats::Max(*recipe.AggregateProgram().group_statistics[0]) ==
				      Value::INTEGER(nullable ? 39 : 7));
			}
		}
		CHECK(retained_parameters[0]->id != retained_parameters[1]->id);
		auto first = retained_parameters[0]->AggregateProgram().expressions->Copy();
		weak_ptr<const NativeCandidateParameters> released = retained_parameters[1];
		retained_parameters.clear();
		CHECK(released.expired());
		CHECK(first[0]->Cast<BoundAggregateExpression>().Function().GetName() == Identifier("count_star"));
		checked++;
	}
	CHECK(checked == 2);
	con.Rollback();
}

TEST_CASE("CBO set operations resume window layout and selected child work",
          "[cbo][cbo_native_physical][cbo_setop_resume]") {
	const auto prune = GENERATE(false, true);
	const auto op = GENERATE(string("EXCEPT ALL"), string("INTERSECT ALL"), string("UNION"), string("UNION ALL"));
	CAPTURE(prune, op);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	CheckSelectedCostResume(con,
	                        "SELECT i%5 v, (i%3)::VARCHAR k FROM range(31) t(i) " + op +
	                            " SELECT j%5, (j%3)::VARCHAR FROM range(23) t(j)",
	                        prune, {});
	con.Rollback();
}

TEST_CASE("Native set operation costs consume selected fractional inputs", "[cbo][cbo_a5_setop_cost]") {
	const auto operation = GENERATE(string("UNION ALL"), string("UNION"), string("EXCEPT ALL"), string("EXCEPT"),
	                                string("INTERSECT ALL"), string("INTERSECT"));
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(operation, limit);
	DuckDB db(nullptr);
	Connection con(db);
	for (auto &table : {string("setop_plan_left"), string("setop_plan_right")}) {
		const idx_t rows = table == "setop_plan_left" ? 5 : 7;
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + table +
		                          " AS SELECT (i%3)::INTEGER i,"
		                          "CASE WHEN i%3=0 THEN NULL ELSE (i%3)::VARCHAR END s,"
		                          "[(i%3)::INTEGER,NULL] a FROM range(" +
		                          std::to_string(rows) + ") t(i)"));
	}
	const string sql = "SELECT * FROM (SELECT * FROM setop_plan_left USING SAMPLE 50 PERCENT (bernoulli,42)) l " +
	                   operation +
	                   " SELECT * FROM (SELECT * FROM setop_plan_right USING SAMPLE 50 PERCENT (bernoulli,43)) r "
	                   "ORDER BY ALL";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	const auto binding_sql = StringUtil::Replace(sql, " " + operation + " SELECT", " UNION ALL SELECT");
	parser.ParseQuery(binding_sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	vector<reference<LogicalOperator>> operators {*planner.plan};
	idx_t converted = 0;
	while (!operators.empty()) {
		auto &op = operators.back().get();
		operators.pop_back();
		if (op.type == LogicalOperatorType::LOGICAL_UNION) {
			auto &setop = op.Cast<LogicalSetOperation>();
			setop.type = StringUtil::StartsWith(operation, "EXCEPT")      ? LogicalOperatorType::LOGICAL_EXCEPT
			             : StringUtil::StartsWith(operation, "INTERSECT") ? LogicalOperatorType::LOGICAL_INTERSECT
			                                                              : LogicalOperatorType::LOGICAL_UNION;
			setop.setop_all = StringUtil::EndsWith(operation, "ALL");
			converted++;
		}
		for (auto &child : op.children) {
			operators.push_back(*child);
		}
	}
	REQUIRE(converted == 1);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	vector<shared_ptr<const CostContext>> pending {result.best};
	idx_t checked = 0;
	while (!pending.empty()) {
		auto plan = pending.back();
		pending.pop_back();
		auto &recipe = provider.GetParameters(*plan);
		auto type = memo.GetOperatorSnapshot(recipe.expression).GetOperator().type;
		if (type == LogicalOperatorType::LOGICAL_UNION || type == LogicalOperatorType::LOGICAL_EXCEPT ||
		    type == LogicalOperatorType::LOGICAL_INTERSECT) {
			checked++;
			REQUIRE(plan->children.size() == 2);
			REQUIRE(plan->input.inputs.size() == 2);
			const bool bag = type != LogicalOperatorType::LOGICAL_UNION && StringUtil::EndsWith(operation, "ALL");
			CHECK(plan->input.window_inputs.size() == (bag ? 2 : 0));
			vector<SetOperationWindowMaterialization> layouts;
			if (bag) {
				auto &snapshot = memo.GetOperatorSnapshot(recipe.expression);
				layouts = GetSetOperationWindowMaterializations(
				    *con.context, snapshot.GetOperator().Cast<LogicalSetOperation>(), snapshot.GetChildOutputTypes());
			}
			for (idx_t i = 0; i < 2; i++) {
				const auto rows = i ? 3.5 : 2.5;
				CHECK(plan->children[i]->statistics->GetCardinalityForCost().GetDouble() == rows);
				CHECK(plan->input.inputs[i].global_rows == rows);
				CHECK(plan->input.inputs[i].local_rows == rows);
				if (!plan->input.window_inputs.empty()) {
					REQUIRE(plan->input.window_inputs.size() == 2);
					CHECK(plan->input.window_inputs[i].grouping.global_rows == rows);
					CHECK(plan->input.window_inputs[i].grouping.local_rows == rows);
					CHECK(plan->input.window_inputs[i].grouping.width_bytes == double(layouts[i].row_width));
				}
			}
			const auto rows = plan->statistics->GetCardinalityForCost().GetDouble();
			CHECK(plan->input.output.global_rows == rows);
			CHECK(plan->input.output.local_rows == rows);
			CHECK(recipe.estimated_cardinality == plan->statistics->GetCardinalityForPlan());
			if (operation != "UNION ALL") {
				CHECK(plan->input.groups == rows);
			}
		}
		for (auto &child : plan->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(checked == 1);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Collection().Count() == expected->Collection().Count());
		REQUIRE(actual->GetTypes() == expected->GetTypes());
		for (idx_t row = 0; row < actual->Collection().Count(); row++) {
			for (idx_t col = 0; col < actual->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(actual->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native perfect aggregate eligibility follows selected child statistics",
          "[cbo][cbo_a5_aggregate_eligibility]") {
	const auto pruning = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(pruning, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_choices AS SELECT (i%4)::INTEGER k FROM range(8) t(i)"));
	auto prepared = con.Prepare("SELECT k,count(*) FROM aggregate_choices GROUP BY k");
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k,count(*) FROM aggregate_choices GROUP BY k");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	NativeInputAlternatives::UseWideSourceStatistics(*planner.plan);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativeInputAlternatives provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.resources.memory_limit_bytes = 1024;
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, required, environment);
	REQUIRE(result.best);
	CHECK(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
	CHECK(provider.GetParameters(*result.best).implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE);
	CHECK_FALSE(result.best->cost.memory_check_deferred);
	CHECK(result.best->children[0]->statistics->GetCardinalityForCost().GetDouble() == 8);
	CHECK(result.best->children[0]->baseline_statistics->GetCardinalityForCost().GetDouble() == 10000);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}

	SearchBudget control_budget(*con.context, 100000);
	auto choices = provider.GetSeedCandidates(root, required, environment, control_budget);
	const auto &children = engine.GetOptimizationContext(result.best->children[0]->context).frontier;
	CHECK(children.size() == 3);
	NativeCostModel costs;
	double exhaustive = std::numeric_limits<double>::max();
	bool deferred = true;
	idx_t perfect = 0;
	idx_t valid_perfect = 0;
	for (auto &candidate : choices) {
		auto implementation = provider.GetParameters(candidate).implementation;
		if (implementation != NativePhysicalImplementation::HASH_AGGREGATE &&
		    implementation != NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
			continue;
		}
		perfect += implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE;
		for (auto &child : children) {
			CostContext owner(result.best->key);
			owner.state = CostContextState::COSTING;
			owner.expression = candidate.expression;
			owner.derive_plan_statistics = true;
			owner.children = {child};
			owner.DeriveStatistics(memo, statistics, control_budget);
			const auto mandatory_before = control_budget.GetMandatoryWorkCount();
			auto finalized = candidate.pricing.Evaluate(owner, control_budget, false);
			if (implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE) {
				CHECK(control_budget.GetMandatoryWorkCount() == mandatory_before);
			}
			if (!finalized) {
				CHECK(implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE);
				CHECK(child->statistics->GetCardinalityForCost().GetDouble() == 128);
				continue;
			}
			valid_perfect += implementation == NativePhysicalImplementation::PERFECT_HASH_AGGREGATE;
			auto cost = costs.Estimate(finalized->cost, environment.resources, {child->cost});
			if (cost.feasible && ((!cost.memory_check_deferred && deferred) ||
			                      (cost.memory_check_deferred == deferred && cost.total < exhaustive))) {
				exhaustive = cost.total;
				deferred = cost.memory_check_deferred;
			}
		}
	}
	CHECK(perfect == 1);
	CHECK(valid_perfect == 2);
	CHECK_FALSE(deferred);
	CHECK(result.best->cost.total == exhaustive);
	CHECK(result.best->cost.peak_memory_bytes <= environment.resources.memory_limit_bytes);
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Collection().Count() == 4);
		std::map<int32_t, int64_t> rows;
		for (idx_t row = 0; row < actual->Collection().Count(); row++) {
			rows.emplace(actual->Collection().GetValue(0, row).GetValue<int32_t>(),
			             actual->Collection().GetValue(1, row).GetValue<int64_t>());
		}
		CHECK(rows == std::map<int32_t, int64_t> {{0, 2}, {1, 2}, {2, 2}, {3, 2}});
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native set operation search matches the selected statistics cross product", "[cbo][cbo_a5_setop_choices]") {
	const auto type = GENERATE(LogicalOperatorType::LOGICAL_UNION, LogicalOperatorType::LOGICAL_EXCEPT,
	                           LogicalOperatorType::LOGICAL_INTERSECT);
	const auto all = GENERATE(false, true);
	const auto pruning = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(type, all, pruning, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE setop_choice_left AS SELECT (i%4)::INTEGER k FROM range(8) t(i); "
	                          "CREATE TABLE setop_choice_right AS SELECT * FROM setop_choice_left"));
	const string operation = type == LogicalOperatorType::LOGICAL_UNION    ? "UNION"
	                         : type == LogicalOperatorType::LOGICAL_EXCEPT ? "EXCEPT"
	                                                                       : "INTERSECT";
	const string sql = "SELECT k FROM setop_choice_left " + operation + string(all ? " ALL" : "") +
	                   " SELECT k FROM setop_choice_right";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM setop_choice_left UNION ALL SELECT k FROM setop_choice_right");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_UNION);
	auto &setop = planner.plan->Cast<LogicalSetOperation>();
	setop.type = type;
	setop.setop_all = all;
	for (auto &branch : setop.children) {
		REQUIRE(branch->type == LogicalOperatorType::LOGICAL_PROJECTION);
		REQUIRE(branch->children.size() == 1);
		REQUIRE(branch->expressions.size() == 1);
		auto &column = branch->expressions[0]->Cast<BoundColumnRefExpression>();
		CHECK(column.Depth() == 0);
		CHECK(column.Binding() == branch->children[0]->GetColumnBindings()[0]);
		auto input = std::move(branch->children[0]);
		branch = std::move(input);
		REQUIRE(branch->type == LogicalOperatorType::LOGICAL_GET);
	}
	NativeInputAlternatives::UseWideSourceStatistics(*planner.plan);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativeInputAlternatives provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	CHECK(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
	REQUIRE(result.best->children.size() == 2);
	const auto &left = engine.GetOptimizationContext(result.best->children[0]->context).frontier;
	const auto &right = engine.GetOptimizationContext(result.best->children[1]->context).frontier;
	REQUIRE(left.size() == 3);
	REQUIRE(right.size() == 3);
	SearchBudget control_budget(*con.context, 100000);
	SearchEnvironment environment;
	auto candidate = FirstSeedForTest(provider, root, required, environment, control_budget);
	REQUIRE(candidate);
	const auto &definition = memo.GetPhysicalExpression(result.best->physical_expression).op;
	REQUIRE(definition);
	REQUIRE(candidate->op);
	CHECK(definition->Matches(*candidate->op));
	REQUIRE(definition->CostModel());
	CHECK(definition->AcceptsArity(3) == (type == LogicalOperatorType::LOGICAL_UNION));
	CHECK(definition->Sources() == (all ? cbo::SourceBehavior::MULTIPLE : cbo::SourceBehavior::SINGLE));
	NativeCostModel costs;
	double exhaustive = std::numeric_limits<double>::max();
	idx_t checked = 0;
	for (auto &l : left) {
		for (auto &r : right) {
			CostContext owner(result.best->key);
			owner.state = CostContextState::COSTING;

			owner.expression = candidate->expression;
			owner.derive_plan_statistics = true;
			owner.children = {l, r};
			owner.DeriveStatistics(memo, statistics, control_budget);
			auto finalized = candidate->pricing.Evaluate(owner, control_budget, true);
			REQUIRE(finalized);
			CHECK(finalized->cost.output.local_rows == owner.statistics->GetCardinalityForCost().GetDouble());
			CHECK(finalized->cost.groups == finalized->cost.output.local_rows);
			for (idx_t i = 0; i < 2; i++) {
				const auto rows = owner.children[i]->statistics->GetCardinalityForCost().GetDouble();
				CHECK(finalized->cost.inputs[i].local_rows == rows);
				CHECK(owner.children[i]->baseline_statistics->GetCardinalityForCost().GetDouble() == 10000);
				if (all && type != LogicalOperatorType::LOGICAL_UNION) {
					REQUIRE(finalized->cost.window_inputs.size() == 2);
					CHECK(finalized->cost.window_inputs[i].grouping.local_rows == rows);
				}
			}
			auto cost = costs.Estimate(finalized->cost, environment.resources, {l->cost, r->cost});
			REQUIRE(cost.feasible);
			exhaustive = MinValue(exhaustive, cost.total);
			checked++;
		}
	}
	CHECK(checked == 9);
	CHECK(result.best->cost.total == exhaustive);
	if (!limit) {
		CHECK(budget.GetConsumedWork() == 0);
	}
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto frequencies = [](QueryResult &result) {
		std::map<int32_t, idx_t> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			values[result.Collection().GetValue(0, row).GetValue<int32_t>()]++;
		}
		return values;
	};
	auto expected_values = frequencies(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(actual->GetTypes() == expected->GetTypes());
		CHECK(frequencies(*actual) == expected_values);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native aggregate unknown statistics retain nullable functions and strict resource rejection",
          "[cbo][cbo_a5_aggregate_unknown]") {
	const auto strict = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(strict, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_unknown(k INTEGER); "
	                          "INSERT INTO aggregate_unknown VALUES (0),(0),(1),(NULL)"));
	const string sql = "SELECT k,count(k) FROM aggregate_unknown GROUP BY k";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	NativeInputAlternatives::UseUnknownSourceStatistics(*planner.plan);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.resources.require_known_memory = strict;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required, environment);
	if (strict) {
		CHECK_FALSE(result.best);
		CHECK(result.outcome == (limit ? SearchOutcome::NO_FEASIBLE_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN));
		con.Rollback();
		return;
	}
	REQUIRE(result.best);
	CHECK(result.best->cost.statistics_unknown);
	CHECK(result.best->cost.memory_is_estimate);
	CHECK(result.best->input.inputs[0].has_unknown_rows);
	CHECK_FALSE(result.best->children[0]->statistics->rows.IsValid());
	const auto &recipe = provider.GetParameters(*result.best);
	CHECK(recipe.implementation == NativePhysicalImplementation::HASH_AGGREGATE);
	REQUIRE(recipe.AggregateProgram().expressions);
	auto program = recipe.AggregateProgram().expressions->Copy();
	REQUIRE(program.size() == 1);
	CHECK(program[0]->Cast<BoundAggregateExpression>().GetChildren().size() == 1);
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Collection().Count() == 3);
		std::map<string, string> rows;
		for (idx_t row = 0; row < actual->Collection().Count(); row++) {
			rows.emplace(actual->Collection().GetValue(0, row).ToString(),
			             actual->Collection().GetValue(1, row).ToString());
		}
		CHECK(rows == std::map<string, string> {{"0", "2"}, {"1", "1"}, {"NULL", "0"}});
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native selected aggregate metadata failures publish no executable parent",
          "[cbo][cbo_a5_aggregate_failure]") {
	const auto interrupt = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(interrupt, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE aggregate_failure AS SELECT (i%4)::INTEGER k FROM range(8) t(i)"));
	auto state = make_shared_ptr<NativeAggregateMetadataFailure>();
	state->interrupt = interrupt;
	con.context->GetContext().GetRegisteredState().Insert("cbo-aggregate-selected-failure", state);
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k,sum(k),avg(k) FROM aggregate_failure GROUP BY k");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		REQUIRE(planner.plan->expressions.size() == 2);
		for (auto &expression : planner.plan->expressions) {
			expression->Cast<BoundAggregateExpression>().FunctionMutable().SetStatisticsCallback(
			    NativeAggregateMetadataFailure::Statistics);
		}
		NativeInputAlternatives::UseWideSourceStatistics(*planner.plan);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, limit);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativeInputAlternatives provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		REQUIRE_THROWS_WITH(engine.Optimize(root, required),
		                    Catch::Contains(interrupt ? "Interrupted!" : "native aggregate selected metadata failure"));
		CHECK(state->selected_callbacks == 2);
		const auto &context = engine.GetOptimizationContext(OptimizationContextId(0));
		CHECK(context.key->group == root);
		CHECK(context.cost_contexts.empty());
		CHECK_FALSE(context.best);
		CHECK_FALSE(context.seed_plan);
		CHECK_THROWS_WITH(engine.Optimize(root, required), Catch::Contains("failed CBO search"));
	}
	con.context->GetContext().GetRegisteredState().Remove("cbo-aggregate-selected-failure");
	con.Rollback();
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto recovered = con.Query("SELECT k,sum(k),avg(k) FROM aggregate_failure GROUP BY k ORDER BY k");
	REQUIRE_NO_FAIL(*recovered);
	REQUIRE(recovered->Collection().Count() == 4);
	for (idx_t row = 0; row < 4; row++) {
		CHECK(recovered->Collection().GetValue(0, row).GetValue<int32_t>() == int32_t(row));
		CHECK(recovered->Collection().GetValue(1, row).ToString() == std::to_string(row * 2));
		CHECK(recovered->Collection().GetValue(2, row).GetValue<double>() == double(row));
	}
}

TEST_CASE("Native set operations preserve unknown statistics and nullable results", "[cbo][cbo_a5_setop_unknown]") {
	const auto type = GENERATE(LogicalOperatorType::LOGICAL_UNION, LogicalOperatorType::LOGICAL_EXCEPT,
	                           LogicalOperatorType::LOGICAL_INTERSECT);
	const auto all = GENERATE(false, true);
	const auto strict = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(100000));
	CAPTURE(type, all, strict, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE unknown_left(k INTEGER); INSERT INTO unknown_left VALUES(0),(0),(1),(NULL); "
	              "CREATE TABLE unknown_right(k INTEGER); INSERT INTO unknown_right VALUES(0),(2),(NULL),(NULL)"));
	const string operation = type == LogicalOperatorType::LOGICAL_UNION    ? "UNION"
	                         : type == LogicalOperatorType::LOGICAL_EXCEPT ? "EXCEPT"
	                                                                       : "INTERSECT";
	const string sql =
	    "SELECT k FROM unknown_left " + operation + string(all ? " ALL" : "") + " SELECT k FROM unknown_right";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM unknown_left UNION ALL SELECT k FROM unknown_right");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &setop = planner.plan->Cast<LogicalSetOperation>();
	setop.type = type;
	setop.setop_all = all;
	NativeInputAlternatives::UseUnknownSourceStatistics(*planner.plan);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.resources.require_known_memory = strict;
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required, environment);
	const bool stateless = all && type == LogicalOperatorType::LOGICAL_UNION;
	if (strict && !stateless) {
		CHECK_FALSE(result.best);
		CHECK(result.outcome == (limit ? SearchOutcome::NO_FEASIBLE_PLAN : SearchOutcome::BUDGET_WITHOUT_PLAN));
		con.Rollback();
		return;
	}
	REQUIRE(result.best);
	CHECK(result.best->cost.statistics_unknown);
	CHECK(result.best->cost.memory_is_estimate == !stateless);
	CHECK(result.best->input.output.has_unknown_rows);
	for (idx_t i = 0; i < 2; i++) {
		CHECK(result.best->input.inputs[i].has_unknown_rows);
		CHECK_FALSE(result.best->children[i]->statistics->rows.IsValid());
		CHECK_FALSE(result.best->children[i]->baseline_statistics->rows.IsValid());
		if (all && type != LogicalOperatorType::LOGICAL_UNION) {
			REQUIRE(result.best->input.window_inputs.size() == 2);
			CHECK(result.best->input.window_inputs[i].grouping.has_unknown_rows);
		}
	}
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.properties.always_require_rebind = false;
	optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
	con.Commit();
	auto frequencies = [](QueryResult &result) {
		std::map<string, idx_t> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			values[result.Collection().GetValue(0, row).ToString()]++;
		}
		return values;
	};
	auto expected_values = frequencies(*expected);
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == physical_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		CHECK(actual->GetTypes() == expected->GetTypes());
		CHECK(frequencies(*actual) == expected_values);
	}
	config.get_result_collector = nullptr;
}

TEST_CASE("Native fixed hash aggregation spills and reuses its selected plan", "[cbo][cbo_a5_aggregate_spill]") {
	auto path = TestCreatePath("cbo_a5_aggregate_spill.duckdb");
	TestDeleteFile(path);
	{
		DuckDB db(path);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE aggregate_spill AS "
		                          "SELECT i::INTEGER i,(i%10)::TINYINT r FROM range(5000000) t(i); CHECKPOINT"));
	}
	{
		DuckDB db(path);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; SET memory_limit='64MB'; SET max_execution_time=30000"));
		const string sql = "SELECT count(*),sum(i),sum(r),sum(n) FROM "
		                   "(SELECT i,r,count(*) n FROM aggregate_spill GROUP BY i,r) t";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, 0);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEnvironment environment;
			environment.resources.memory_limit_bytes =
			    double(BufferManager::GetBufferManager(*con.context).GetMaxMemory());
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required, environment);
			REQUIRE(result.best);
			CHECK(budget.GetConsumedWork() == 0);
			auto selected =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
			owner.properties.always_require_rebind = false;
		}
		con.Commit();
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
		vector<const_reference<PhysicalOperator>> nodes {*physical_root};
		idx_t hashes = 0;
		while (!nodes.empty()) {
			auto &node = nodes.back().get();
			nodes.pop_back();
			hashes += node.type == PhysicalOperatorType::HASH_GROUP_BY;
			for (auto &child : node.GetChildren()) {
				nodes.push_back(child);
			}
		}
		REQUIRE(hashes == 1);
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == physical_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->Collection().Count() == 1);
			CHECK(actual->Collection().GetValue(0, 0).ToString() == "5000000");
			CHECK(actual->Collection().GetValue(1, 0).ToString() == "12499997500000");
			CHECK(actual->Collection().GetValue(2, 0).ToString() == "22500000");
			CHECK(actual->Collection().GetValue(3, 0).ToString() == "5000000");
			CHECK(QueryProfiler::Get(*con.context).GetQueryMetrics().GetBytesSpilled() > 0);
		}
		config.get_result_collector = nullptr;
	}
	TestDeleteFile(path);
}

namespace {
class NativeMarkCostInputs : public PhysicalSearchSession {
public:
	NativeMarkCostInputs(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	                     GroupExpressionId build, GroupExpressionId mark, idx_t distinct)
	    : PhysicalSearchSession(context, memo, statistics), build(build), mark(mark), distinct(distinct) {
	}

	vector<CostInput> mark_inputs;

	vector<SearchCandidate> GetSeedCandidates(GroupId group, const RequiredProperties &required,
	                                          const SearchEnvironment &environment, SearchBudget &budget,
	                                          optional_ptr<const cbo::PhysicalBinding> previous = nullptr) override {
		return Observe(PhysicalSearchSession::GetSeedCandidates(group, required, environment, budget, previous));
	}

	SearchCandidateBatch PrepareCandidate(GroupExpressionId physical, const RequiredProperties &required,
	                                      const SearchEnvironment &environment, SearchBudget &budget,
	                                      optional_ptr<RequestCursor> cursor = nullptr) override {
		auto batch = PhysicalSearchSession::PrepareCandidate(physical, required, environment, budget, cursor);
		batch.candidates = Observe(std::move(batch.candidates));
		return batch;
	}

private:
	GroupExpressionId build;
	GroupExpressionId mark;
	idx_t distinct;

	shared_ptr<const NativeStatisticsSnapshot> WithDomain(const NativeStatisticsSnapshot &source, idx_t domain,
	                                                      SearchBudget &budget) {
		auto view = source.CopyStatistics(budget);
		REQUIRE(view.columns.size() == 2);
		auto metadata = make_shared_ptr<BaseStatistics>(BaseStatistics::CreateUnknown(LogicalType::INTEGER));
		metadata->Set(StatsInfo::CANNOT_HAVE_NULL_VALUES);
		metadata->SetDistinctCount(domain);
		NumericStats::SetMin(*metadata, Value::INTEGER(0));
		NumericStats::SetMax(*metadata, Value::INTEGER(9999));
		view.columns[0].statistics = metadata;
		view.columns[0].distinct_count = domain;
		auto &column = view.relation.columns[0];
		column.total_domain = DistinctCount(domain, DistinctCountSource::CARDINALITY);
		column.current_domain = column.total_domain;
		column.base_stats = metadata;
		column.value_bounds = metadata;
		column.semi_anti_join_domain_evidence.Invalidate();
		return make_shared_ptr<const NativeStatisticsSnapshot>(source.version, source.group, view, budget,
		                                                       source.group_version, source.dependencies);
	}

	vector<SearchCandidate> Observe(vector<SearchCandidate> candidates) {
		for (auto &candidate : candidates) {
			auto kind = GetParameters(candidate).implementation;
			if (candidate.expression == build && kind == NativePhysicalImplementation::TABLE_SCAN) {
				auto finalize = candidate.pricing;
				candidate.pricing = cbo::MakeFixturePrice([this, finalize](const CostContext &owner,
				                                                           SearchBudget &budget, bool initial) {
					PlanStatistics pair {WithDomain(*owner.statistics, distinct, budget),
					                     WithDomain(*owner.baseline_statistics, 10000, budget)};
					auto refined = owner;
					refined.RefineStatistics(pair, budget);
					auto result = finalize.Evaluate(refined, budget, initial);
					if (result) {
						result->statistics = pair;
					}
					return result;
				});
			} else if (candidate.expression == mark && kind == NativePhysicalImplementation::HASH_JOIN) {
				auto finalize = candidate.pricing;
				candidate.pricing = cbo::MakeFixturePrice(
				    [this, finalize](const CostContext &owner, SearchBudget &budget, bool initial) {
					    auto result = finalize.Evaluate(owner, budget, initial);
					    if (result) {
						    mark_inputs.push_back(result->cost);
					    }
					    return result;
				    });
			}
		}
		return candidates;
	}
};
} // namespace

TEST_CASE("CBO grouped MARK state consumes selected build domains and cannot borrow spill credit",
          "[cbo][cbo_physical_candidates][cbo_a54_quantified_cost]") {
	const auto distinct = GENERATE(1000, 5000);
	CAPTURE(distinct);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE cm_left(k INTEGER,v INTEGER); "
	                          "INSERT INTO cm_left VALUES(0,0),(1,1),(2,NULL),(10000,1); "
	                          "CREATE TABLE cm_right(k INTEGER,v INTEGER); "
	                          "INSERT INTO cm_right SELECT i%1000,CASE WHEN i%17=0 THEN NULL ELSE i%11 END "
	                          "FROM range(10000) t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT a.k,a.v,b.k,b.v FROM cm_left a JOIN cm_right b ON a.k=b.k AND a.v=b.v");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto plan = std::move(planner.plan);
	while (plan->type != LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		REQUIRE(plan->children.size() == 1);
		plan = std::move(plan->children[0]);
	}
	auto &join = plan->Cast<LogicalComparisonJoin>();
	REQUIRE(join.conditions.size() == 2);
	join.conditions[0] = JoinCondition(join.conditions[0].GetLHS().Copy(), join.conditions[0].GetRHS().Copy(),
	                                   ExpressionType::COMPARE_NOT_DISTINCT_FROM);
	join.join_type = JoinType::MARK;
	join.mark_index = planner.binder->GenerateTableIndex();
	join.mark_types = {LogicalType::INTEGER};
	join.ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(plan));
	auto mark = memo.GetRepresentativeExpressionId(root);
	auto children = memo.GetChildGroups(mark);
	auto build = memo.GetRepresentativeExpressionId(children[1]);
	REQUIRE(memo.GetOperatorSnapshot(build).GetOperator().type == LogicalOperatorType::LOGICAL_GET);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	NativeMarkCostInputs provider(*con.context, memo, statistics, build, mark, distinct);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	environment.topology.workers_per_host = 2;
	environment.resources.max_threads = 2;
	SearchEngine engine(memo, statistics, budget, provider);
	auto selected = engine.Optimize(root, required, environment);
	REQUIRE(selected.best);
	REQUIRE_FALSE(provider.mark_inputs.empty());
	for (auto &input : provider.mark_inputs) {
		CHECK(input.groups == distinct);
		CHECK(input.group_state_bytes >= 2 * sizeof(int64_t));
		REQUIRE(input.aggregate_memory_bytes);
		CHECK(*input.aggregate_memory_bytes >= 2 * BufferManager::GetBufferManager(*con.context).GetBlockAllocSize());
		CHECK_FALSE(input.can_spill);
		CHECK_FALSE(input.can_spill_while_scanning);
	}
	CHECK(selected.best->cost.groups == distinct);
	CHECK(selected.best->cost.group_state_bytes >= 2 * sizeof(int64_t));
	CHECK(selected.best->cost.memory_is_estimate);
	CHECK(selected.best->cost.spill_bytes == 0);
	REQUIRE(selected.best->children.size() == 2);
	auto current = selected.best->children[1]->statistics->CopyStatistics(budget);
	auto baseline = selected.best->children[1]->baseline_statistics->CopyStatistics(budget);
	CHECK(current.relation.columns[0].current_domain.distinct_count == distinct);
	CHECK(baseline.relation.columns[0].current_domain.distinct_count == 10000);
	SearchBudget control(*con.context, 10000);
	auto candidate = FirstSeedForTest(provider, root, required, environment, control);
	REQUIRE(candidate);
	REQUIRE(provider.GetParameters(*candidate).implementation == NativePhysicalImplementation::HASH_JOIN);
	const auto before = control.GetConsumedWork();
	auto serial = candidate->pricing.Evaluate(*selected.best, control, false);
	REQUIRE(serial);
	const auto total = control.GetConsumedWork() - before;
	auto resumed = ResumeSelectedFinalization(*candidate, *selected.best, control, total, *serial);
	CHECK(resumed.cost.groups == distinct);
	CHECK(resumed.cost.extra_cpu_work == serial->cost.extra_cpu_work);
	CHECK(resumed.cost.group_state_bytes == serial->cost.group_state_bytes);
	CHECK(resumed.cost.aggregate_memory_bytes == serial->cost.aggregate_memory_bytes);
	CHECK_FALSE(resumed.cost.can_spill);
	REQUIRE(total > 2);
	{
		SearchBudget::WorkScope stage(control, total - 2, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(candidate->pricing.Evaluate(*selected.best, control, false));
		REQUIRE(stage.IsSearchStopped());
	}
	auto changed = *selected.best;
	auto alternate = make_shared_ptr<CostContext>(*changed.children[1]);
	alternate->statistics = alternate->baseline_statistics;
	changed.children[1] = std::move(alternate);
	auto restarted = candidate->pricing.Evaluate(changed, control, false);
	REQUIRE(restarted);
	CHECK(restarted->cost.groups == 10000);
	auto bounded = environment;
	bounded.resources.memory_limit_bytes = double(BufferManager::GetBufferManager(*con.context).GetBlockAllocSize());
	CHECK_FALSE(engine.Optimize(root, required, bounded).best);
	bounded = environment;
	bounded.resources.require_known_memory = true;
	CHECK_FALSE(engine.Optimize(root, required, bounded).best);
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO table-in-out selected input statistics and pruning use the actual child pair",
          "[cbo][cbo_native_physical][cbo_a58_table_in_out_selected]") {
	auto quota = GENERATE(idx_t(0), idx_t(1000000));
	double reference_cost = 0;
	for (auto pruning : {false, true}) {
		INFO(quota);
		INFO(pruning);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE in_out_selected(k INTEGER); "
		                          "INSERT INTO in_out_selected VALUES(0),(1),(2),(3)"));
		CBOTestTableInOut::Register(con);
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT * FROM cbo_in_out_identity((SELECT k FROM in_out_selected))");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		auto &get = planner.plan->Cast<LogicalGet>();
		while (get.children[0]->type == LogicalOperatorType::LOGICAL_PROJECTION) {
			auto &projection = *get.children[0];
			REQUIRE(projection.expressions.size() == 1);
			REQUIRE(projection.expressions[0]->GetExpressionClass() == ExpressionClass::BOUND_COLUMN_REF);
			auto child = std::move(projection.children[0]);
			get.children[0] = std::move(child);
		}
		planner.plan->ResolveOperatorTypes();
		NativeInputAlternatives::UseWideSourceStatistics(*planner.plan);
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		NativeInputAlternatives provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.best);
		if (!pruning) {
			reference_cost = selected.best->cost.total;
		} else {
			REQUIRE(selected.best->cost.total == Approx(reference_cost));
		}
		idx_t roots = 0;
		vector<unique_ptr<LogicalOperator>> logical_plans;
		vector<unique_ptr<PhysicalPlan>> direct_plans;
		for (auto &cost : engine.GetOptimizationContext(selected.best->context).cost_contexts) {
			if (!cost->IsExecutable()) {
				continue;
			}
			roots++;
			REQUIRE(cost->input.operation == CostOperation::TABLE_IN_OUT);
			REQUIRE(cost->children.size() == 1);
			auto &child = *cost->children[0];
			REQUIRE(cost->statistics);
			REQUIRE(cost->baseline_statistics);
			REQUIRE(child.statistics);
			REQUIRE(child.baseline_statistics);
			REQUIRE(cost->statistics->cardinality == child.statistics->cardinality);
			REQUIRE(cost->baseline_statistics->cardinality == CardinalityValue(10000));
			REQUIRE(child.baseline_statistics->cardinality == CardinalityValue(10000));
			REQUIRE_FALSE(cost->statistics->max_cardinality.IsValid());
			REQUIRE(cost->input.output.global_rows == cost->statistics->GetCardinalityForCost().GetDouble());
			REQUIRE(cost->input.inputs[0].global_rows == child.statistics->GetCardinalityForCost().GetDouble());
			NativeCostModel model;
			CostResources resources;
			auto expected = model.Estimate(cost->input, resources, {child.cost});
			REQUIRE(expected.total == Approx(cost->cost.total));
			resources.require_known_memory = true;
			REQUIRE(model.Estimate(cost->input, resources, {child.cost}).rejection == CostRejection::UNKNOWN_MEMORY);
			auto fixed = NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			REQUIRE(fixed->output_types == vector<LogicalType> {LogicalType::INTEGER});
			auto direct =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *cost, provider, budget, *planner.binder);
			CHECK(NativeBinding(*direct).implementation == NativePhysicalImplementation::TABLE_IN_OUT);
			const auto &program = NativeBinding(*direct).Require<NativeTableInOutInputPlan>();
			CHECK(program == provider.GetParameters(*cost).GetProgram<NativeTableInOutInputPlan>());
			REQUIRE(direct->children.size() == 1);
			CHECK(direct->children[0]->source_cost_context == child.id.index);
			auto logical =
			    NativePlanSelection::ConsumeLogicalTree(std::move(direct), [&]() { budget.RecordMandatoryWork(); });
			CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(*logical).HasError());
			CHECK(logical->types == fixed->output_types);
			auto capabilities = provider.GetSourceCapabilities(*cost, budget);
			auto physical = SealAndTranslate(*con.context, std::move(fixed));
			REQUIRE(capabilities.source_order == PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()));
			REQUIRE(capabilities.supports_batch_index == physical->Root().AllSourcesSupportBatchIndex());
			logical_plans.push_back(std::move(logical));
			direct_plans.push_back(std::move(physical));
		}
		REQUIRE(roots > 0);
		SearchEnvironment strict;
		strict.resources.require_known_memory = true;
		REQUIRE_FALSE(engine.Optimize(root, required, strict).best);
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=false"));
		auto check_rows = [](QueryResult &actual) {
			REQUIRE_NO_FAIL(actual);
			REQUIRE(actual.RowCount() == 4);
			vector<bool> seen(4, false);
			for (idx_t row = 0; row < 4; row++) {
				auto value = actual.Collection().GetValue(0, row);
				REQUIRE(value.type() == LogicalType::INTEGER);
				auto key = value.GetValue<int32_t>();
				REQUIRE(key >= 0);
				REQUIRE(key < 4);
				REQUIRE_FALSE(seen[NumericCast<idx_t>(key)]);
				seen[NumericCast<idx_t>(key)] = true;
			}
		};
		auto prepared = con.Prepare("SELECT 0::INTEGER");
		REQUIRE_FALSE(prepared->HasError());
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		for (idx_t index = 0; index < direct_plans.size(); index++) {
			auto expected = con.Query(make_uniq<LogicalPlanStatement>(std::move(logical_plans[index])));
			check_rows(*expected);
			owner.physical_plan = std::move(direct_plans[index]);
			owner.properties.always_require_rebind = false;
			auto actual = prepared->Execute();
			check_rows(*actual);
		}
		REQUIRE_NO_FAIL(con.Query("SET enable_optimizer=true"));
		con.Rollback();
	}
}

TEST_CASE("CBO bound table-in-out sources retain native capabilities and defer callback state memory",
          "[cbo][cbo_native_physical][cbo_a58_table_in_out_bound_source]") {
	const vector<string> queries {
	    "SELECT * FROM range(3)", "SELECT * FROM generate_series(3)",
	    "SELECT * FROM range(TIMESTAMP '2020-01-01',TIMESTAMP '2020-01-04',INTERVAL '1 day')",
	    "SELECT * FROM generate_series(TIMESTAMP '2020-01-01',TIMESTAMP '2020-01-04',INTERVAL '1 day')"};
	auto profile = GENERATE(range(idx_t(0), idx_t(4)));
	DuckDB db(nullptr);
	Connection con(db);
	auto native = con.Query(queries[profile]);
	REQUIRE_NO_FAIL(*native);
	REQUIRE(native->RowCount() == (profile == 1 || profile == 3 ? 4 : 3));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(queries[profile]);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
	while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	REQUIRE(selected.best->input.operation == CostOperation::SCAN);
	auto capabilities = provider.GetSourceCapabilities(*selected.best, budget);
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	auto physical = SealAndTranslate(*con.context, std::move(artifact));
	REQUIRE(capabilities.source_order == PhysicalPlanGenerator::OrderPreservationRecursive(physical->Root()));
	REQUIRE(capabilities.supports_batch_index == physical->Root().AllSourcesSupportBatchIndex());
	SearchEnvironment strict;
	strict.resources.require_known_memory = true;
	CHECK(selected.best->cost.memory_check_deferred);
	CHECK(selected.best->cost.memory_is_estimate);
	CHECK_FALSE(engine.Optimize(root, required, strict).best);
	con.Rollback();
}

TEST_CASE("Limited distinct charges direct keys by batch and hashes every consumed row",
          "[cbo][cbo_native_physical][cbo_limited_key_work]") {
	const auto pruning = GENERATE(false, true);
	const auto threads = GENERATE(1, 2);
	const auto limit = GENERATE(100000, 34304, 1);
	const bool sliced = threads == 1 && limit != 34304 && GENERATE(false, true);
	const bool cross = !sliced && limit != 100000;
	const double batch = cross ? 512 : STANDARD_VECTOR_SIZE;
	const double offset = sliced ? 17 : 0;
	const double consumed = limit == 1 ? batch * threads - offset : sliced ? 98304 : limit;
	CAPTURE(pruning, threads, limit, sliced);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	con.BeginTransaction();
	Parser parser(*con.context);
	const string source = sliced  ? "(SELECT i FROM range(110000) t(i) LIMIT 98304 OFFSET 17) s"
	                      : cross ? "range(512) t(i), range(67) u(j)"
	                              : "range(100000) t(i)";
	parser.ParseQuery("SELECT DISTINCT i FROM " + source + " LIMIT " + to_string(limit));
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_LIMIT);
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 300000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	auto chosen = selected.best;
	while (chosen->input.operation != CostOperation::HASH_AGGREGATE &&
	       chosen->input.operation != CostOperation::LIMITED_DISTINCT) {
		REQUIRE(chosen->children.size() == 1);
		chosen = chosen->children[0];
	}
	REQUIRE(chosen->key->required.distinct_limit == optional_idx(limit));
	bool found_hash = false;
	bool found = false;
	for (auto &alternative : engine.GetOptimizationContext(chosen->context).cost_contexts) {
		if (!alternative->IsExecutable()) {
			continue;
		}
		auto &cost = alternative->input;
		CAPTURE(cost.operation, cost.extra_cpu_work, alternative->cost.total, chosen->cost.total);
		if (cost.operation == CostOperation::HASH_AGGREGATE) {
			found_hash = true;
			const auto rows = cost.inputs[0].local_rows;
			CHECK(cost.inputs[0].batch_rows == batch);
			auto &manager = BufferManager::GetBufferManager(*con.context);
			RadixHTMemoryConfig memory(sizeof(int64_t), true, false, threads, manager.GetOperatorMemoryLimit(),
			                           manager.GetBlockAllocSize());
			CHECK(cost.extra_cpu_work == memory.SinkCapacity() + rows + std::ceil((rows + offset) / batch));
		}
		if (cost.operation == CostOperation::LIMITED_DISTINCT) {
			found = true;
			CHECK(cost.inputs[0].batch_rows == batch);
			CHECK(cost.consumed_rows == consumed);
			CHECK(cost.extra_cpu_work == consumed + std::ceil((consumed + offset) / batch));
		}
	}
	REQUIRE(found_hash);
	REQUIRE(found);
	con.Rollback();
}

TEST_CASE("CBO limited distinct prices selected complete input and validates its consuming limit",
          "[cbo][cbo_native_physical][cbo_a58_limited_distinct_contract]") {
	auto quota = GENERATE(idx_t(0), idx_t(300000));
	auto pruning = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT DISTINCT i%100 v FROM range(1000000) t(i) LIMIT 10");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_LIMIT);
	planner.plan->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, quota);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider, pruning);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto selected = engine.Optimize(root, required);
	REQUIRE(selected.best);
	vector<shared_ptr<const CostContext>> pending {selected.best};
	shared_ptr<const CostContext> limited;
	while (!pending.empty()) {
		auto cost = pending.back();
		pending.pop_back();
		if (cost->input.operation == CostOperation::LIMITED_DISTINCT) {
			REQUIRE_FALSE(limited);
			limited = cost;
		}
		for (auto &child : cost->children) {
			pending.push_back(child);
		}
	}
	REQUIRE(limited);
	REQUIRE(limited->children.size() == 1);
	auto &child = *limited->children[0];
	REQUIRE(child.statistics);
	REQUIRE(child.baseline_statistics);
	CHECK_FALSE(child.properties.distinct_limit.IsValid());
	CHECK(limited->properties.distinct_limit == optional_idx(10));
	CHECK(limited->input.inputs[0].global_rows == child.statistics->GetCardinalityForCost().GetDouble());
	CHECK(limited->input.inputs[0].global_rows == 1000000);
	CHECK(limited->input.consumed_rows == STANDARD_VECTOR_SIZE);
	CHECK_FALSE(limited->input.can_spill);
	CHECK_FALSE(limited->input.can_spill_while_scanning);
	REQUIRE(limited->input.aggregate_memory_bytes);
	CHECK(*limited->input.aggregate_memory_bytes > 0);
	REQUIRE(limited->statistics);
	REQUIRE(limited->baseline_statistics);
	CHECK(limited->input.output.global_rows == limited->statistics->GetCardinalityForCost().GetDouble());
	CHECK(limited->statistics->max_cardinality == limited->baseline_statistics->max_cardinality);
	// Inspect the refined pair before canonical group statistics can hide duplicate snapshots.
	SearchBudget control(*con.context, 100000);
	auto candidate =
	    FirstSeedForTest(provider, limited->key->group, limited->key->required, limited->key->environment, control);
	REQUIRE(candidate);
	REQUIRE(candidate->cost.operation == CostOperation::LIMITED_DISTINCT);
	REQUIRE(candidate->pricing);
	auto cost_owner = *limited;
	cost_owner.statistics = cost_owner.baseline_statistics;
	auto shared = candidate->pricing.Evaluate(cost_owner, control, true);
	REQUIRE(shared);
	REQUIRE(shared->statistics);
	REQUIRE(shared->statistics->current);
	CHECK(shared->statistics->current == shared->statistics->baseline);
	auto &baseline = *cost_owner.baseline_statistics;
	auto view = baseline.CopyStatistics(control);
	RelationStatisticsHelper::ApplyCardinality(view.relation, CardinalityValue(1));
	view.rows = optional_idx(1);
	cost_owner.statistics = make_shared_ptr<const NativeStatisticsSnapshot>(
	    baseline.version, baseline.group, view, control, baseline.group_version, baseline.dependencies);
	auto separate = candidate->pricing.Evaluate(cost_owner, control, true);
	REQUIRE(separate);
	REQUIRE(separate->statistics);
	REQUIRE(separate->statistics->current);
	REQUIRE(separate->statistics->baseline);
	CHECK(separate->statistics->current->estimated_rows == 1);
	CHECK(separate->statistics->baseline->estimated_rows == baseline.estimated_rows);
	CHECK(separate->statistics->baseline->estimated_rows > 1);
	const auto before = control.GetConsumedWork();
	auto serial = candidate->pricing.Evaluate(cost_owner, control, false);
	REQUIRE(serial);
	const auto total = control.GetConsumedWork() - before;
	REQUIRE(total > 1);
	auto resumed = ResumeSelectedFinalization(*candidate, cost_owner, control, total, *serial);
	REQUIRE(resumed.statistics);
	CHECK(resumed.statistics->current->estimated_rows == 1);
	CHECK(resumed.statistics->baseline->estimated_rows == baseline.estimated_rows);
	CHECK(resumed.cost.extra_cpu_work == separate->cost.extra_cpu_work);
	CHECK(resumed.cost.aggregate_memory_bytes == separate->cost.aggregate_memory_bytes);
	CHECK(resumed.cost.consumed_rows == separate->cost.consumed_rows);
	REQUIRE(resumed.parameters);
	CHECK(NativeParameters(resumed.parameters)->estimated_cardinality == 1);
	{
		SearchBudget::WorkScope stage(control, total - 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(candidate->pricing.Evaluate(cost_owner, control, false));
		REQUIRE(stage.IsSearchStopped());
	}
	cost_owner.statistics = cost_owner.baseline_statistics;
	auto restarted = candidate->pricing.Evaluate(cost_owner, control, false);
	REQUIRE(restarted);
	REQUIRE(restarted->statistics);
	CHECK(restarted->statistics->current == restarted->statistics->baseline);
	CHECK(restarted->statistics->current->estimated_rows == baseline.estimated_rows);
	auto incomplete = make_shared_ptr<CostContext>(child);
	incomplete->baseline_statistics.reset();
	cost_owner.children[0] = std::move(incomplete);
	REQUIRE_THROWS_WITH(candidate->pricing.Evaluate(cost_owner, control, false),
	                    Catch::Contains("selected child pair"));
	NativeCostModel model;
	CostResources resources;
	auto price = model.Estimate(limited->input, resources, {child.cost});
	CHECK(price.total == Approx(limited->cost.total));
	resources.require_known_memory = true;
	CHECK(model.Estimate(limited->input, resources, {child.cost}).rejection == CostRejection::UNKNOWN_MEMORY);
	auto direct =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	CHECK(NativeBinding(*direct).implementation == NativePhysicalImplementation::STREAMING_LIMIT);
	vector<reference<const cbo::PhysicalExpression>> nodes {*direct};
	idx_t distinct_nodes = 0;
	while (!nodes.empty()) {
		const auto &node = nodes.back().get();
		nodes.pop_back();
		if (NativeBinding(node).implementation == NativePhysicalImplementation::LIMITED_DISTINCT) {
			distinct_nodes++;
			CHECK(node.source_cost_context == limited->id.index);
			CHECK(NativeBinding(node).Require<NativeLimitedDistinctPlan>() ==
			      provider.GetParameters(*limited).GetProgram<NativeLimitedDistinctPlan>());
		}
		for (const auto &child_node : node.children) {
			nodes.emplace_back(*child_node);
		}
	}
	CHECK(distinct_nodes == 1);
	auto executable = SealAndTranslate(*con.context, std::move(direct));
	REQUIRE(executable->Root().type == PhysicalOperatorType::STREAMING_LIMIT);
	idx_t native_distinct = 0;
	vector<const_reference<PhysicalOperator>> physical_nodes {executable->Root()};
	while (!physical_nodes.empty()) {
		const auto &physical = physical_nodes.back().get();
		physical_nodes.pop_back();
		native_distinct += physical.type == PhysicalOperatorType::LIMITED_DISTINCT;
		for (auto child_node : physical.GetChildren()) {
			physical_nodes.push_back(child_node);
		}
	}
	REQUIRE(native_distinct == 1);
	auto prepared = con.Prepare("SELECT 0::BIGINT v");
	REQUIRE_FALSE(prepared->HasError());
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = std::move(executable);
	owner.properties.always_require_rebind = false;
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->RowCount() == 10);
	unordered_set<int64_t> values;
	for (idx_t row = 0; row < actual->RowCount(); row++) {
		const auto value = actual->Collection().GetValue(0, row).GetValue<int64_t>();
		REQUIRE(value >= 0);
		REQUIRE(value < 100);
		REQUIRE(values.insert(value).second);
	}
	auto artifact =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
	NativeBinding(*artifact).local_operator->Cast<LogicalLimit>().limit_val = BoundLimitNode::ConstantValue(100001);
	REQUIRE_THROWS_MATCHES(SealAndTranslate(*con.context, std::move(artifact)), std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL,
	                                        Catch::Contains("Limited distinct lost its consuming LIMIT permission")));
	con.Rollback();
}

TEST_CASE("Ungrouped DISTINCT costs include its native deduplication work and state",
          "[cbo][cbo_a6_ungrouped_distinct]") {
	const auto rows = GENERATE(idx_t(0), idx_t(100));
	const auto unknown = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(1000000));
	CAPTURE(rows, unknown, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cp_distinct_work AS "
	                          "SELECT CASE WHEN i%5=0 THEN NULL ELSE (i%7)::INTEGER END x FROM range(" +
	                          to_string(rows) + ") t(i)"));
	vector<CostInput> costs;
	for (auto distinct : {false, true}) {
		string sql =
		    distinct ? "SELECT count(DISTINCT x) FROM cp_distinct_work" : "SELECT count(x) FROM cp_distinct_work";
		if (!rows && !unknown) {
			sql += " WHERE false";
		}
		auto native = con.Query(sql);
		REQUIRE_NO_FAIL(*native);
		CHECK(native->Collection().GetValue(0, 0) == Value::BIGINT(rows ? (distinct ? 7 : 80) : 0));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				REQUIRE(planner.plan->children.size() == 1);
				auto child = std::move(planner.plan->children[0]);
				planner.plan = std::move(child);
			}
			if (unknown) {
				NativeInputAlternatives::UseUnknownSourceStatistics(*planner.plan);
			}
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			if (limit) {
				REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			}
			CHECK(provider.GetParameters(*result.best).implementation ==
			      NativePhysicalImplementation::UNGROUPED_AGGREGATE);
			CHECK(result.best->input.inputs[0].has_unknown_rows == unknown);
			if (!unknown) {
				CHECK(result.best->input.inputs[0].local_rows == rows);
			}
			if (unknown) {
				CHECK(result.best->cost.memory_is_estimate);
			}
			costs.push_back(result.best->input);
			auto fixed =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			owner.properties.always_require_rebind = false;
		}
		con.Commit();
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
		idx_t calls = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == physical_root.get());
			calls++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->Collection().Count() == 1);
			CHECK(actual->GetTypes() == vector<LogicalType> {LogicalType::BIGINT});
			CHECK(actual->Collection().GetValue(0, 0) == Value::BIGINT(rows ? (distinct ? 7 : 80) : 0));
		}
		config.get_result_collector = nullptr;
		CHECK(calls == 2);
	}
	REQUIRE(costs.size() == 2);
	CAPTURE(costs[0].extra_cpu_work, costs[1].extra_cpu_work, costs[0].fixed_memory_bytes, costs[1].fixed_memory_bytes,
	        costs[0].group_state_bytes, costs[1].group_state_bytes);
	CHECK(bool(costs[1].aggregate_memory_bytes));
	if (rows || unknown) {
		CHECK(costs[1].extra_cpu_work > costs[0].extra_cpu_work);
		CHECK(costs[1].fixed_memory_bytes > costs[0].fixed_memory_bytes);
	} else {
		CHECK(costs[1].extra_cpu_work == 0);
		CHECK(costs[1].fixed_memory_bytes < 1024);
	}
}

TEST_CASE("Grouped DISTINCT costs include its native deduplication work and state", "[cbo][cbo_a6_grouped_distinct]") {
	const auto rows = GENERATE(idx_t(0), idx_t(100));
	const auto unknown = GENERATE(false, true);
	const auto limit = GENERATE(idx_t(0), idx_t(1000000));
	CAPTURE(rows, unknown, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE cp_grouped_distinct_work AS "
	              "SELECT CASE WHEN i%5=0 THEN NULL ELSE (i%7)::INTEGER END x, 'g' || (i%4)::VARCHAR AS g FROM range(" +
	              to_string(rows) + ") t(i)"));
	vector<CostInput> costs;
	vector<double> local_reads;
	for (auto distinct : {false, true}) {
		string sql = distinct ? "SELECT g,count(DISTINCT x) FROM cp_grouped_distinct_work"
		                      : "SELECT g,count(x) FROM cp_grouped_distinct_work";
		if (!rows && !unknown) {
			sql += " WHERE false";
		}
		sql += " GROUP BY g";
		auto native = con.Query(sql);
		REQUIRE_NO_FAIL(*native);
		CHECK(native->Collection().Count() == (rows ? 4 : 0));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				REQUIRE(planner.plan->children.size() == 1);
				auto child = std::move(planner.plan->children[0]);
				planner.plan = std::move(child);
			}
			if (unknown) {
				NativeInputAlternatives::UseUnknownSourceStatistics(*planner.plan);
			}
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			if (limit) {
				REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			}
			CHECK(provider.GetParameters(*result.best).implementation == NativePhysicalImplementation::HASH_AGGREGATE);
			CHECK(result.best->input.inputs[0].has_unknown_rows == unknown);
			if (!unknown) {
				CHECK(result.best->input.inputs[0].local_rows == rows);
			}
			if (unknown) {
				CHECK(result.best->cost.memory_is_estimate);
			}
			costs.push_back(result.best->input);
			REQUIRE(result.best->children.size() == 1);
			local_reads.push_back(result.best->cost.read_bytes - result.best->children[0]->cost.read_bytes);
			auto fixed =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
			owner.properties.always_require_rebind = false;
		}
		con.Commit();
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		optional_ptr<PhysicalOperator> physical_root = owner.physical_plan->Root();
		idx_t calls = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == physical_root.get());
			calls++;
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			REQUIRE(actual->Collection().Count() == (rows ? 4 : 0));
			CHECK(actual->GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::BIGINT});
			std::map<string, int64_t> values;
			for (idx_t i = 0; i < actual->Collection().Count(); i++) {
				auto group = actual->Collection().GetValue(0, i).GetValue<string>();
				REQUIRE(values.emplace(group, actual->Collection().GetValue(1, i).GetValue<int64_t>()).second);
			}
			for (idx_t i = 0; i < (rows ? 4 : 0); i++) {
				CHECK(values.at("g" + to_string(i)) == (distinct ? 7 : 20));
			}
		}
		config.get_result_collector = nullptr;
		CHECK(calls == 2);
	}
	REQUIRE(costs.size() == 2);
	REQUIRE(local_reads.size() == 2);
	for (idx_t i = 0; i < costs.size(); i++) {
		auto external_reads = costs[i].inputs[0].local_rows * costs[i].inputs[0].width_bytes;
		CAPTURE(i, local_reads[i], external_reads);
		if (i == 1 && (rows || unknown)) {
			CHECK(local_reads[i] > external_reads);
		} else {
			CHECK(local_reads[i] == Approx(external_reads));
		}
	}
	CAPTURE(costs[0].extra_cpu_work, costs[1].extra_cpu_work, costs[0].fixed_memory_bytes, costs[1].fixed_memory_bytes,
	        costs[0].group_state_bytes, costs[1].group_state_bytes);
	CHECK(bool(costs[1].aggregate_memory_bytes));
	if (rows || unknown) {
		REQUIRE(costs[1].distinct_inputs.size() == 1);
		const auto input_rows = costs[1].inputs[0].local_rows;
		const auto replay_rows = costs[1].distinct_inputs[0].local_rows;
		// Project the grouping and DISTINCT columns per batch. Hash and replay still consume rows.
		const auto batches = std::ceil(input_rows / STANDARD_VECTOR_SIZE);
		auto &manager = BufferManager::GetBufferManager(*con.context);
		RadixHTMemoryConfig memory(sizeof(idx_t), true, false, 1, manager.GetOperatorMemoryLimit(),
		                           manager.GetBlockAllocSize());
		// The VARCHAR group key needs an extra word for hashing and for each matching group.
		const auto hits = MaxValue(0.0, input_rows - costs[1].output.local_rows);
		const auto string_work = (sizeof(string_t) / sizeof(uint64_t) - 1) * (input_rows + hits);
		CHECK(costs[1].extra_cpu_work ==
		      Approx(2 * memory.SinkCapacity() + 2 * batches + 5 * input_rows + 2 * replay_rows + string_work));
		CHECK(costs[1].fixed_memory_bytes > costs[0].fixed_memory_bytes);
	} else {
		CHECK(costs[1].extra_cpu_work == 0);
		CHECK(costs[1].fixed_memory_bytes < 1024);
	}
}

TEST_CASE("Native DISTINCT replay inputs follow filtered mixed grouped and nested fixed plans",
          "[cbo][cbo_distinct_reads]") {
	const idx_t profile = GENERATE(0, 1, 2, 3, 4, 5, 6);
	CAPTURE(profile);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE replay_inputs AS "
	                          "SELECT CASE WHEN i%5=0 THEN NULL ELSE (i%7)::INTEGER END x, "
	                          "'g' || (i%4)::VARCHAR AS g FROM range(100) t(i)"));
	const vector<string> expressions {"count(DISTINCT x)",
	                                  "count(DISTINCT x),count(*)",
	                                  "count(DISTINCT x) FILTER (WHERE false)",
	                                  "count(DISTINCT x),sum(DISTINCT x)",
	                                  "count(DISTINCT x)",
	                                  "count(DISTINCT [x,x]::INTEGER[2])",
	                                  "count(DISTINCT {'a':x,'b':[x,x]::INTEGER[2]})"};
	auto sql = "SELECT g," + expressions[profile] + " FROM replay_inputs GROUP BY " +
	           string(profile == 4 ? "GROUPING SETS ((g),())" : "g");
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 1000000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.outcome == SearchOutcome::COMPLETED);
		REQUIRE(selected.best);
		auto &inputs = selected.best->input.distinct_inputs;
		REQUIRE(inputs.size() == (profile == 3 || profile == 4 ? 2 : 1));
		for (idx_t i = 0; i < inputs.size(); i++) {
			const double width = profile == 5 ? 24 : (profile == 6 ? 28 : 20);
			CHECK(inputs[i].width_bytes == width);
			CHECK(inputs[i].local_rows <= selected.best->input.inputs[0].local_rows);
			CHECK(inputs[i].has_variable_width);
		}
		auto fixed =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(fixed));
		owner.properties.always_require_rebind = false;
	}
	con.Commit();
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	optional_ptr<PhysicalOperator> root = owner.physical_plan->Root();
	idx_t calls = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(&data.physical_plan->Root() == root.get());
		calls++;
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		auto expected_types = vector<LogicalType> {LogicalType::VARCHAR, LogicalType::BIGINT};
		if (profile == 1 || profile == 3) {
			expected_types.push_back(profile == 1 ? LogicalType::BIGINT : LogicalType::HUGEINT);
		}
		CHECK(actual->GetTypes() == expected_types);
		REQUIRE(actual->RowCount() == (profile == 4 ? 5 : 4));
		auto rows = actual->Collection().GetRows();
		set<string> groups;
		for (idx_t i = 0; i < actual->RowCount(); i++) {
			auto key = rows.GetValue(0, i);
			CHECK(groups.insert(key.IsNull() ? "all" : key.GetValue<string>()).second);
			CHECK(rows.GetValue(1, i) == Value::BIGINT(profile == 2 ? 0 : (profile >= 5 ? 8 : 7)));
			if (profile == 1 || profile == 3) {
				CHECK(rows.GetValue(2, i) == (profile == 1 ? Value::BIGINT(25) : Value::HUGEINT(21)));
			}
		}
		for (idx_t i = 0; i < 4; i++) {
			CHECK(groups.count("g" + to_string(i)) == 1);
		}
		CHECK(groups.count("all") == (profile == 4 ? 1 : 0));
	}
	config.get_result_collector = nullptr;
	CHECK(calls == 2);
}

TEST_CASE("Native function metadata recursion observes the optional finalization budget before callbacks",
          "[cbo][cbo_native_function_metadata][cbo_a5_aggregate_failure]") {
	const auto mode =
	    GENERATE(SearchBudget::WorkScope::LimitMode::THROW, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE metadata_budget(k INTEGER NOT NULL); "
	                          "INSERT INTO metadata_budget VALUES(10),(20),(30)"));
	auto state = make_shared_ptr<NativeFunctionMetadataBudget>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-function-metadata-budget", state);
	con.BeginTransaction();
	string filter = "coalesce(";
	for (idx_t i = 0; i < 512; i++) {
		filter += "NULL::BOOLEAN,";
	}
	filter += "true)";
	Parser parser(*con.context);
	parser.ParseQuery("SELECT count(k) FILTER(WHERE " + filter + ") FROM metadata_budget");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(planner.plan->children.size() == 1);
		auto child = std::move(planner.plan->children[0]);
		planner.plan = std::move(child);
	}
	REQUIRE(planner.plan->expressions.size() == 1);
	planner.plan->expressions[0]->Cast<BoundAggregateExpression>().FunctionMutable().SetStatisticsCallback(
	    NativeFunctionMetadataBudget::Statistics);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	auto original = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto owner = engine.CreateIncumbent(root, required);
	REQUIRE(owner);
	auto candidate = FirstSeedForTest(provider, root, required, {}, budget);
	REQUIRE(candidate);
	REQUIRE(candidate->pricing);
	state->callbacks = 0;
	auto before = budget.GetConsumedWork();
	{
		SearchBudget::WorkScope local(budget, 128, mode);
		if (mode == SearchBudget::WorkScope::LimitMode::THROW) {
			REQUIRE_THROWS_AS(candidate->pricing.Evaluate(*owner, budget, false), SearchBudget::WorkLimitReached);
		} else {
			CHECK_FALSE(candidate->pricing.Evaluate(*owner, budget, false));
			CHECK(local.IsSearchStopped());
		}
		CHECK(state->callbacks == 0);
		CHECK(budget.GetConsumedWork() - before == 128);
	}
	CHECK_FALSE(budget.IsExhausted());
	auto finalized = candidate->pricing.Evaluate(*owner, budget, false);
	REQUIRE(finalized);
	CHECK(state->callbacks == 1);
	auto &unchanged = memo.GetOperatorSnapshot(original).GetOperator().expressions[0]->Cast<BoundAggregateExpression>();
	REQUIRE(unchanged.GetFilter());
	idx_t nodes = 0;
	vector<reference<const Expression>> pending {*unchanged.GetFilter()};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		nodes++;
		ExpressionIterator::EnumerateChildren(node, [&](const Expression &child) { pending.push_back(child); });
	}
	CHECK(nodes > 512);
	con.context->GetContext().GetRegisteredState().Remove("cbo-function-metadata-budget");
	con.Rollback();
}

TEST_CASE("Native function metadata validates explicit layouts before invoking callbacks",
          "[cbo][cbo_native_function_metadata]") {
	const auto collated = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE metadata_layout(k " + string(collated ? "VARCHAR COLLATE nocase" : "INTEGER") + ")"));
	auto state = make_shared_ptr<NativeFunctionMetadataBudget>();
	con.context->GetContext().GetRegisteredState().Insert("cbo-function-metadata-budget", state);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT count(k) FROM metadata_layout");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto root = std::move(planner.plan);
	while (root->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(root->children.size() == 1);
		auto child = std::move(root->children[0]);
		root = std::move(child);
	}
	root->ResolveOperatorTypes();
	auto bindings = root->children[0]->GetColumnBindings();
	auto types = root->children[0]->types;
	REQUIRE(bindings.size() == 1);
	REQUIRE(types.size() == 1);
	root->children.clear();
	root->expressions[0]->Cast<BoundAggregateExpression>().FunctionMutable().SetStatisticsCallback(
	    NativeFunctionMetadataBudget::Statistics);
	StatisticsPropagator propagator(*con.context);
	CHECK_THROWS_WITH(propagator.PropagateOperatorExpressions(*root, bindings, {}, {}, nullptr),
	                  Catch::Contains("input layout"));
	auto conflicting_bindings = bindings;
	conflicting_bindings.push_back(bindings[0]);
	auto conflicting_types = types;
	conflicting_types.push_back(LogicalType::BIGINT);
	CHECK_THROWS_WITH(
	    propagator.PropagateOperatorExpressions(*root, conflicting_bindings, conflicting_types, {}, nullptr),
	    Catch::Contains("conflicting input binding types"));
	column_binding_map_t<unique_ptr<BaseStatistics>> missing;
	missing.emplace(bindings[0], nullptr);
	CHECK_THROWS_WITH(propagator.PropagateOperatorExpressions(*root, bindings, types, std::move(missing), nullptr),
	                  Catch::Contains("input binding"));
	column_binding_map_t<unique_ptr<BaseStatistics>> mistyped;
	mistyped.emplace(bindings[0],
	                 BaseStatistics::CreateUnknown(collated ? LogicalType::VARCHAR : LogicalType::BIGINT).ToUnique());
	CHECK_THROWS_WITH(propagator.PropagateOperatorExpressions(*root, bindings, types, std::move(mistyped), nullptr),
	                  Catch::Contains("input binding"));
	LogicalDummyScan unsupported(TableIndex(1000));
	CHECK_THROWS_WITH(propagator.PropagateOperatorExpressions(unsupported, bindings, types, {}, nullptr),
	                  Catch::Contains("aggregate or Window"));
	CHECK(state->callbacks == 0);
	column_binding_map_t<unique_ptr<BaseStatistics>> valid;
	valid.emplace(bindings[0], BaseStatistics::CreateUnknown(types[0]).ToUnique());
	propagator.PropagateOperatorExpressions(*root, bindings, types, std::move(valid), make_uniq<NodeStatistics>(3));
	CHECK(state->callbacks == 1);
	CHECK(root->children.empty());
	con.context->GetContext().GetRegisteredState().Remove("cbo-function-metadata-budget");
	con.Rollback();
}

TEST_CASE("CBO native recipes reject rolled back expressions at equal Memo versions",
          "[cbo][cbo_physical_candidates][cbo_physical_revision_identity]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	auto constant = [](idx_t table, int32_t value, unique_ptr<LogicalOperator> child) {
		vector<unique_ptr<Expression>> expressions;
		expressions.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(value)));
		auto result = make_uniq<LogicalProjection>(TableIndex(table), std::move(expressions));
		result->children.push_back(std::move(child));
		result->ResolveOperatorTypes();
		return result;
	};
	auto input = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
	auto stable = memo.InsertLogicalPlan(constant(10, 42, memo.CopyRepresentativePlan(input)));
	auto filter = make_uniq<LogicalFilter>(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));
	filter->children.push_back(memo.CopyRepresentativePlan(stable));
	filter->ResolveOperatorTypes();
	auto target = memo.InsertLogicalPlan(std::move(filter));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	NativeCandidatePlan provisional;
	auto first = provisional.AddExpression(
	    NativeOperatorSnapshot::CaptureOperator(constant(20, 7, memo.CopyRepresentativePlan(input))).snapshot,
	    {NativeCandidateInput::ExistingGroup(input)});
	auto second = provisional.AddExpression(
	    NativeOperatorSnapshot::CaptureOperator(constant(21, 42, constant(20, 7, memo.CopyRepresentativePlan(input))))
	        .snapshot,
	    {NativeCandidateInput::NewExpression(first)});
	provisional.AddExpression(
	    NativeOperatorSnapshot::CaptureOperator(
	        constant(22, 42, constant(21, 42, constant(20, 7, memo.CopyRepresentativePlan(input)))))
	        .snapshot,
	    {NativeCandidateInput::NewExpression(second)});
	idx_t permits = 0;
	idx_t observed_version = DConstants::INVALID_INDEX;
	idx_t observed_revision = DConstants::INVALID_INDEX;
	idx_t provider_version = DConstants::INVALID_INDEX;
	optional<SearchCandidate> retained;
	GroupExpressionId expression;
	auto permit = [&]() {
		if (++permits < 3) {
			return true;
		}
		observed_version = memo.GetVersion();
		observed_revision = memo.GetRevision();
		auto group = GroupId(memo.GetGroupCount() - 1);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(group, budget);
		retained = FirstSeedForTest(provider, group, required, {}, budget);
		REQUIRE(retained);
		expression = provider.GetParameters(*retained).expression;
		REQUIRE(expression.index < memo.GetExpressionCount());
		provider_version = provider.GetVersion();
		return false;
	};
	REQUIRE_FALSE(memo.InsertEquivalentPlan(target, std::move(provisional), {}, permit));
	REQUIRE(permits == 3);
	NativeCandidatePlan committed;
	committed.AddExpression(
	    NativeOperatorSnapshot::CaptureOperator(constant(23, 42, memo.CopyRepresentativePlan(stable))).snapshot,
	    {NativeCandidateInput::ExistingGroup(stable)});
	REQUIRE(memo.InsertEquivalentPlan(target, std::move(committed)));
	REQUIRE(memo.GetVersion() == observed_version);
	REQUIRE(memo.GetRevision() != observed_revision);
	REQUIRE(expression.index >= memo.GetExpressionCount());
	CHECK(provider.GetVersion() != provider_version);
	CHECK_THROWS_WITH(provider.GetParameters(*retained), Catch::Contains("Stale"));
	con.Rollback();
}
