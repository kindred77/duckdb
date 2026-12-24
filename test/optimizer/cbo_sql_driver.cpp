#include "catch.hpp"
#include "test_helpers.hpp"
#include "../sqlite/sqllogic_test_runner.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/optimizer_extension.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

using namespace duckdb;

namespace {
struct RuleSQLInfo : public OptimizerExtensionInfo {
	idx_t queries = 0;
	idx_t aggregate_choices = 0;
	idx_t join_choices = 0;
	idx_t skipped = 0;
	idx_t disabled_queries = 0;
};

bool RuleSQLSupported(const LogicalOperator &plan) {
	vector<reference<const LogicalOperator>> pending {plan};
	while (!pending.empty()) {
		auto &node = pending.back().get();
		pending.pop_back();
		switch (node.type) {
		case LogicalOperatorType::LOGICAL_DUMMY_SCAN:
		case LogicalOperatorType::LOGICAL_PROJECTION:
		case LogicalOperatorType::LOGICAL_FILTER:
		case LogicalOperatorType::LOGICAL_CROSS_PRODUCT:
		case LogicalOperatorType::LOGICAL_COMPARISON_JOIN:
		case LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY:
		case LogicalOperatorType::LOGICAL_ORDER_BY:
		case LogicalOperatorType::LOGICAL_LIMIT:
			break;
		case LogicalOperatorType::LOGICAL_GET: {
			auto &get = node.Cast<LogicalGet>();
			if (get.bind_info || get.dynamic_filters || !get.children.empty() || !get.projected_input.empty() ||
			    !get.input_table_types.empty()) {
				return false;
			}
			break;
		}
		default:
			return false;
		}
		for (auto &child : node.children) {
			pending.push_back(*child);
		}
	}
	return true;
}

class RuleSQLRunner : public SQLLogicTestRunner {
public:
	RuleSQLRunner() : SQLLogicTestRunner(""), info(make_shared_ptr<RuleSQLInfo>()) {
	}
	shared_ptr<RuleSQLInfo> info;

	void LoadDatabase(string path, bool load_extensions) override {
		SQLLogicTestRunner::LoadDatabase(std::move(path), load_extensions);
		OptimizerExtension extension;
		extension.optimizer_info = info;
		extension.pre_optimize_function = [](OptimizerExtensionInput &input, unique_ptr<LogicalOperator> &plan) {
			auto &info = static_cast<RuleSQLInfo &>(*input.info);
			if (!RuleSQLSupported(*plan)) {
				info.skipped++;
				return;
			}
			info.queries++;
			SearchBudget budget(input.context, 300000);
			plan = NativeRuleAdapter::NormalizeInput(input.optimizer, std::move(plan), budget);
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(plan));
			NativeRuleRegistry registry;
			RegisterNativeAggregateRules(registry);
			RegisterNativeJoinRules(registry);
			NativeRuleSearch search(input.optimizer, memo, budget, registry);
			REQUIRE(search.Explore() == SchedulerResult::COMPLETED);
			if (input.optimizer.OptimizerDisabled(OptimizerType::PARTIAL_AGGREGATE_PUSHDOWN) &&
			    input.optimizer.OptimizerDisabled(OptimizerType::JOIN_ORDER)) {
				info.disabled_queries++;
				REQUIRE(search.GetCandidateRecords().empty());
			}
			auto select = [&](GroupId group) {
				for (auto it = search.GetCandidateRecords().rbegin(); it != search.GetCandidateRecords().rend(); ++it) {
					if (memo.ResolveGroup(it->target) == group && it->invalidates_all) {
						auto type = memo.GetOperatorSnapshot(it->source).GetOperator().type;
						info.aggregate_choices += type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
						info.join_choices += type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
						return it->insertion.expression;
					}
				}
				return GroupExpressionId();
			};
			plan = NativeRuleFragment::ExtractLogicalPlan(memo, root, select, budget, input.optimizer.binder);
		};
		OptimizerExtension::Register(DBConfig::GetConfig(*con->context), std::move(extension));
	}
};
} // namespace

TEST_CASE("CBO native rule SQL corpus executes selected complete plans", "[cbo][cbo_sql_driver]") {
	RuleSQLRunner runner;
	runner.ExecuteFile("test/optimizer/cbo/rule_semantics.test");
	REQUIRE_FALSE(runner.test_skipped_requirement);
	REQUIRE(runner.info->queries >= 10);
	REQUIRE(runner.info->aggregate_choices > 0);
	REQUIRE(runner.info->join_choices > 0);
	REQUIRE(runner.info->disabled_queries > 0);
	auto selected_before = runner.info->aggregate_choices;
	auto result = runner.con->Query("SELECT d.k AS key_name,sum(f.v) AS total_name FROM cf f JOIN cd d ON f.k=d.k "
	                                "GROUP BY d.k ORDER BY key_name");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->ColumnName(0) == "key_name");
	REQUIRE(result->ColumnName(1) == "total_name");
	REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::INTEGER, LogicalType::HUGEINT});
	REQUIRE(runner.info->aggregate_choices > selected_before);
	auto queries_before = runner.info->queries;
	auto correlated = runner.con->Query("SELECT f.k,(SELECT sum(d.k) FROM cd d WHERE d.k=f.k) FROM cf f");
	REQUIRE_NO_FAIL(*correlated);
	REQUIRE(correlated->Collection().Count() == 5);
	REQUIRE(runner.info->queries > queries_before);
}
