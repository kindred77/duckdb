#include "duckdb/optimizer/cbo/xforms/native_rule_adapter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "cbo_test_helpers.hpp"
#include "duckdb/optimizer/cbo/engine/physical_search_session.hpp"
#include "cbo_plan_fixture.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/execution/operator/aggregate/physical_hash_aggregate.hpp"
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/optimizer/cbo/operators/physical_expression.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/planner/operator/logical_aggregate.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/execution/operator/projection/physical_projection.hpp"
#include "duckdb/optimizer/cbo/operators/native_operator_view.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/execution/operator/persistent/physical_update.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/operator/logical_pivot.hpp"
#include "duckdb/planner/operator/logical_column_data_get.hpp"
#include "duckdb/execution/operator/scan/physical_column_data_scan.hpp"
#include "duckdb/execution/operator/scan/physical_table_scan.hpp"
#include "duckdb/common/exception/conversion_exception.hpp"
#include "duckdb/catalog/catalog.hpp"
#include "duckdb/parser/parsed_data/create_table_function_info.hpp"
#include "duckdb/common/atomic.hpp"
#include "duckdb/common/thread.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/execution/radix_ht_memory.hpp"
#include "duckdb/parallel/pipeline_broadcast_exchange.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_any_join.hpp"
#include "duckdb/planner/operator/logical_comparison_join.hpp"
#include "duckdb/planner/operator/logical_delim_get.hpp"
#include "duckdb/optimizer/build_probe_side_optimizer.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_materialized_cte.hpp"
#include "duckdb/planner/operator/logical_cteref.hpp"
#include "duckdb/execution/operator/set/physical_cte.hpp"
#include "duckdb/execution/operator/set/physical_recursive_cte.hpp"
#include "duckdb/execution/operator/join/physical_recursive_cte_key_join.hpp"
#include "duckdb/execution/operator/set/physical_union.hpp"
#include "duckdb/common/types/column/column_data_collection.hpp"
#include "duckdb/planner/operator/logical_empty_result.hpp"
#include "duckdb/execution/window_plan.hpp"
#include "duckdb/execution/aggregate_plan.hpp"
#include "duckdb/planner/expression/bound_aggregate_expression.hpp"
#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "duckdb/optimizer/cbo/engine/native_plan_selection.hpp"
#include "duckdb/optimizer/cbo/optimizer/cost_based_optimizer.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/logical_plan_verifier.hpp"
#include "duckdb/planner/operator/logical_order.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rule_fragment.hpp"
#include "duckdb/main/client_config.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/prepared_statement_data.hpp"
#include "duckdb/execution/operator/helper/physical_result_collector.hpp"
#include "duckdb/execution/operator/helper/physical_vacuum.hpp"

#include <algorithm>
#include <chrono>

using namespace duckdb;

namespace {
GroupId BindSelectedQuery(Connection &con, Memo &memo, const string &sql, shared_ptr<Binder> &binder) {
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	binder = planner.binder;
	return memo.InsertLogicalPlan(std::move(planner.plan));
}

idx_t SelectedPhysicalCount(const PhysicalOperator &op, PhysicalOperatorType type, bool include_hidden = false) {
	idx_t result = op.type == type;
	if (include_hidden) {
		if (op.type == PhysicalOperatorType::RECURSIVE_KEY_JOIN) {
			auto &state = op.Cast<PhysicalRecursiveCTEKeyJoin>().StateScan();
			REQUIRE(state.recursive_cte);
			result += SelectedPhysicalCount(state, type, true);
		}
		for (auto &child : op.GetChildren()) {
			result += SelectedPhysicalCount(child, type, true);
		}
		return result;
	}
	for (auto &child : op.children) {
		result += SelectedPhysicalCount(child, type);
	}
	return result;
}

const CostContext &SelectedJoin(const Memo &memo, const CostContext &plan) {
	if (!plan.enforcer &&
	    memo.GetOperatorSnapshot(plan.expression).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
		return plan;
	}
	for (auto &child : plan.children) {
		if (!child->enforcer && memo.GetOperatorSnapshot(child->expression).GetOperator().type ==
		                            LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			return *child;
		}
	}
	throw InternalException("Missing selected test join");
}

void VisitSelectedFixture(cbo::PhysicalExpression &node, const std::function<void(cbo::PhysicalExpression &)> &visit) {
	visit(node);
	for (auto &child : node.children) {
		VisitSelectedFixture(*child, visit);
	}
}
} // namespace

TEST_CASE("CBO retains column data through extraction and rescans live shared input",
          "[cbo][cbo_plan_selection][cbo_chunk_get]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true"));
	vector<LogicalType> types {LogicalType::BIGINT, LogicalType::VARCHAR};
	const vector<column_t> ids {1, 0, 1};
	auto append = [](ColumnDataCollection &data) {
		DataChunk chunk;
		data.InitializeScanChunk(chunk);
		{
			auto numbers = FlatVector::Writer<int64_t>(chunk.data[0], STANDARD_VECTOR_SIZE);
			auto labels = FlatVector::Writer<string_t>(chunk.data[1], STANDARD_VECTOR_SIZE);
			for (idx_t row = 0; row < STANDARD_VECTOR_SIZE; row++) {
				numbers.WriteValue(int64_t(data.Count() + row));
				if (row == 0) {
					labels.WriteNull();
				} else {
					labels.WriteValue(string_t("column data retained across scans"));
				}
			}
		}
		chunk.SetChildCardinality(STANDARD_VECTOR_SIZE);
		data.Append(chunk);
	};
	for (bool shared : {false, true}) {
		CAPTURE(shared);
		auto prepared = con.Prepare("SELECT NULL::VARCHAR AS s,0::BIGINT AS i,NULL::VARCHAR AS t");
		REQUIRE_FALSE(prepared->HasError());
		auto &statement = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		shared_ptr<ColumnDataCollection> live;
		con.BeginTransaction();
		{
			auto binder = Binder::CreateBinder(*con.context);
			auto input = make_uniq<ColumnDataCollection>(*con.context, types);
			if (shared) {
				live = std::move(input);
			} else {
				append(*input);
				append(*input);
			}
			auto collection = shared ? optionally_owned_ptr<ColumnDataCollection>(live)
			                         : optionally_owned_ptr<ColumnDataCollection>(std::move(input));
			auto &storage = *collection;
			auto scan = make_uniq<LogicalColumnDataGet>(binder->GenerateTableIndex(), types, std::move(collection));
			scan->SetColumnIds(ids);
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *scan));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(scan));
			SearchBudget budget(*con.context, 10000);
			NativeStatisticsProvider provider(*con.context, memo, budget);
			auto stats = provider.GetGroupStatistics(root);
			REQUIRE(stats.GetEstimatedRows() == storage.Count());
			if (shared) {
				REQUIRE_FALSE(stats.relation.max_cardinality.IsValid());
			}
			auto extracted = memo.ExtractLogicalPlan(root, *binder, budget);
			REQUIRE(extracted->Cast<LogicalColumnDataGet>().collection.get() == &storage);
			CostBasedOptimizer optimizer(*binder, *con.context);
			statement.physical_plan = optimizer.Optimize(std::move(extracted));
			REQUIRE(optimizer.GetInfo().had_incumbent);
			auto &physical = statement.physical_plan->Root().Cast<PhysicalColumnDataScan>();
			REQUIRE(physical.collection.get() == &storage);
			REQUIRE(physical.column_ids == ids);
		}
		con.Commit();
		auto &fixed = statement.physical_plan->Root();
		for (idx_t run = 0; run < 2; run++) {
			if (shared) {
				append(*live);
				if (run == 1) {
					live.reset();
				}
			}
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(&statement.physical_plan->Root() == &fixed);
			const auto rows = (shared ? run + 1 : 2) * STANDARD_VECTOR_SIZE;
			REQUIRE(result->Collection().Count() == rows);
			for (auto row : {idx_t(0), rows - 1}) {
				auto label = row % STANDARD_VECTOR_SIZE ? Value("column data retained across scans")
				                                        : Value(LogicalType::VARCHAR);
				REQUIRE(Value::NotDistinctFrom(label, result->Collection().GetValue(0, row)));
				REQUIRE(result->Collection().GetValue(1, row) == Value::BIGINT(int64_t(row)));
				REQUIRE(Value::NotDistinctFrom(label, result->Collection().GetValue(2, row)));
			}
		}
	}
}

TEST_CASE("CBO prices only the output mapping of a predicate-free filter",
          "[cbo][cbo_plan_selection][cbo_filter_map]") {
	enum class Mapping { IDENTITY, ONE, NONE };
	const auto mapping = GENERATE(Mapping::IDENTITY, Mapping::ONE, Mapping::NONE);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t AS SELECT i, i+1 j FROM range(" +
	                          to_string(STANDARD_VECTOR_SIZE + 1) + ") t(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT i,j FROM t");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
	auto filter = make_uniq<LogicalFilter>();
	filter->children.push_back(std::move(planner.plan->children.at(0)));
	REQUIRE(filter->children[0]->type == LogicalOperatorType::LOGICAL_GET);
	if (mapping == Mapping::ONE) {
		filter->projection_map.emplace_back(1);
	}
	filter->project_none = mapping == Mapping::NONE;
	filter->ResolveOperatorTypes();
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(filter));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	const auto &selected = *result.best;
	const bool project = mapping != Mapping::IDENTITY;
	CHECK(selected.input.operation == (project ? CostOperation::VECTOR_PROJECTION : CostOperation::PASS_THROUGH));
	const auto batches = selected.input.inputs.at(0).Batches().chunks;
	REQUIRE(batches == 2);
	const auto work = project ? batches * (mapping == Mapping::ONE ? 2 : 1) : 0;
	CHECK(selected.cost.total == selected.children.at(0)->cost.total + work);
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, selected, provider, budget, *planner.binder);
	auto plan = SealAndTranslate(*con.context, std::move(tree));
	CHECK(plan->Root().type == (project ? PhysicalOperatorType::PROJECTION : PhysicalOperatorType::TABLE_SCAN));
	CHECK(plan->Root().GetTypes().size() == (mapping == Mapping::NONE ? 0 : project ? 1 : 2));
	con.Commit();
}

TEST_CASE("CBO executes both literal VALUES implementations across repeated scans",
          "[cbo][cbo_plan_selection][cbo_literal_competition]") {
	const bool folded = GENERATE(false, true);
	const bool strings = GENERATE(false, true);
	CAPTURE(folded, strings);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true"));
	string sql = "VALUES (9, 'long string payload'), (4, NULL), (9, 'long string payload')";
	if (!strings) {
		sql = "VALUES (0)";
		for (idx_t i = 1; i <= STANDARD_VECTOR_SIZE; i++) {
			sql += ",(" + to_string(i) + ")";
		}
	}
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	Optimizer optimizer(*planner.binder, *con.context);
	SearchBudget budget(*con.context, 100000);
	planner.plan = NativeRuleAdapter::NormalizeInput(optimizer, std::move(planner.plan), budget);
	while (planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION) {
		auto child = std::move(planner.plan->children.at(0));
		planner.plan = std::move(child);
	}
	REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_EXPRESSION_GET);
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	const auto operation = folded ? CostOperation::FOLDED_VALUES : CostOperation::RUNTIME_VALUES;
	shared_ptr<const CostContext> selected;
	for (auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
		if (candidate->input.operation == operation && candidate->IsExecutable() && candidate->cost.feasible) {
			selected = candidate;
			break;
		}
	}
	REQUIRE(selected);
	CHECK(bool(selected->input.column_data_block) == folded);
	CHECK(selected->cost.deferred_admission == (folded || strings));
	if (!folded && !strings) {
		REQUIRE(selected->input.projection_memory_bytes);
		CHECK(*selected->input.projection_memory_bytes == 2 * ValidityMask::ValidityMaskSize(STANDARD_VECTOR_SIZE) +
		                                                      sizeof(int32_t) + ValidityMask::ValidityMaskSize(1));
	}
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *selected, provider, budget, *planner.binder);
	owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
	CHECK(owner.physical_plan->Root().type ==
	      (folded ? PhysicalOperatorType::COLUMN_DATA_SCAN : PhysicalOperatorType::EXPRESSION_SCAN));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	con.Commit();
	for (idx_t pass = 0; pass < 2; pass++) {
		auto output = prepared->Execute();
		REQUIRE_NO_FAIL(*output);
		if (strings) {
			REQUIRE(CHECK_COLUMN(*output, 0, {9, 4, 9}));
			REQUIRE(CHECK_COLUMN(*output, 1, {Value("long string payload"), Value(), Value("long string payload")}));
		} else {
			REQUIRE(output->Collection().Count() == STANDARD_VECTOR_SIZE + 1);
			for (idx_t i = 0; i <= STANDARD_VECTOR_SIZE; i++) {
				REQUIRE(output->Collection().GetValue(0, i) == Value::INTEGER(int32_t(i)));
			}
		}
	}
}

TEST_CASE("CBO searches bound DESCRIBE and SHOW collections", "[cbo][cbo_plan_selection][cbo_chunk_get]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (const string sql : {"DESCRIBE SELECT 1 AS i, 'duck' AS s", "SHOW threads"}) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto selected = optimizer.Optimize(std::move(planner.plan));
			REQUIRE(optimizer.GetInfo().had_incumbent);
			REQUIRE(SelectedPhysicalCount(selected->Root(), PhysicalOperatorType::COLUMN_DATA_SCAN) == 1);
		}
		con.Commit();
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Equals(*expected));
	}
}

TEST_CASE("CBO isolates column data occurrences and rejects unsafe layouts",
          "[cbo][cbo_plan_selection][cbo_chunk_get]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	const vector<LogicalType> types {LogicalType::INTEGER};
	auto create = [&]() {
		return make_uniq<LogicalColumnDataGet>(TableIndex(5), types,
		                                       make_uniq<ColumnDataCollection>(*con.context, types));
	};
	Memo memo;
	auto first = memo.InsertLogicalPlan(create());
	auto second = memo.InsertLogicalPlan(create());
	REQUIRE(first != second);
	auto bad = create();
	ColumnDataCollection storage(*con.context, types);
	SECTION("borrowed") {
		bad = make_uniq<LogicalColumnDataGet>(TableIndex(5), types, storage);
	}
	SECTION("wrong type") {
		bad->chunk_types[0] = LogicalType::VARCHAR;
	}
	SECTION("wrong projection") {
		bad->column_ids[0] = 1;
	}
	auto version = memo.GetVersion();
	CHECK_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *bad));
	REQUIRE_THROWS(memo.InsertLogicalPlan(std::move(bad)));
	CHECK(memo.GetVersion() == version);
	con.Rollback();
}

static PhysicalOperator &InstallFixedQuery(Connection &con, PreparedStatement &prepared, const string &sql,
                                           optional_idx work_limit = {},
                                           optional<vector<SearchStage>> stages = nullopt) {
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		CostBasedOptimizerOptions options;
		options.stages = std::move(stages);
		if (work_limit.IsValid()) {
			options.optional_work_limit = work_limit.GetIndex();
		}
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto physical = optimizer.Optimize(std::move(planner.plan));
		REQUIRE(optimizer.GetInfo().had_incumbent);
		if (work_limit.IsValid()) {
			CHECK(optimizer.GetInfo().optional_work <= work_limit.GetIndex());
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared.GetName()));
		owner.physical_plan = std::move(physical);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	return *fixed;
}

TEST_CASE("CBO freezes hash group validity from the selected input", "[cbo][cbo_plan_selection][cbo_group_validity]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE g(i INTEGER, k VARCHAR, n VARCHAR); "
	    "INSERT INTO g VALUES (1,'alpha extended key','x'),(2,'beta extended key',NULL),(3,'alpha extended key','x')"));
	auto check = [&](const string &sql, TupleDataValidityType expected) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto baseline = con.Query(sql);
		REQUIRE_NO_FAIL(*baseline);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		reference<PhysicalOperator> node = root;
		while (node.get().type != PhysicalOperatorType::HASH_GROUP_BY) {
			REQUIRE(node.get().children.size() == 1);
			node = node.get().children[0].get();
		}
		auto &groups = node.get().Cast<PhysicalHashAggregate>().groupings;
		REQUIRE_FALSE(groups.empty());
		for (auto &group : groups) {
			CHECK(group.table_data.group_validity == expected);
		}
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Equals(*baseline));
	};
	const auto nullable = TupleDataValidityType::CAN_HAVE_NULL_VALUES;
	const string direct = "SELECT k, count(*) FROM g GROUP BY k ORDER BY k";
	check(direct, TupleDataValidityType::CANNOT_HAVE_NULL_VALUES);
	check("SELECT k,n,count(*) FROM g GROUP BY k,n ORDER BY k,n", nullable);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE ids AS SELECT i::INTEGER i FROM range(1,5) t(i)"));
	check("SELECT b.k,count(*) FROM ids a LEFT JOIN g b ON a.i=b.i GROUP BY b.k ORDER BY b.k", nullable);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='grouping_sets'"));
	check("SELECT k,count(*) FROM g GROUP BY GROUPING SETS ((k),()) ORDER BY k", nullable);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	check(direct, nullable);
}

TEST_CASE("CBO projects returned rows from a single selected write", "[cbo][cbo_plan_selection][cbo_returning]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE actual(i BIGINT PRIMARY KEY, v INTEGER DEFAULT 5, s VARCHAR); "
	              "CREATE TABLE baseline(i BIGINT PRIMARY KEY, v INTEGER DEFAULT 5, s VARCHAR)"));
	auto compare = [&](const string &sql, PhysicalOperatorType sink) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(StringUtil::Replace(sql, "actual", "baseline"));
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(fixed, sink) == 1);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Equals(*expected));
	};
	compare("INSERT INTO actual(i,s) VALUES (1,'one'),(2,NULL) RETURNING s,v+1,i,stats(v)::VARCHAR",
	        PhysicalOperatorType::INSERT);
	compare("UPDATE actual SET v=v+2 WHERE i=1 RETURNING *", PhysicalOperatorType::UPDATE);
	compare("UPDATE actual SET v=0 WHERE i=42 RETURNING v", PhysicalOperatorType::UPDATE);
	compare("MERGE INTO actual t USING (SELECT 2::BIGINT AS id) s ON t.i=s.id WHEN MATCHED THEN UPDATE SET v=9 "
	        "RETURNING merge_action,i,v",
	        PhysicalOperatorType::MERGE_INTO);
	compare("DELETE FROM actual WHERE i=1 RETURNING rowid,s,i,v", PhysicalOperatorType::DELETE_OPERATOR);
	auto remaining = con.Query("SELECT i,v FROM actual");
	REQUIRE_NO_FAIL(*remaining);
	REQUIRE(CHECK_COLUMN(*remaining, 0, {2}));
	REQUIRE(CHECK_COLUMN(*remaining, 1, {9}));
}

TEST_CASE("CBO retains old row positions in a trigger update fragment", "[cbo][cbo_plan_selection][cbo_returning]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE base(i INTEGER, s VARCHAR); CREATE TABLE audit(i INTEGER,s VARCHAR); "
	    "INSERT INTO base VALUES(1,'old'); CREATE TRIGGER changes AFTER UPDATE ON base REFERENCING OLD TABLE AS o "
	    "FOR EACH STATEMENT INSERT INTO audit SELECT i,s FROM o; SET debug_enable_cbo=true"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("UPDATE base SET s='new' WHERE i=1 RETURNING i,s");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	vector<reference<unique_ptr<LogicalOperator>>> pending {planner.plan};
	bool found = false;
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op->type == LogicalOperatorType::LOGICAL_UPDATE && op->Cast<LogicalUpdate>().capture_old_rows) {
			auto &old_columns = op->Cast<LogicalUpdate>().old_row_columns;
			auto positions = old_columns;
			REQUIRE(positions.size() == 2);
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *op));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			if (GENERATE(false, true)) {
				old_columns[0] = DConstants::INVALID_INDEX;
				REQUIRE_THROWS_MATCHES(
				    optimizer.Optimize(std::move(op)), std::exception,
				    ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("Invalid selected UPDATE old column")));
				con.Rollback();
				return;
			}
			auto physical = optimizer.Optimize(std::move(op));
			REQUIRE(physical->Root().type == PhysicalOperatorType::UPDATE);
			auto &update = physical->Root().Cast<PhysicalUpdate>();
			REQUIRE(update.capture_old_rows);
			REQUIRE(update.old_row_columns == positions);
			REQUIRE(update.types.size() == 4);
			found = true;
			break;
		}
		for (auto &child : op->children) {
			pending.emplace_back(child);
		}
	}
	REQUIRE(found);
	con.Rollback();
	auto result = con.Query("UPDATE base SET s='new' WHERE i=1 RETURNING i,s");
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 1, {"new"}));
	auto old = con.Query("SELECT * FROM audit");
	REQUIRE_NO_FAIL(*old);
	REQUIRE(CHECK_COLUMN(*old, 1, {"old"}));
}

TEST_CASE("CBO preserves mutation row identifiers and MERGE action inputs",
          "[cbo][cbo_plan_selection][cbo_mutation_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE target(id BIGINT PRIMARY KEY, v BIGINT CHECK(v>0)); "
	                          "INSERT INTO target VALUES (40,4),(10,1),(30,3),(20,2); SET debug_enable_cbo=true"));
	auto apply = [&](const string &sql, PhysicalOperatorType expected) {
		CAPTURE(sql);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(fixed.type == expected);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
	};
	apply("UPDATE target SET v=v+100 WHERE id IN (10,30)", PhysicalOperatorType::UPDATE);
	REQUIRE_FAIL(con.Query("UPDATE target SET v=-1 WHERE id=10"));
	apply("DELETE FROM target WHERE v=103", PhysicalOperatorType::DELETE_OPERATOR);
	auto rows = con.Query("SELECT id,v FROM target ORDER BY id");
	REQUIRE_NO_FAIL(*rows);
	REQUIRE(CHECK_COLUMN(*rows, 0, {10, 20, 40}));
	REQUIRE(CHECK_COLUMN(*rows, 1, {101, 2, 4}));
	const string actions =
	    " WHEN MATCHED AND s.v=0 THEN DELETE WHEN MATCHED THEN UPDATE SET v=t.v+s.v "
	    "WHEN NOT MATCHED THEN INSERT VALUES(s.id,s.v) WHEN NOT MATCHED BY SOURCE THEN UPDATE SET v=t.v+1";
	REQUIRE_NO_FAIL(con.Query(
	    "CREATE TABLE mixed(id BIGINT PRIMARY KEY,v BIGINT CHECK(v>0)); INSERT INTO mixed SELECT * FROM target"));
	apply("MERGE INTO mixed t USING (VALUES (10,7),(20,0),(30,8)) s(id,v) ON t.id=s.id" + actions,
	      PhysicalOperatorType::MERGE_INTO);
	apply("MERGE INTO target t USING (VALUES (10::BIGINT,7),(20,0),(30,8)) s(id,v) ON t.id=s.id" + actions,
	      PhysicalOperatorType::MERGE_INTO);
	auto mixed = con.Query("SELECT id,v FROM mixed ORDER BY id");
	REQUIRE_NO_FAIL(*mixed);
	REQUIRE(CHECK_COLUMN(*mixed, 0, {10, 30, 40}));
	REQUIRE(CHECK_COLUMN(*mixed, 1, {108, 8, 5}));
	auto after = con.Query("SELECT id,v FROM target ORDER BY id");
	REQUIRE_NO_FAIL(*after);
	REQUIRE(CHECK_COLUMN(*after, 0, {10, 30, 40}));
	REQUIRE(CHECK_COLUMN(*after, 1, {108, 8, 5}));
}

TEST_CASE("CBO keeps write CTEs outside pre-write scan proofs and sharing",
          "[cbo][cbo_plan_selection][cbo_action_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; CREATE TABLE items AS SELECT 1 AS i"));
	const string sql = "WITH added AS (INSERT INTO items VALUES (100) RETURNING i) "
	                   "SELECT count(*) FROM items WHERE i=100 UNION ALL SELECT count(*) FROM items WHERE i=100";
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan->CTEContainsDML());
		REQUIRE_FALSE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
		REQUIRE_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	}
	con.Commit();
	auto rows = con.Query(sql);
	REQUIRE_NO_FAIL(*rows);
	REQUIRE(CHECK_COLUMN(*rows, 0, {1, 1}));
	auto total = con.Query("SELECT count(*) FROM items");
	REQUIRE_NO_FAIL(*total);
	REQUIRE(CHECK_COLUMN(*total, 0, {2}));
}

TEST_CASE("CBO assigns a selected scalar query only on execution", "[cbo][cbo_plan_selection][cbo_variable_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET VARIABLE chosen=42; "
	                          "CREATE TABLE choices(i INTEGER); INSERT INTO choices VALUES (3),(7),(NULL)"));
	const string sql = "SET VARIABLE chosen = (SELECT max(i) FROM choices)";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(fixed.type == PhysicalOperatorType::SET_VARIABLE);
	REQUIRE(fixed.children.size() == 1);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 1);
	auto check_value = [&](int32_t expected) {
		auto result = con.Query("SELECT getvariable('chosen')");
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {expected}));
	};
	check_value(42);
	REQUIRE_NO_FAIL(prepared->Execute());
	check_value(7);
	REQUIRE_FAIL(con.Query("SET VARIABLE chosen = (SELECT i FROM choices)"));
	check_value(7);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO choices VALUES (11)"));
	REQUIRE_NO_FAIL(prepared->Execute());
	check_value(11);
}

TEST_CASE("CBO preserves physical column order for a selected ANALYZE input",
          "[cbo][cbo_plan_selection][cbo_vacuum_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; "
	                          "CREATE TABLE sample_stats(a INTEGER, b AS (a+1), c VARCHAR, d INTEGER); "
	                          "INSERT INTO sample_stats VALUES (1,'x',4),(2,'y',4),(NULL,NULL,5)"));
	const string sql = "ANALYZE sample_stats(c,a)";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(fixed.type == PhysicalOperatorType::VACUUM);
	REQUIRE(fixed.children.size() == 1);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 1);
	auto &vacuum = fixed.Cast<PhysicalVacuum>();
	REQUIRE(vacuum.column_id_map.size() == 2);
	REQUIRE(vacuum.column_id_map.at(0) == 1);
	REQUIRE(vacuum.column_id_map.at(1) == 0);
	REQUIRE_NO_FAIL(prepared->Execute());
	REQUIRE_NO_FAIL(con.Query("VACUUM ANALYZE sample_stats"));
	REQUIRE_FAIL(con.Query("ANALYZE sample_stats(b)"));
	REQUIRE_FAIL(con.Query("ANALYZE sample_stats(a,a)"));
	REQUIRE_NO_FAIL(con.Query("VACUUM"));
}

TEST_CASE("CBO leaves catalog and session actions under native ownership",
          "[cbo][cbo_plan_selection][cbo_action_root]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; ATTACH ':memory:' AS local_db; "
	                          "CREATE TABLE actions(i INTEGER); CREATE TABLE audit(i INTEGER)"));
	const vector<pair<LogicalOperatorType, string>> actions {
	    {LogicalOperatorType::LOGICAL_CREATE_TABLE, "CREATE TABLE fresh(i INTEGER)"},
	    {LogicalOperatorType::LOGICAL_CREATE_INDEX, "CREATE INDEX ix ON actions(i)"},
	    {LogicalOperatorType::LOGICAL_CREATE_SECRET, "CREATE TEMPORARY SECRET act_secret (TYPE http)"},
	    {LogicalOperatorType::LOGICAL_CREATE_VIEW, "CREATE VIEW vw AS SELECT * FROM actions"},
	    {LogicalOperatorType::LOGICAL_CREATE_SEQUENCE, "CREATE SEQUENCE seq"},
	    {LogicalOperatorType::LOGICAL_CREATE_SCHEMA, "CREATE SCHEMA action_schema"},
	    {LogicalOperatorType::LOGICAL_CREATE_MACRO, "CREATE MACRO inc(x) AS x+1"},
	    {LogicalOperatorType::LOGICAL_CREATE_TYPE, "CREATE TYPE colors AS ENUM ('red','blue')"},
	    {LogicalOperatorType::LOGICAL_CREATE_TRIGGER,
	     "CREATE TRIGGER tr AFTER INSERT ON actions FOR EACH STATEMENT INSERT INTO audit VALUES (1)"},
	    {LogicalOperatorType::LOGICAL_PRAGMA, "PRAGMA disable_profiling"},
	    {LogicalOperatorType::LOGICAL_VACUUM, "VACUUM"},
	    {LogicalOperatorType::LOGICAL_TRANSACTION, "COMMIT"},
	    {LogicalOperatorType::LOGICAL_ALTER, "ALTER TABLE actions ADD COLUMN extra INTEGER"},
	    {LogicalOperatorType::LOGICAL_DROP, "DROP TABLE actions"},
	    {LogicalOperatorType::LOGICAL_LOAD, "LOAD core_functions"},
	    {LogicalOperatorType::LOGICAL_ATTACH, "ATTACH ':memory:' AS action_db"},
	    {LogicalOperatorType::LOGICAL_DETACH, "DETACH local_db"},
	    {LogicalOperatorType::LOGICAL_CONNECT, "CONNECT 'unbound_target'"},
	    {LogicalOperatorType::LOGICAL_DISCONNECT, "DISCONNECT"},
	    {LogicalOperatorType::LOGICAL_EXTERNAL_RESOURCE, "CREATE EXTERNAL RESOURCE 'test:dummy' AS unused"},
	    {LogicalOperatorType::LOGICAL_SET, "SET threads=2"},
	    {LogicalOperatorType::LOGICAL_RESET, "RESET threads"},
	    {LogicalOperatorType::LOGICAL_COPY_DATABASE, "COPY FROM DATABASE memory TO local_db (SCHEMA)"},
	    {LogicalOperatorType::LOGICAL_UPDATE_EXTENSIONS, "UPDATE EXTENSIONS"}};
	con.BeginTransaction();
	auto check = [&](const string &sql, LogicalOperatorType type, bool admitted) {
		CAPTURE(sql);
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE(planner.plan);
		REQUIRE(planner.plan->type == type);
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan) == admitted);
	};
	for (auto &action : actions) {
		check(action.second, action.first, false);
	}
	check("CREATE TABLE fresh AS SELECT * FROM actions", LogicalOperatorType::LOGICAL_CREATE_TABLE, true);
	check("CREATE TYPE colors AS ENUM (SELECT 'red')", LogicalOperatorType::LOGICAL_CREATE_TYPE, true);
	check("SET VARIABLE v = (SELECT count(*) FROM actions)", LogicalOperatorType::LOGICAL_SET, true);
	check("ANALYZE actions", LogicalOperatorType::LOGICAL_VACUUM, true);
	con.Rollback();
}

TEST_CASE("CBO feeds ordered query values to the native enum sink", "[cbo][cbo_plan_selection][cbo_enum_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; CREATE TABLE enum_values(i INTEGER);"
	                          "INSERT INTO enum_values VALUES (3),(12),(NULL),(3),(7)"));
	const string sql = "CREATE TYPE ranked AS ENUM (SELECT i FROM enum_values ORDER BY i DESC)";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(fixed.type == PhysicalOperatorType::CREATE_TYPE);
	REQUIRE(fixed.children.size() == 1);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 1);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	auto labels = con.Query("SELECT unnest(enum_range(NULL::ranked))");
	REQUIRE_NO_FAIL(*labels);
	REQUIRE(CHECK_COLUMN(*labels, 0, {"12", "7", "3"}));
	REQUIRE_FAIL(con.Query("CREATE TYPE retry_enum AS ENUM (SELECT error('bad label') FROM enum_values)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE retry_enum AS ENUM (SELECT 'unused' WHERE false)"));
	auto empty = con.Query("SELECT len(enum_range(NULL::retry_enum))");
	REQUIRE_NO_FAIL(*empty);
	REQUIRE(CHECK_COLUMN(*empty, 0, {0}));
	REQUIRE_FAIL(con.Query("CREATE TYPE bad_enum AS ENUM (SELECT 1,2)"));
	REQUIRE_NO_FAIL(con.Query("CREATE TYPE literal_enum AS ENUM ('b','a')"));
}

TEST_CASE("CBO feeds selected inputs to native table writes", "[cbo][cbo_plan_selection][cbo_write_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; CREATE TABLE target(id BIGINT PRIMARY KEY, v "
	                          "BIGINT DEFAULT 42 CHECK(v>0))"));
	auto execute = [&](const string &sql, PhysicalOperatorType expected, idx_t count) {
		CAPTURE(sql);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(fixed.type == expected);
		REQUIRE(fixed.children.size() == count);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
	};
	execute("INSERT INTO target(id) SELECT i FROM range(5) t(i) WHERE i%2=0 ORDER BY i DESC",
	        PhysicalOperatorType::INSERT, 1);
	execute("INSERT INTO target(v,id) VALUES (9,3)", PhysicalOperatorType::INSERT, 1);
	REQUIRE_NO_FAIL(con.Query("INSERT INTO target(v,id) VALUES (7,2) ON CONFLICT(id) DO UPDATE SET v=excluded.v"));
	REQUIRE_FAIL(con.Query("INSERT INTO target VALUES (7,11),(8,-1)"));
	auto rows = con.Query("SELECT id,v FROM target ORDER BY id");
	REQUIRE_NO_FAIL(*rows);
	REQUIRE(CHECK_COLUMN(*rows, 0, {0, 2, 3, 4}));
	REQUIRE(CHECK_COLUMN(*rows, 1, {42, 7, 9, 42}));
	execute("CREATE TABLE copied AS SELECT id,v FROM target ORDER BY id DESC", PhysicalOperatorType::CREATE_TABLE_AS,
	        1);
	execute("CREATE TABLE IF NOT EXISTS copied AS SELECT error('unused input') AS v FROM range(1)",
	        PhysicalOperatorType::CREATE_TABLE, 0);
	auto copy = con.Query("SELECT * FROM copied");
	REQUIRE_NO_FAIL(*copy);
	REQUIRE(CHECK_COLUMN(*copy, 0, {4, 3, 2, 0}));
	REQUIRE(CHECK_COLUMN(*copy, 1, {42, 9, 7, 42}));
	execute("CREATE OR REPLACE TABLE copied AS SELECT sum(v) AS s FROM target", PhysicalOperatorType::CREATE_TABLE_AS,
	        1);
	auto total = con.Query("SELECT s::BIGINT FROM copied");
	REQUIRE_NO_FAIL(*total);
	REQUIRE(CHECK_COLUMN(*total, 0, {100}));
}

TEST_CASE("CBO preserves foreign key order across database inserts", "[cbo][cbo_plan_selection][cbo_database_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET debug_enable_cbo=true; SET preserve_insertion_order=false; "
	                          "ATTACH ':memory:' AS source; ATTACH ':memory:' AS target; "
	                          "CREATE TABLE source.parent(i INTEGER PRIMARY KEY); "
	                          "CREATE TABLE source.child(j INTEGER REFERENCES source.parent(i)); "
	                          "INSERT INTO source.parent VALUES (7),(11); "
	                          "INSERT INTO source.child VALUES (11),(11),(NULL); "
	                          "COPY FROM DATABASE source TO target (SCHEMA)"));
	const string sql = "COPY FROM DATABASE source TO target (DATA)";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql, 1);
	REQUIRE(fixed.type == PhysicalOperatorType::UNION);
	REQUIRE_FALSE(fixed.Cast<PhysicalUnion>().allow_out_of_order);
	REQUIRE(fixed.children.size() == 2);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 2);
	REQUIRE_NO_FAIL(prepared->Execute());
	auto rows = con.Query("SELECT j FROM target.child ORDER BY j NULLS LAST");
	REQUIRE_NO_FAIL(*rows);
	REQUIRE(CHECK_COLUMN(*rows, 0, {11, 11, Value()}));
	REQUIRE_FAIL(con.Query(sql));
	auto count = con.Query("SELECT count(*) FROM target.child");
	REQUIRE_NO_FAIL(*count);
	REQUIRE(CHECK_COLUMN(*count, 0, {3}));
}

TEST_CASE("CBO keeps one ordered COPY per exported table", "[cbo][cbo_plan_selection][cbo_export_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; SET debug_enable_cbo=true; CREATE TABLE items(i INTEGER); INSERT INTO items VALUES (7),(9)"));
	for (idx_t count : {1, 2}) {
		auto path = TestCreatePath("cbo_export_" + to_string(count));
		TestDeleteDirectory(path);
		if (count == 2) {
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE tags(t VARCHAR); INSERT INTO tags VALUES ('two')"));
		}
		auto sql = "EXPORT DATABASE " + Value(path).ToSQLString() + " (FORMAT CSV)";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql, count == 2 ? optional_idx(1) : optional_idx());
		REQUIRE(fixed.type == PhysicalOperatorType::EXPORT);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::COPY_TO_FILE) == count);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == count);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		DuckDB restored(nullptr);
		Connection target(restored);
		REQUIRE_NO_FAIL(target.Query("SET threads=1; IMPORT DATABASE " + Value(path).ToSQLString()));
		auto items = target.Query("SELECT i FROM items ORDER BY i");
		REQUIRE_NO_FAIL(*items);
		REQUIRE(CHECK_COLUMN(*items, 0, {7, 9}));
		if (count == 2) {
			auto tags = target.Query("SELECT t FROM tags");
			REQUIRE_NO_FAIL(*tags);
			REQUIRE(CHECK_COLUMN(*tags, 0, {"two"}));
		}
		TestDeleteDirectory(path);
	}
}

TEST_CASE("CBO propagates COPY statistics once before enumerating inputs", "[cbo][cbo_copy_out]") {
	struct WriterData : public FunctionData {
		idx_t calls = 0;
		bool ordered = false;

		unique_ptr<FunctionData> Copy() const override {
			return make_uniq<WriterData>(*this);
		}

		bool Equals(const FunctionData &other) const override {
			return this == &other;
		}
	};
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	const bool anti = GENERATE(false, true);
	if (anti) {
		REQUIRE_NO_FAIL(
		    con.Query("SET threads=1; CREATE TABLE probe AS SELECT i AS id, i AS k FROM range(100000) t(i); "
		              "CREATE TABLE lookup AS SELECT i AS id FROM range(1050000) t(i)"));
	}
	for (auto disabled : {false, true}) {
		if (disabled) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
		}
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(anti ? "COPY (SELECT count(*) FROM probe ANTI JOIN lookup ON probe.k=lookup.id "
			                         "WHERE probe.id BETWEEN 10 AND 15) TO 'writer_stats.csv' (FORMAT CSV)"
			                       : "COPY (SELECT NULL::INTEGER AS a, 42 AS b) TO 'writer_stats.csv' (FORMAT CSV)");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			auto &copy = planner.plan->Cast<LogicalCopyToFile>();
			copy.bind_data = make_uniq<WriterData>();
			auto original = copy.bind_data;
			copy.function.copy_to_propagate_statistics = [](CopyToPropagateStatsInput &input) {
				auto &data = input.bind_data.write().Cast<WriterData>();
				data.calls++;
				auto &stats = input.column_stats;
				data.ordered =
				    stats.size() == 2 && stats[0] && stats[0]->CanHaveNull() && stats[1] && !stats[1]->CanHaveNull();
			};
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto selected = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan));
			auto &writer = NativeBinding(*selected.root).local_operator->Cast<LogicalCopyToFile>();
			auto &data = writer.bind_data.read().Cast<WriterData>();
			REQUIRE(data.calls == (disabled ? 0 : 1));
			if (anti) {
				bool filtered_build = false;
				VisitSelectedFixture(*selected.root, [&](cbo::PhysicalExpression &node) {
					if (NativeBinding(node).implementation == NativePhysicalImplementation::HASH_JOIN) {
						REQUIRE(node.children.size() == 2);
						filtered_build = node.children[1]->estimated_cardinality < 100000;
					}
				});
				REQUIRE(filtered_build);
			} else {
				REQUIRE(data.ordered == !disabled);
			}
			REQUIRE(original.read().Cast<WriterData>().calls == 0);
		}
		con.Commit();
	}
}

TEST_CASE("CBO extraction preserves the trial decision of a priced child selection",
          "[cbo][cbo_operator_pricing][cbo_trial_selection]") {
	using Experiment = selfevol::FilterExperiment;
	using Target = Experiment::Target;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE l AS SELECT i::INT k FROM range(64) t(i);"
	                          "CREATE TABLE r AS FROM l"));
	auto &context = *con.context;
	auto check = [&](Target target, const string &sql, bool eligible = true, bool unknown = false) {
		for (double setup : {-1.0, 31.0, 32.0, 33.0}) {
			CAPTURE(sql, setup, unknown);
			con.BeginTransaction();
			if (setup >= 0) {
				Experiment::EnableOperatorPricing(context, target, {1, 1, 0.5, setup});
			}
			Parser parser(context);
			parser.ParseQuery(sql);
			Planner planner(context);
			planner.CreatePlan(std::move(parser.statements[0]));
			if (unknown) {
				auto &get = planner.plan->children.at(0)->Cast<LogicalGet>();
				get.function.statistics = nullptr;
				get.function.statistics_extended = nullptr;
				get.function.cardinality = [](ClientContext &, const FunctionData *) {
					return make_uniq<NodeStatistics>();
				};
			}
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(context, 100000);
			NativeStatisticsProvider statistics(context, memo, budget);
			PhysicalSearchSession provider(context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			if (unknown) {
				REQUIRE_FALSE(result.best->children.at(0)->statistics->rows.IsValid());
			}
			auto count = [&](NativeSelectionPurpose purpose = NativeSelectionPurpose::EXECUTION) {
				auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget,
				                                                     *planner.binder, purpose);
				idx_t registrations = 0;
				VisitSelectedFixture(*tree, [&](cbo::PhysicalExpression &node) {
					registrations += bool(NativeBinding(node).registration);
				});
				return registrations;
			};
			const bool cheaper = eligible && !unknown && setup == 31;
			CHECK(count(NativeSelectionPurpose::LOGICAL_INSPECTION) == 0);
			CHECK(count() == idx_t(cheaper));
			Experiment::DisableOperatorPricing(context);
			if (!cheaper) {
				Experiment::EnableOperatorPricing(context, target, {1, 1, 0.5, 0});
			}
			CHECK(count() == idx_t(cheaper));
			Experiment::DisableOperatorPricing(context);
			con.Rollback();
		}
	};
	check(Target::JOIN, "SELECT l.k FROM l JOIN r ON l.k=r.k");
	check(Target::PROJECTION, "SELECT k+1 FROM l");
	check(Target::SUMMARY, "SELECT sum(k) FROM l");
	check(Target::JOIN, "SELECT l.k FROM l JOIN r ON l.k IS NOT DISTINCT FROM r.k", false);
	check(Target::PROJECTION, "SELECT k FROM l", false);
	check(Target::PROJECTION, "SELECT i+1 FROM range(64) t(i)", true, true);
}

TEST_CASE("CBO freezes optional operator pricing before sealing a selected join",
          "[cbo][cbo_operator_pricing][cbo_selection_integrity]") {
	using Experiment = selfevol::FilterExperiment;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true;"
	                          "CREATE TABLE l AS SELECT i::INT k FROM range(50000) t(i);"
	                          "CREATE TABLE r AS FROM l LIMIT 5000"));
	auto &context = *con.context;
	for (double rate : {0.0, 2.0, 0.1}) {
		con.BeginTransaction();
		auto enable = [&](double price) {
			Experiment::EnableOperatorPricing(context, Experiment::Target::JOIN, {1, 1, price, 0});
		};
		if (rate) {
			enable(rate);
		}
		Parser parser(context);
		parser.ParseQuery("SELECT l.k FROM l JOIN r ON l.k=r.k");
		Planner planner(context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, context);
		auto selected = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan));
		idx_t joins = 0;
		VisitSelectedFixture(*selected.root, [&](cbo::PhysicalExpression &node) {
			auto &binding = NativeBinding(node);
			if (binding.implementation == NativePhysicalImplementation::HASH_JOIN) {
				joins++;
				REQUIRE(bool(binding.registration) == (rate == 0.1));
			}
		});
		REQUIRE(joins == 1);
		Experiment::DisableOperatorPricing(context);
		enable(0.1);
		auto sealed = NativePlanSelection::Seal(context, std::move(selected));
		if (rate == 0.1) {
			REQUIRE_THROWS_WITH(CBOPlanTranslator::Translate(context, std::move(sealed)),
			                    Catch::Contains("Selected operator pricing state changed"));
		} else {
			Experiment::DisableOperatorPricing(context);
			REQUIRE(CBOPlanTranslator::Translate(context, std::move(sealed)));
		}
		Experiment::DisableOperatorPricing(context);
		con.Rollback();
	}
}

TEST_CASE("CBO fixes the COPY mode at seal and never calls the writer during translation",
          "[cbo][cbo_copy_out][cbo_copy_seal]") {
	static thread_local idx_t decisions = 0;
	decisions = 0;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true"));
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery("COPY (SELECT i FROM range(4) t(i) ORDER BY i) TO 'cbo_mode_probe.csv' (FORMAT CSV)");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &copy = planner.plan->Cast<LogicalCopyToFile>();
		copy.function.execution_mode = [](bool preserve, bool batch) {
			if (!preserve || batch || decisions++) {
				throw InternalException("Unexpected COPY policy evaluation");
			}
			return CopyFunctionExecutionMode::REGULAR_COPY_TO_FILE;
		};
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		auto selected = optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan));
		REQUIRE(decisions == 0);
		auto sealed = NativePlanSelection::Seal(*con.context, std::move(selected));
		REQUIRE(decisions == 1);
		auto result = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
		REQUIRE(result->Root().type == PhysicalOperatorType::COPY_TO_FILE);
		REQUIRE(decisions == 1);
	}
	con.Rollback();
}

TEST_CASE("CBO builds a single COPY sink over the selected input", "[cbo][cbo_plan_selection][cbo_copy_out]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true"));
	auto path = TestCreatePath("cbo_selected_copy.csv");
	TestDeleteFile(path);
	auto file = Value(path).ToSQLString();
	auto sql =
	    "COPY (SELECT i, i*2 AS n FROM range(8) t(i) WHERE i%2=1 ORDER BY i DESC) TO " + file + " (FORMAT CSV, HEADER)";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(fixed.type == PhysicalOperatorType::COPY_TO_FILE);
	REQUIRE(fixed.children.size() == 1);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {4}));
	auto data = con.Query("SELECT * FROM read_csv(" + file + ", header=true)");
	REQUIRE_NO_FAIL(*data);
	REQUIRE(CHECK_COLUMN(*data, 0, {7, 5, 3, 1}));
	REQUIRE(CHECK_COLUMN(*data, 1, {14, 10, 6, 2}));
	TestDeleteFile(path);
}

TEST_CASE("CBO keeps COPY writer ordering over the selected input", "[cbo][cbo_plan_selection][cbo_copy_out]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET debug_enable_cbo=true"));
	auto path = TestCreatePath("cbo_writer_order.csv");
	TestDeleteDirectory(path);
	auto file = Value(path).ToSQLString();
	auto sql = "COPY (SELECT i, CASE WHEN i=4 THEN NULL ELSE i%2 END AS k FROM range(7) t(i) WHERE i>0) TO " + file +
	           " (FORMAT CSV, HEADER, ORDER_BY (k DESC NULLS FIRST, i DESC))";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(fixed.type == PhysicalOperatorType::COPY_TO_FILE);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {6}));
	auto data = con.Query("SELECT i FROM read_csv(" + file + ", header=true)");
	REQUIRE_NO_FAIL(*data);
	REQUIRE(CHECK_COLUMN(*data, 0, {4, 5, 3, 1, 6, 2}));
	TestDeleteDirectory(path);
}

TEST_CASE("CBO binds COPY paths in partition key order", "[cbo][cbo_plan_selection][cbo_copy_out]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET debug_enable_cbo=true"));
	auto path = TestCreatePath("cbo_partition_paths");
	TestDeleteDirectory(path);
	auto sql = "COPY (SELECT i, i%2 AS k, CASE WHEN i<3 THEN 'a' END AS region FROM range(5) t(i) WHERE i>0) TO " +
	           Value(path).ToSQLString() +
	           " (FORMAT CSV, HEADER, PARTITION_BY (region,k), "
	           "PARTITION_PATH coalesce(region,'missing') || '_' || k::VARCHAR)";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(fixed.type == PhysicalOperatorType::COPY_TO_FILE);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {4}));
	auto data = con.Query("SELECT i,parse_filename(parse_dirpath(filename)) FROM read_csv(" +
	                      Value(path + "/*/*.csv").ToSQLString() + ", header=true, filename=true) ORDER BY i");
	REQUIRE_NO_FAIL(*data);
	REQUIRE(CHECK_COLUMN(*data, 0, {1, 2, 3, 4}));
	REQUIRE(CHECK_COLUMN(*data, 1, {"a_1", "a_0", "missing_1", "missing_0"}));
	TestDeleteDirectory(path);
}

TEST_CASE("CBO preserves partition slots and multi-file COPY options", "[cbo][cbo_plan_selection][cbo_copy_out]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET debug_enable_cbo=true"));
	auto run = [&](const string &name, const string &options, const string &pattern) {
		CAPTURE(options);
		auto path = TestCreatePath("cbo_selected_copy_" + name);
		TestDeleteDirectory(path);
		auto sql = "COPY (SELECT i*2 AS n, i%2 AS k FROM range(8) t(i) WHERE i>=4) TO " + Value(path).ToSQLString() +
		           " (FORMAT CSV, HEADER, " + options + ")";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(fixed.type == PhysicalOperatorType::COPY_TO_FILE);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {4}));
		auto data = con.Query("SELECT n,k FROM read_csv(" + Value(path + pattern).ToSQLString() +
		                      ", header=true, hive_partitioning=true) ORDER BY n");
		REQUIRE_NO_FAIL(*data);
		REQUIRE(CHECK_COLUMN(*data, 0, {8, 10, 12, 14}));
		REQUIRE(CHECK_COLUMN(*data, 1, {0, 1, 0, 1}));
		TestDeleteDirectory(path);
	};
	run("hive", "PARTITION_BY(k)", "/k=*/*.csv");
	run("thread", "PER_THREAD_OUTPUT", "/*.csv");
	run("rotate", "FILE_SIZE_BYTES 1", "/*.csv");
}

TEST_CASE("CBO fetches repeated window payloads only after selecting row ids", "[cbo][cbo_window_prune]") {
	const auto disable_common = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE ranked AS SELECT i, i%3 AS g, i::VARCHAR AS v FROM range(10000) t(i)"));
	if (disable_common) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_aggregate'"));
	}
	const string sql = "SELECT g,i,v,v AS v2 FROM ranked QUALIFY "
	                   "row_number() OVER (PARTITION BY g ORDER BY i DESC)=1 ORDER BY g";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &root = InstallFixedQuery(con, *prepared, sql, 300000);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == 2);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::WINDOW) == 0);
	idx_t groups = 0, payload_scans = 0;
	vector<const_reference<PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == PhysicalOperatorType::PERFECT_HASH_GROUP_BY || op.type == PhysicalOperatorType::HASH_GROUP_BY) {
			groups++;
			CHECK(op.types.size() == 2);
			REQUIRE(op.children.size() == 1);
			for (auto &type : op.children[0].get().types) {
				CHECK(type.id() != LogicalTypeId::VARCHAR);
			}
		}
		if (op.type == PhysicalOperatorType::TABLE_SCAN) {
			for (auto &type : op.types) {
				payload_scans += type.id() == LogicalTypeId::VARCHAR;
			}
		}
		for (auto &child : op.GetChildren()) {
			pending.push_back(child);
		}
	}
	CHECK(groups == 1);
	CHECK(payload_scans == 1);
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(CHECK_COLUMN(*result, 0, {0, 1, 2}));
		CHECK(CHECK_COLUMN(*result, 1, {9999, 9997, 9998}));
		CHECK(CHECK_COLUMN(*result, 2, {"9999", "9997", "9998"}));
		CHECK(CHECK_COLUMN(*result, 3, {"9999", "9997", "9998"}));
	}
}

TEST_CASE("CBO prunes window input columns released by filter statistics", "[cbo][cbo_window_prune]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE ranked AS SELECT i+10 AS guard, i AS k FROM range(5) t(i)"));
	const string sql = "SELECT k FROM ranked WHERE guard>0 QUALIFY row_number() OVER (ORDER BY k) BETWEEN 2 AND 3 "
	                   "ORDER BY k";
	auto check = [&](const string &disabled, idx_t columns) {
		CAPTURE(disabled);
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		reference<PhysicalOperator> input = InstallFixedQuery(con, *prepared, sql);
		while (input.get().type != PhysicalOperatorType::TABLE_SCAN) {
			REQUIRE(input.get().children.size() == 1);
			input = input.get().children[0].get();
		}
		auto &scan = input.get().Cast<PhysicalTableScan>();
		CHECK(scan.column_ids.size() == columns);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {1, 2}));
	};
	check("", 1);
	check("column_lifetime", 1);
	check("unused_columns", 2);
	check("statistics_propagation", 2);
}

TEST_CASE("CBO restricts materialized inputs only when every reader is filtered",
          "[cbo][cbo_plan_selection][cbo_restricted_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE data_cte AS SELECT i FROM range(10000) t(i);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &body, bool restricted, idx_t rows) {
		const string sql = "WITH q(k) AS MATERIALIZED (SELECT i FROM data_cte) " + body;
		CAPTURE(sql, restricted);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(root.type == PhysicalOperatorType::CTE);
		REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == 1);
		reference<PhysicalOperator> input = root.children[0].get();
		bool filtered = false;
		while (input.get().type != PhysicalOperatorType::TABLE_SCAN) {
			filtered |= input.get().type == PhysicalOperatorType::FILTER;
			REQUIRE(input.get().children.size() == 1);
			input = input.get().children[0].get();
		}
		auto &scan = input.get().Cast<PhysicalTableScan>();
		filtered |= scan.table_filters && scan.table_filters->ColumnFilterCount();
		CHECK(filtered == restricted);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->RowCount() == rows);
	};
	const string first = "SELECT k FROM q WHERE k=4";
	check(first, true, 1);
	check(first + " UNION ALL SELECT k FROM q WHERE k=9", true, 2);
	check(first + " UNION ALL SELECT k FROM q", false, 10001);
	REQUIRE_NO_FAIL(con.Query("CREATE SEQUENCE calls"));
	check("SELECT k FROM q WHERE nextval('calls') <= 3", false, 3);
	auto calls = con.Query("SELECT currval('calls')");
	REQUIRE_NO_FAIL(*calls);
	REQUIRE(CHECK_COLUMN(*calls, 0, {10000}));
	check("SELECT k FROM q WHERE __internal_barrier(k=4)", false, 1);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='cte_filter_pusher'"));
	check(first, false, 1);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	check(first, false, 1);
}

TEST_CASE("CBO competes single reference CTEs without duplicating the producer",
          "[cbo][cbo_plan_selection][cbo_single_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE src_cte(i INTEGER); INSERT INTO src_cte VALUES (1),(2);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &sql, idx_t consumers, int64_t expected) {
		CAPTURE(sql);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::CTE_SCAN) == consumers);
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == 1);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {expected}));
	};
	const string filtered = "WITH q(k,v) AS (SELECT i,i+7 FROM src_cte) SELECT v::BIGINT FROM q WHERE k=2";
	check(filtered, 0, 9);
	check("WITH q AS (SELECT sum(i) s FROM src_cte) SELECT s::BIGINT FROM q", 0, 3);
	check("WITH q AS MATERIALIZED (SELECT i FROM src_cte) SELECT i::BIGINT FROM q WHERE i=2", 1, 2);
	check("WITH q AS (SELECT i FROM src_cte) SELECT count(*) FROM q a JOIN q b ON a.i=b.i", 2, 2);
	check("WITH q AS (SELECT random() r FROM src_cte) SELECT count(r) FROM q", 1, 2);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='cte_inlining'"));
	check(filtered, 1, 9);
}

TEST_CASE("CBO inlines proven empty CTE inputs with consumer bindings", "[cbo][cbo_plan_selection][cbo_empty_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE data_cte(i INTEGER); INSERT INTO data_cte VALUES (1);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &definition, idx_t consumers, idx_t rows) {
		const string sql = "WITH q(k) AS " + definition + " SELECT a.k FROM q a JOIN q b ON a.k=b.k";
		CAPTURE(sql, consumers);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::CTE_SCAN) == consumers);
		if (!consumers) {
			CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::EMPTY_RESULT) == 2);
		}
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->RowCount() == rows);
	};
	const string empty = "(SELECT i FROM data_cte WHERE NULL LIMIT 61)";
	const string single = "WITH q(k) AS " + empty + " SELECT k FROM q";
	auto prepared = con.Prepare(single);
	REQUIRE_FALSE(prepared->HasError());
	auto &root = InstallFixedQuery(con, *prepared, single);
	CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::CTE_SCAN) == 0);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	CHECK(result->RowCount() == 0);
	check(empty, 0, 0);
	check("MATERIALIZED " + empty, 2, 0);
	check("(SELECT count(*) FROM data_cte WHERE NULL)", 2, 1);
	check("(SELECT i FROM data_cte LIMIT 61)", 2, 1);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='cte_inlining'"));
	check(empty, 2, 0);
}

static void VisitLogicalCandidates(Connection &con, const string &sql,
                                   const std::function<void(const Memo &, GroupExpressionId)> &visit) {
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		auto selection = optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &, const CostContext &) {
			    for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
				    GroupExpressionId id(i);
				    if (!memo.IsLogicalExpression(id)) {
					    continue;
				    }
				    visit(memo, id);
			    }
		    });
		REQUIRE(selection.root);
	}
	con.Commit();
}

TEST_CASE("CBO preaggregates large repeated joins before counting", "[cbo][cbo_large_multiplicity]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE dim AS SELECT k, k AS g FROM range(2) t(k);"
	                          "CREATE TABLE a AS SELECT i%2 AS k FROM range(140000) t(i);"
	                          "CREATE TABLE b AS SELECT i%2 AS k FROM range(140000) t(i)"));
	const string sql = "SELECT g,count(*) FROM a JOIN dim USING(k) JOIN b USING(k) GROUP BY g ORDER BY g";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql, 300000);
	const auto groups = SelectedPhysicalCount(fixed, PhysicalOperatorType::HASH_GROUP_BY) +
	                    SelectedPhysicalCount(fixed, PhysicalOperatorType::PERFECT_HASH_GROUP_BY);
	REQUIRE(groups >= 3);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {0, 1}));
	REQUIRE(CHECK_COLUMN(*result, 1, {Value::BIGINT(4900000000LL), Value::BIGINT(4900000000LL)}));
}

TEST_CASE("CBO prices safe partial aggregates and preserves throwing arguments above the join",
          "[cbo][cbo_partial_aggregate_pricing]") {
	const auto scenario = GENERATE(0, 1, 2, 3);
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	string sql;
	if (scenario == 0 || scenario == 3) {
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE f AS SELECT i%1200 k,i%5 subgrp,"
		              "CASE WHEN i%37=0 THEN NULL ELSE (i*17)%1000-500 END v,"
		              "CASE WHEN i%29=0 THEN NULL ELSE (i*13)%200 END w FROM range(240000) t(i);"
		              "CREATE TABLE d AS SELECT i k,i%7 d1,i%11 d2,i%13 d3,i%17 d4,'base_'||(i%19)::VARCHAR AS label "
		              "FROM range(1200) t(i) UNION ALL SELECT i,i%7,i%11,i%13,i%17,'dup_'||(i%19)::VARCHAR "
		              "FROM range(0,1200,9) t(i) UNION ALL SELECT NULL,99,99,99,99,'null_key'; ANALYZE"));
		const string keys = scenario == 0 ? "d1,d2,d3,d4,subgrp" : "d1,d2,d3,d4";
		sql = "SELECT " + keys + ",sum(v),count(v),min(v),max(v),avg(w)::DOUBLE FROM f JOIN d USING(k) GROUP BY " +
		      (scenario == 0 ? keys : "ROLLUP(" + keys + ")");
	} else {
		REQUIRE_NO_FAIL(
		    con.Query("CREATE TABLE d AS SELECT i id,i%5 a,i%3 b FROM range(100) t(i) WHERE i<>50;"
		              "CREATE TABLE f AS SELECT i%100 id,CASE WHEN i%100=50 THEN 'oops' ELSE (i%7)::VARCHAR END v "
		              "FROM range(10000) t(i)"));
		const string cast = scenario == 1 ? "TRY_CAST" : "CAST";
		sql = "SELECT a,b,sum(" + cast + "(v AS INTEGER)) FROM f JOIN d ON f.id=d.id GROUP BY a,b";
	}
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = false;
		options.optional_work_limit = 300000;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		auto selection = optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &engine, const CostContext &) {
			    idx_t combined = 0;
			    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
				    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
					    if (!record->IsExecutable() || record->enforcer) {
						    continue;
					    }
					    auto &op = memo.GetOperatorSnapshot(record->expression).GetOperator();
					    if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
						    continue;
					    }
					    idx_t states = 0;
					    for (auto &expr : op.expressions) {
						    states += expr->Cast<BoundAggregateExpression>().Function().GetName() == "combine_aggr";
					    }
					    if (scenario != 3 || op.Cast<LogicalAggregate>().grouping_sets.size() == 5) {
						    combined = MaxValue(combined, states);
					    }
				    }
			    }
			    CHECK(combined == (scenario == 0 || scenario == 3 ? 5 : scenario == 1 ? 1 : 0));
		    });
		REQUIRE(selection.root);
	}
	con.Commit();
}

TEST_CASE("CBO combines both join inputs with the opposite group multiplicity", "[cbo][cbo_double_eager]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET debug_enable_cbo=true; SET threads=1;"
	              "CREATE TABLE l(k INTEGER, v INTEGER); INSERT INTO l VALUES (1,3),(1,5),(2,NULL),(NULL,1);"
	              "CREATE TABLE r(k INTEGER, w INTEGER); INSERT INTO r VALUES (1,2),(1,NULL),(1,7),(2,4),(3,6)"));
	auto has_repeated_state = [&](const string &sql) {
		bool found = false;
		VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				return;
			}
			for (auto &expr : op.expressions) {
				auto &aggregate = expr->Cast<BoundAggregateExpression>();
				found |= aggregate.Function().GetName() == "combine_aggr" && aggregate.GetChildren().size() == 2;
			}
		});
		return found;
	};
	const string sql =
	    "SELECT l.k, count(*), sum(v), sum(w), count(w) FROM l JOIN r ON l.k=r.k GROUP BY l.k ORDER BY l.k";
	CHECK(has_repeated_state(sql));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {1, 2}));
		REQUIRE(CHECK_COLUMN(*result, 1, {6, 1}));
		REQUIRE(CHECK_COLUMN(*result, 2, {24, Value()}));
		REQUIRE(CHECK_COLUMN(*result, 3, {18, 4}));
		REQUIRE(CHECK_COLUMN(*result, 4, {4, 1}));
	}
	for (auto expr : {"count(DISTINCT v)", "sum(v) FILTER (WHERE v>0)", "sum(v+w)", "sum(v::HUGEINT)"}) {
		CAPTURE(expr);
		CHECK_FALSE(has_repeated_state(string("SELECT l.k,") + expr + " FROM l JOIN r ON l.k=r.k GROUP BY l.k"));
	}
	CHECK_FALSE(has_repeated_state("SELECT l.k,sum(v),sum(w) FROM l LEFT JOIN r ON l.k=r.k GROUP BY l.k"));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	CHECK_FALSE(has_repeated_state(sql));
}

TEST_CASE("CBO explores count on the null-supplying side of an outer join", "[cbo][cbo_outer_count]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET threads=1;"
	                          "CREATE TABLE owners(k INTEGER); INSERT INTO owners VALUES (1),(1),(2),(3),(NULL);"
	                          "CREATE TABLE events(k INTEGER, v INTEGER);"
	                          "INSERT INTO events VALUES (1,5),(1,NULL),(2,NULL),(NULL,7),(4,8)"));
	auto has_count_pushdown = [&](const string &sql) {
		bool found = false;
		VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				return;
			}
			for (auto &expr : op.expressions) {
				auto &aggregate = expr->Cast<BoundAggregateExpression>();
				auto &args = aggregate.GetChildren();
				found |= aggregate.Function().GetName() == "sum" && args.size() == 1 &&
				         args[0]->GetExpressionType() == ExpressionType::OPERATOR_COALESCE;
			}
		});
		return found;
	};
	for (auto join : {"owners o LEFT JOIN events e", "events e RIGHT JOIN owners o"}) {
		const string input = string(" FROM ") + join + " ON o.k=e.k GROUP BY o.k ORDER BY o.k NULLS LAST";
		for (bool star : {false, true}) {
			const auto sql = string("SELECT o.k, ") + (star ? "count(*)" : "count(e.v)") + input;
			CAPTURE(sql);
			CHECK(has_count_pushdown(sql));
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				REQUIRE(CHECK_COLUMN(*result, 0, {1, 2, 3, Value()}));
				REQUIRE(CHECK_COLUMN(*result, 1, {star ? 4 : 2, star ? 1 : 0, star ? 1 : 0, star ? 1 : 0}));
			}
		}
		for (auto expr : {"count(DISTINCT e.v)", "count(e.v) FILTER (WHERE e.v>0)", "count(o.k)", "sum(e.v)"}) {
			CHECK_FALSE(has_count_pushdown(string("SELECT o.k, ") + expr + input));
		}
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='partial_aggregate_pushdown'"));
	CHECK_FALSE(has_count_pushdown("SELECT o.k,count(*) FROM owners o LEFT JOIN events e ON o.k=e.k GROUP BY o.k"));
}

static unordered_set<JoinType> ComparisonJoinCandidates(Connection &con, const string &sql) {
	unordered_set<JoinType> joins;
	VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
		auto &op = memo.GetOperatorSnapshot(id).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			joins.insert(op.Cast<LogicalComparisonJoin>().join_type);
		}
	});
	return joins;
}

TEST_CASE("CBO shares case conversion across adjacent filter consumers", "[cbo][cbo_filter_reuse]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE strings AS SELECT CASE WHEN i%11=0 THEN NULL ELSE repeat('AbCd',256)"
	                          "||lpad(i::VARCHAR,10,'0') END AS s FROM range(32768) t(i)"));
	auto check = [&](const string &output, const string &predicate, bool expected) {
		CAPTURE(output, predicate);
		const string sql = "SELECT " + output + " FROM strings WHERE " + predicate;
		bool shared = false;
		VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
			const auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type != LogicalOperatorType::LOGICAL_FILTER) {
				return;
			}
			auto child = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(id).front());
			const auto &input = memo.GetOperatorSnapshot(child).GetOperator();
			shared |= input.type == LogicalOperatorType::LOGICAL_PROJECTION && input.expressions.size() == 1 &&
			          input.expressions.front()->GetExpressionClass() == ExpressionClass::BOUND_FUNCTION;
		});
		CHECK(shared == expected);
	};
	const string predicate = "right(lower(s),1) < '9'";
	check("length(lower(s))", predicate, true);
	check("length(reverse(reverse(reverse(lower(s)))))", predicate, true);
	check("concat('a','b',lower(s),'c','d')", predicate, true);
	check("length(lower(s))", "right(reverse(reverse(reverse(lower(s)))),1) < '9'", true);
	check("concat('a','b',lower(s),'c',s)", predicate, false);
	check("sum(length(lower(s)))", predicate, true);
	check("length(upper(s))", predicate, false);
	check("sum(length(lower(s))) FILTER (WHERE s IS NOT NULL)", predicate, false);
	check("length(lower(s))", "try(cast(lower(s) AS INTEGER)) > 1", false);
	check("length(lower(s))", "right(lower(s),1) < random()::VARCHAR", false);
	for (auto limit : {9, 1, 0}) {
		auto sql = "SELECT coalesce(sum(length(lower(s)))::BIGINT,0) FROM strings WHERE right(lower(s),1) < '" +
		           to_string(limit) + "'";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::FILTER) == 1);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(1034 * (limit == 9 ? 26810 : limit == 1 ? 2979 : 0))}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='common_subexpressions'"));
	check("length(lower(s))", predicate, false);
	check("sum(length(lower(s)))", predicate, false);
}

TEST_CASE("CBO combines required matches with other CTE consumers",
          "[cbo][cbo_plan_selection][cbo_match_restriction]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000; "
	                          "SET disabled_optimizers='deliminator'; CREATE TABLE fact(k INTEGER,v INTEGER); "
	                          "INSERT INTO fact VALUES (1,10),(1,11),(2,20),(3,30),(3,31),(4,40),(5,50),"
	                          "(NULL,60),(NULL,61),(-1,70),(9,90); CREATE TABLE dim(k INTEGER,c INTEGER); "
	                          "INSERT INTO dim VALUES (1,1),(2,2),(3,3),(3,4),(4,6),(5,7),(NULL,8),(7,9)"));
	const string prefix = "WITH c AS MATERIALIZED (SELECT * FROM fact) SELECT * FROM c WHERE ";
	const string match = "k IN (SELECT k FROM dim WHERE k>2)";
	const string other = " UNION ALL SELECT * FROM c WHERE v>60";
	auto check = [&](const string &body, bool restricted) {
		CAPTURE(body);
		bool found = false;
		VisitLogicalCandidates(con, prefix + body, [&](const Memo &memo, GroupExpressionId id) {
			if (memo.GetOperatorSnapshot(id).GetOperator().type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE ||
			    !memo.GetExpressionOrigin(id)) {
				return;
			}
			auto producer = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(id).front());
			const auto &filter = memo.GetOperatorSnapshot(producer).GetOperator();
			REQUIRE(filter.type == LogicalOperatorType::LOGICAL_FILTER);
			REQUIRE(filter.expressions.size() == 1);
			CHECK(filter.expressions.front()->GetExpressionType() == ExpressionType::CONJUNCTION_OR);
			found = true;
		});
		CHECK(found == restricted);
	};
	check(match + other, true);
	check(match + " UNION ALL SELECT * FROM c", false);
	check("NOT (" + match + ")" + other, false);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='cte_filter_pusher,deliminator'"));
	check(match + other, false);
}

TEST_CASE("CBO restricts a staged DISTINCT producer once when all branches filter their inputs",
          "[cbo][cbo_plan_selection][cbo_staged_restriction]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t(i INTEGER,j INTEGER); INSERT INTO t VALUES "
	                          "(1,3),(2,3),(1,4),(2,5),(NULL,5),(3,NULL);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "SELECT count(DISTINCT i) FILTER (WHERE j=3), count(DISTINCT j) FILTER (WHERE j=5) FROM t";
	auto check = [&](const string &query, bool restricted, int64_t expected_j) {
		CAPTURE(query, restricted);
		auto prepared = con.Prepare(query);
		REQUIRE_FALSE(prepared->HasError());
		auto &statement = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		unordered_set<idx_t> staged;
		unordered_set<idx_t> filtered;
		VisitLogicalCandidates(con, query, [&](const Memo &memo, GroupExpressionId id) {
			if (memo.GetOperatorSnapshot(id).GetOperator().type != LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				return;
			}
			auto origin = memo.GetExpressionOrigin(id);
			REQUIRE(origin);
			auto source = memo.GetOperatorSnapshot(origin->source).GetOperator().type;
			if (source == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				staged.insert(id.index);
				return;
			}
			REQUIRE(source == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
			auto producer = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(id).front());
			CHECK(memo.GetOperatorSnapshot(producer).GetOperator().type == LogicalOperatorType::LOGICAL_FILTER);
			CHECK(filtered.insert(origin->source.index).second);
			// Replay the restricted candidate even when the original aggregate wins on small inputs.
			auto binder = Binder::CreateBinder(*con.context);
			SearchBudget budget(*con.context, 300000);
			auto plan = memo.ExtractLogicalPlan(id, *binder, budget);
			CostBasedOptimizerOptions options;
			options.optional_work_limit = 0;
			CostBasedOptimizer optimizer(*binder, *con.context, options);
			statement.physical_plan = optimizer.Optimize(std::move(plan));
			REQUIRE(optimizer.GetInfo().had_incumbent);
			REQUIRE(SelectedPhysicalCount(statement.physical_plan->Root(), PhysicalOperatorType::CTE) == 1);
		});
		REQUIRE_FALSE(staged.empty());
		if (restricted) {
			CHECK(filtered == staged);
		} else {
			CHECK(filtered.empty());
			InstallFixedQuery(con, *prepared, query);
		}
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {2}));
		REQUIRE(CHECK_COLUMN(*result, 1, {Value::BIGINT(expected_j)}));
	};
	check(sql, true, 1);
	check("SELECT count(DISTINCT i) FILTER (WHERE j=3),count(DISTINCT j) FROM t", false, 3);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='cte_filter_pusher'"));
	check(sql, false, 1);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	check(sql, false, 1);
}

TEST_CASE("CBO pushes safe limits across projections and freezes scan ordering with the offset",
          "[cbo][cbo_plan_selection][cbo_limit_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE t AS SELECT i FROM range(4097) r(i); CREATE SEQUENCE s"));
	auto pushed = [&](const string &sql) {
		bool found = false;
		VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
			if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_LIMIT) {
				auto child = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(id).front());
				found |= memo.GetOperatorSnapshot(child).GetOperator().type == LogicalOperatorType::LOGICAL_GET;
			}
		});
		return found;
	};
	const string sql = "SELECT i FROM t LIMIT 3 OFFSET 2";
	const string ordered = "SELECT i FROM t ORDER BY i DESC LIMIT 2 OFFSET 2048";
	auto ordered_scan = [&]() {
		bool found = false;
		VisitLogicalCandidates(con, ordered, [&](const Memo &memo, GroupExpressionId id) {
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_GET) {
				found |= op.Cast<LogicalGet>().row_group_order_options != nullptr;
			}
		});
		return found;
	};
	CHECK(pushed(sql));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE integers(i INTEGER, j INTEGER); "
	                          "INSERT INTO integers VALUES (1,1),(2,2),(3,3),(4,4)"));
	CHECK(pushed("SELECT i FROM integers LIMIT 4"));
	CHECK_FALSE(pushed("SELECT i::TINYINT FROM t LIMIT 1 OFFSET 1"));
	CHECK_FALSE(pushed("SELECT nextval('s') FROM t LIMIT 1 OFFSET 1"));
	CHECK_FALSE(pushed("SELECT i FROM t LIMIT 8192"));
	CHECK(ordered_scan());
	auto prepared = con.Prepare(ordered);
	REQUIRE_FALSE(prepared->HasError());
	for (auto budget : {idx_t(0), idx_t(300000)}) {
		InstallFixedQuery(con, *prepared, ordered, budget);
		auto rows = prepared->Execute();
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(CHECK_COLUMN(*rows, 0, {2048, 2047}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='limit_pushdown'"));
	CHECK_FALSE(pushed(sql));
	CHECK(ordered_scan());
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='row_group_pruner'"));
	CHECK(pushed(sql));
	CHECK_FALSE(ordered_scan());
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='limit_pushdown,row_group_pruner'"));
	CHECK_FALSE(pushed(sql));
	CHECK_FALSE(ordered_scan());
}

TEST_CASE("CBO releases unused join payloads and rewrites lateral unnest inputs",
          "[cbo][cbo_plan_selection][cbo_prune_join]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE l(i INTEGER); CREATE TABLE r(j INTEGER);"
	                          "INSERT INTO l VALUES (1),(2),(NULL); INSERT INTO r VALUES (1),(1)"));
	const string branch = "SELECT i,m FROM (SELECT i,max(i) m,count(j) n FROM l LEFT JOIN r ON i=j GROUP BY i)";
	const auto sql = branch + " ORDER BY i NULLS LAST";
	const string lateral =
	    "SELECT a,j FROM (VALUES (1,[3,4]),(2,[])) t(a,i), LATERAL (SELECT UNNEST(i)) u(j) ORDER BY j";
	auto has_delim = [&] {
		bool found = false;
		VisitLogicalCandidates(con, lateral, [&](const Memo &memo, GroupExpressionId id) {
			found |= memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_DELIM_JOIN;
		});
		return found;
	};
	for (const string &aggregate : {string("count(*)"), string("count(i)")}) {
		CAPTURE(aggregate);
		const auto branches = branch + " UNION ALL SELECT i,count(*) FROM l GROUP BY i UNION ALL SELECT i," +
		                      aggregate + " FROM l GROUP BY i";
		CHECK(ComparisonJoinCandidates(con, branches).empty());
	}
	CHECK(ComparisonJoinCandidates(con, sql).empty());
	// Bypass the binder shortcut so the optimizer sees the correlated input.
	REQUIRE_NO_FAIL(con.Query("SET delim_join_as_cte=false; SET disabled_optimizers='filter_pushdown'"));
	CHECK_FALSE(has_delim());
	auto joined = con.Query(sql);
	REQUIRE_NO_FAIL(*joined);
	REQUIRE(CHECK_COLUMN(*joined, 1, {1, 2, Value()}));
	auto unnested = con.Query(lateral);
	REQUIRE_NO_FAIL(*unnested);
	REQUIRE(CHECK_COLUMN(*unnested, 1, {3, 4}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='unused_columns,unnest_rewriter,filter_pushdown'"));
	CHECK(ComparisonJoinCandidates(con, sql).count(JoinType::LEFT));
	CHECK(has_delim());
}

TEST_CASE("CBO respects the duplicate groups switch for dependent keys",
          "[cbo][cbo_plan_selection][cbo_duplicate_groups]") {
	const auto disabled = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE l(i INTEGER); INSERT INTO l VALUES (1),(1),(2),(NULL)"));
	if (disabled) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='duplicate_groups'"));
	}
	const string sql = "SELECT i,i+1,count(*) FROM l GROUP BY i,i+1 ORDER BY i NULLS LAST";
	bool found = false;
	VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
		auto &op = memo.GetOperatorSnapshot(id).GetOperator();
		if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
			found = true;
			CHECK(op.Cast<LogicalAggregate>().groups.size() == (disabled ? 2 : 1));
		}
	});
	REQUIRE(found);
	auto result = con.Query(sql);
	REQUIRE_NO_FAIL(*result);
	CHECK(CHECK_COLUMN(*result, 0, {1, 2, Value()}));
	CHECK(CHECK_COLUMN(*result, 1, {2, 3, Value()}));
	CHECK(CHECK_COLUMN(*result, 2, {2, 1, 1}));
	// An omitted base key must not turn its independently grouped expression into NULL.
	auto sets = con.Query("SELECT i,i+1,count(*) FROM l GROUP BY GROUPING SETS ((i),(i+1)) ORDER BY ALL NULLS LAST");
	REQUIRE_NO_FAIL(*sets);
	CHECK(CHECK_COLUMN(*sets, 0, {1, 2, Value(), Value(), Value(), Value()}));
	CHECK(CHECK_COLUMN(*sets, 1, {Value(), Value(), 2, 3, Value(), Value()}));
	CHECK(CHECK_COLUMN(*sets, 2, {2, 1, 2, 1, 1, 1}));
}

TEST_CASE("CBO normalizes conditional aggregates and removes only functionally dependent order keys",
          "[cbo][cbo_plan_selection][cbo_case_order]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE t(i INTEGER PRIMARY KEY, j INTEGER, c BOOLEAN);"
	                          "INSERT INTO t VALUES (1,3,true),(2,3,false),(3,4,NULL)"));
	const string sql = "SELECT sum(CASE WHEN c THEN j END) FROM t";
	auto filtered = [&] {
		bool found = false;
		VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				for (auto &expr : op.expressions) {
					found |= expr->Cast<BoundAggregateExpression>().GetFilter() != nullptr;
				}
			}
		});
		return found;
	};
	auto keys = [&](const string &order) {
		idx_t count = 0;
		VisitLogicalCandidates(con, "SELECT i,j FROM t ORDER BY " + order, [&](const Memo &memo, GroupExpressionId id) {
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			if (op.type == LogicalOperatorType::LOGICAL_ORDER_BY) {
				count = op.Cast<LogicalOrder>().orders.size();
			}
		});
		return count;
	};
	CHECK(filtered());
	CHECK(keys("i,j") == 1);
	CHECK(keys("j,i") == 2);
	auto result = con.Query(sql);
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {3}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='case_to_filter_aggregate,redundant_order_keys'"));
	CHECK_FALSE(filtered());
	CHECK(keys("i,j") == 2);
}

TEST_CASE("CBO eliminates only proven redundant grouping and duplicate-insensitive outer joins",
          "[cbo][cbo_plan_selection][cbo_elimination]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE l(i INTEGER PRIMARY KEY); CREATE TABLE r(j INTEGER);"
	                          "INSERT INTO l VALUES (1),(2); INSERT INTO r VALUES (1),(1),(NULL),(NULL)"));
	auto has_group = [&](const string &sql) {
		bool found = false;
		VisitLogicalCandidates(con, sql, [&](const Memo &memo, GroupExpressionId id) {
			found |=
			    memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY;
		});
		return found;
	};
	const string distinct = "SELECT DISTINCT i FROM l";
	const string minimum = "SELECT min(i) FROM l LEFT JOIN r ON i=j";
	const string total = "SELECT sum(i) FROM l LEFT JOIN r ON i=j";
	CHECK_FALSE(has_group(distinct));
	CHECK(has_group("SELECT DISTINCT j FROM r"));
	CHECK(ComparisonJoinCandidates(con, minimum).empty());
	CHECK(ComparisonJoinCandidates(con, total).count(JoinType::LEFT));
	auto prepared = con.Prepare(total);
	REQUIRE_FALSE(prepared->HasError());
	for (auto budget : {idx_t(0), idx_t(300000)}) {
		InstallFixedQuery(con, *prepared, total, budget);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {4}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='redundant_distinct'"));
	CHECK(has_group(distinct));
	CHECK(ComparisonJoinCandidates(con, minimum).empty());
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_elimination'"));
	CHECK_FALSE(has_group(distinct));
	CHECK(ComparisonJoinCandidates(con, minimum).count(JoinType::LEFT));
}

TEST_CASE("CBO simplifies null-rejecting outer joins and restores null outputs after anti conversion",
          "[cbo][cbo_plan_selection][cbo_outer_simplification]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE l(i INTEGER); CREATE TABLE r(j INTEGER); INSERT INTO l VALUES "
	                          "(1),(2),(NULL); INSERT INTO r VALUES (1),(NULL)"));
	const string both = "SELECT i,j FROM l FULL JOIN r ON i=j WHERE i IS NOT NULL AND j IS NOT NULL";
	const string anti = "SELECT i,j FROM l LEFT JOIN r ON i=j WHERE j IS NULL ORDER BY i NULLS LAST";
	CHECK(ComparisonJoinCandidates(con, both).count(JoinType::INNER));
	CHECK(ComparisonJoinCandidates(con, anti).count(JoinType::ANTI));
	CHECK_FALSE(
	    ComparisonJoinCandidates(con, "SELECT i,j FROM l LEFT JOIN r ON i IS NOT DISTINCT FROM j WHERE j IS NULL")
	        .count(JoinType::ANTI));
	auto prepared = con.Prepare(anti);
	REQUIRE_FALSE(prepared->HasError());
	for (auto budget : {idx_t(0), idx_t(300000)}) {
		InstallFixedQuery(con, *prepared, anti, budget);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {2, Value()}));
		REQUIRE(CHECK_COLUMN(*result, 1, {Value(), Value()}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='outer_join_simplification'"));
	CHECK(ComparisonJoinCandidates(con, both).count(JoinType::OUTER));
	CHECK_FALSE(ComparisonJoinCandidates(con, anti).count(JoinType::ANTI));
}

TEST_CASE("CBO exposes projected window joins only with a partition proof and a unique lookup",
          "[cbo][cbo_plan_selection][cbo_window_join_pushdown]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE t(i INTEGER,j INTEGER); INSERT INTO t VALUES (1,3),(1,4),(2,5);"
	                          "CREATE TABLE keys(k INTEGER PRIMARY KEY); INSERT INTO keys VALUES (1);"
	                          "CREATE TABLE copies(k INTEGER); INSERT INTO copies VALUES (1),(1);"
	                          "CREATE VIEW w AS SELECT i,j,row_number() OVER(PARTITION BY i ORDER BY j) rn FROM t"));
	const string sql = "SELECT w.*,k FROM w JOIN keys ON w.i=k ORDER BY j";
	auto pushed = [&](const string &query) {
		bool found = false;
		VisitLogicalCandidates(con, query, [&](const Memo &memo, GroupExpressionId id) {
			if (memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_WINDOW) {
				auto input = memo.GetOriginalRepresentativeExpressionId(memo.GetChildGroups(id).front());
				found |=
				    memo.GetOperatorSnapshot(input).GetOperator().type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN;
			}
		});
		return found;
	};
	CHECK(pushed(sql));
	CHECK(pushed("SELECT * FROM keys JOIN w ON w.i=k"));
	CHECK_FALSE(pushed("SELECT * FROM w JOIN copies ON w.i=k"));
	CHECK_FALSE(pushed("SELECT * FROM w JOIN keys ON w.j=k"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	InstallFixedQuery(con, *prepared, sql);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 1, {3, 4}));
	REQUIRE(CHECK_COLUMN(*result, 2, {1, 2}));
	REQUIRE(CHECK_COLUMN(*result, 3, {1, 1}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='window_join_pushdown'"));
	CHECK_FALSE(pushed(sql));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='projection_pullup'"));
	CHECK_FALSE(pushed(sql));
}

TEST_CASE("CBO shares a window input for full partition aggregates only",
          "[cbo][cbo_plan_selection][cbo_shared_window]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE t(i INTEGER,j INTEGER); INSERT INTO t VALUES (NULL,3),(NULL,4),(1,5)"));
	const string sql = "SELECT j,sum(j) OVER(PARTITION BY i) FROM t ORDER BY j";
	CHECK(ComparisonJoinCandidates(con, sql).count(JoinType::INNER));
	CHECK_FALSE(
	    ComparisonJoinCandidates(
	        con, "SELECT sum(j) OVER(PARTITION BY i ORDER BY j ROWS BETWEEN 1 PRECEDING AND CURRENT ROW) FROM t")
	        .count(JoinType::INNER));
	bool shared = false;
	VisitLogicalCandidates(
	    con, "SELECT i,sum(count(*)) OVER() FROM t GROUP BY i", [&](const Memo &memo, GroupExpressionId id) {
		    shared |= memo.GetOperatorSnapshot(id).GetOperator().type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
	    });
	CHECK(shared);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &root = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == 1);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {3, 4, 5}));
	REQUIRE(CHECK_COLUMN(*result, 1, {7, 7, 5}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='window_self_join'"));
	CHECK_FALSE(ComparisonJoinCandidates(con, sql).count(JoinType::INNER));
}

TEST_CASE("CBO replays a partitioned window with one grouped producer",
          "[cbo][cbo_plan_selection][cbo_shared_window]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET debug_enable_cbo=true; SET debug_cbo_budget=300000;"
	                          "CREATE TABLE t AS SELECT i AS x, i%100 AS k, i%7 AS g FROM range(10000) r(i)"));
	const string sql = "SELECT k,g,sum(x),sum(sum(x)) OVER (PARTITION BY g) FROM t GROUP BY k,g";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &root = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == 1);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::CTE) == 1);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::CTE_SCAN) == 2);

	vector<int64_t> sums(700, 0);
	vector<int64_t> totals(7, 0);
	for (idx_t i = 0; i < 10000; i++) {
		sums[(i % 100) * 7 + i % 7] += NumericCast<int64_t>(i);
		totals[i % 7] += NumericCast<int64_t>(i);
	}
	for (idx_t pass = 0; pass < 2; pass++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		auto &rows = result->Collection();
		REQUIRE(rows.Count() == sums.size());
		vector<bool> seen(sums.size(), false);
		for (idx_t row = 0; row < rows.Count(); row++) {
			auto k = rows.GetValue(0, row).GetValue<idx_t>();
			auto g = rows.GetValue(1, row).GetValue<idx_t>();
			REQUIRE(k < 100);
			REQUIRE(g < totals.size());
			auto slot = k * 7 + g;
			REQUIRE_FALSE(seen[slot]);
			seen[slot] = true;
			CHECK(rows.GetValue(2, row).GetValue<int64_t>() == sums[slot]);
			CHECK(rows.GetValue(3, row).GetValue<int64_t>() == totals[g]);
		}
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		REQUIRE(&owner.physical_plan->Root() == &root);
	}
}

TEST_CASE("CBO explores grouping sets with shared producers and preserves grouping outputs",
          "[cbo][cbo_plan_selection][cbo_grouping_sets]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE t(i INTEGER,j INTEGER); INSERT INTO t VALUES (1,3),(1,4),(2,5);"
	              "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "SELECT GROUPING(i),sum(j) FROM t GROUP BY ROLLUP(i) ORDER BY ALL";
	auto has_producer = [&](const string &query) {
		bool found = false;
		VisitLogicalCandidates(con, query, [&](const Memo &memo, GroupExpressionId id) {
			auto &op = memo.GetOperatorSnapshot(id).GetOperator();
			found = found || op.type == LogicalOperatorType::LOGICAL_MATERIALIZED_CTE;
		});
		return found;
	};
	CHECK(has_producer(sql));
	CHECK(has_producer("SELECT i,count(DISTINCT j) FROM t GROUP BY ROLLUP(i)"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	InstallFixedQuery(con, *prepared, sql);
	for (idx_t pass = 0; pass < 2; pass++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {0, 0, 1}));
		REQUIRE(CHECK_COLUMN(*result, 1, {5, 7, 12}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='grouping_sets'"));
	CHECK_FALSE(has_producer(sql));
}

TEST_CASE("CBO explores literal MARK builds only for unguarded IN lists", "[cbo][cbo_plan_selection][cbo_in_list]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE t(i INTEGER); INSERT INTO t VALUES (1),(8),(NULL);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "SELECT i FROM t WHERE i IN (1,3,5,7,9,NULL)";
	auto positive = ComparisonJoinCandidates(con, sql);
	CHECK(positive.count(JoinType::MARK));
	CHECK(positive.count(JoinType::SEMI));
	const string negative = "SELECT i FROM t WHERE i NOT IN (1,3,5,7,9,NULL)";
	auto negated = ComparisonJoinCandidates(con, negative);
	CHECK(negated.count(JoinType::MARK));
	CHECK_FALSE(negated.count(JoinType::ANTI));
	CHECK(ComparisonJoinCandidates(con, "SELECT i NOT IN (1,3,5,7,9,NULL) FROM t").count(JoinType::MARK));
	CHECK_FALSE(ComparisonJoinCandidates(con, "SELECT CASE WHEN i>0 THEN i IN (1,3,5,7,9,NULL) END FROM t")
	                .count(JoinType::MARK));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	InstallFixedQuery(con, *prepared, sql);
	for (idx_t pass = 0; pass < 2; pass++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {1}));
	}
	auto excluded = con.Prepare(negative);
	REQUIRE_FALSE(excluded->HasError());
	InstallFixedQuery(con, *excluded, negative);
	auto result = excluded->Execute();
	REQUIRE_NO_FAIL(*result);
	CHECK(result->RowCount() == 0);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='mark_join_simplifier'"));
	auto unsimplified = ComparisonJoinCandidates(con, sql);
	CHECK(unsimplified.count(JoinType::MARK));
	CHECK_FALSE(unsimplified.count(JoinType::SEMI));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='in_clause'"));
	CHECK(ComparisonJoinCandidates(con, sql).empty());
}

TEST_CASE("CBO rejects cyclic filter alternatives without aborting independent join search",
          "[cbo][cbo_plan_selection][cbo_optional_cycle]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1;CREATE TABLE l(i INTEGER,j INTEGER);CREATE TABLE r(i INTEGER);"
	              "INSERT INTO l VALUES (1,1),(2,8),(11,8),(NULL,1);INSERT INTO r VALUES(1),(2),(11),(NULL);"
	              "SET debug_enable_cbo=true; SET debug_cbo_budget=300000; SET disabled_optimizers='in_clause'"));
	const string sql = "SELECT l.i FROM l,r WHERE l.i=r.i AND (l.j IN (1,2,3,4,5,6) OR r.i>10) ORDER BY l.i";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 2);
	for (idx_t pass = 0; pass < 2; pass++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {1, 11}));
	}
}

TEST_CASE("CBO runtime key domains share one demand scan", "[cbo][cbo_plan_selection][cbo_runtime_domain]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE f AS SELECT (i%1000)::INTEGER k,i::BIGINT v FROM range(10000)t(i);"
	    "CREATE VIEW projected AS SELECT (k+1000)%1000 k,v FROM f;"
	    "CREATE TABLE demand(k INTEGER,label VARCHAR);INSERT INTO demand VALUES(1,'a'),(2,'b'),(2,'c'),(NULL,'d');"
	    "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &source, bool shared) {
		CAPTURE(source);
		const string sql = "SELECT d.label, a.s FROM demand d LEFT JOIN (SELECT k,sum(v)s FROM " + source +
		                   " GROUP BY k)a USING(k) ORDER BY d.label";
		CHECK(bool(ComparisonJoinCandidates(con, sql).count(JoinType::SEMI)) == shared);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 2);
		CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::CTE_SCAN) == (shared ? 2 : 0));
		for (idx_t pass = 0; pass < 2; pass++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(CHECK_COLUMN(*result, 0, {"a", "b", "c", "d"}));
			REQUIRE(CHECK_COLUMN(*result, 1, {45010, 45020, 45020, Value()}));
		}
	};
	check("projected", true);
	check("f", false);
	// An extra parent slot would still type-check when every consumer column is INTEGER.
	con.context->RunFunctionInTransaction([&]() {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT d.k,a.s FROM (SELECT k,min(k) s FROM projected GROUP BY k) a JOIN demand d USING(k)");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		bool reordered = false;
		auto inspect = [&](const Memo &memo, const SearchEngine &engine, const CostContext &) {
			for (idx_t i = 0; i < engine.GetContextCount(); i++) {
				auto &context = engine.GetOptimizationContext(OptimizationContextId(i));
				for (auto &record : context.cost_contexts) {
					if (!record->IsExecutable() || record->input.operation != CostOperation::CTE) {
						continue;
					}
					auto output = memo.GetSlotMapping(context.key->group, memo.GetExpressionGroup(record->expression));
					auto &consumer = *record->children.at(1)->key;
					auto input = memo.GetSlotMapping(memo.GetChildGroups(record->expression).at(1), consumer.group);
					auto &needed = context.key->inputs.relational.statistics_columns;
					auto &actual = consumer.inputs.relational.statistics_columns;
					CHECK(actual.size() == needed.size());
					for (auto &column : needed) {
						auto slot = input.GetTarget(output.GetTarget(column.slot));
						reordered |= slot != column.slot;
						CHECK(std::find(actual.begin(), actual.end(), PropertyColumn {slot, column.type}) !=
						      actual.end());
					}
				}
			}
		};
		optimizer.OptimizePhysicalSelectionForTesting(std::move(planner.plan), inspect);
		CHECK(reordered);
	});
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='duplicate_eliminated_domain'"));
	check("projected", false);
}

TEST_CASE("CBO removes only covering fixed restrictions", "[cbo][cbo_plan_selection][cbo_remove_domain]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE f AS SELECT (i%2)::INTEGER k,i::BIGINT v FROM range(10000)t(i);"
	              "INSERT INTO f VALUES(NULL,4);SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &keys, bool removed, vector<Value> expected) {
		CAPTURE(keys);
		const string sql = "SELECT a.s FROM (VALUES(0),(1),(NULL))d(k) LEFT JOIN (SELECT f.k,sum(v)s FROM f "
		                   "SEMI JOIN (SELECT DISTINCT k FROM (VALUES " +
		                   keys +
		                   ")keys(k))old USING(k) GROUP BY f.k)a "
		                   "ON d.k IS NOT DISTINCT FROM a.k ORDER BY a.s NULLS LAST";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		CHECK((SelectedPhysicalCount(fixed, PhysicalOperatorType::COLUMN_DATA_SCAN) +
		       SelectedPhysicalCount(fixed, PhysicalOperatorType::EXPRESSION_SCAN)) == (removed ? 1 : 2));
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, expected));
	};
	check("(0),(1),(NULL)", true, {24995000, 25000000, Value()});
	check("(0),(0),(NULL)", false, {24995000, Value(), Value()});
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='duplicate_eliminated_domain'"));
	check("(0),(1),(NULL)", false, {24995000, 25000000, Value()});
}

TEST_CASE("CBO fixed domains preserve duplicate demand and empty groups",
          "[cbo][cbo_plan_selection][cbo_fixed_domain]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE fact AS SELECT (i%1000)::INTEGER k,i::BIGINT v FROM range(10000) t(i);"
	              "CREATE VIEW projected_fact AS SELECT (k+1000)%1000 k,v FROM fact;"
	              "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &aggregate, bool eligible) {
		const string sql = "SELECT a.s FROM (VALUES (1),(2),(2),(NULL),(2000)) d(k) LEFT JOIN "
		                   "(SELECT k," +
		                   aggregate + " s FROM projected_fact GROUP BY k) a USING(k) ORDER BY a.s NULLS LAST";
		CAPTURE(sql);
		auto joins = ComparisonJoinCandidates(con, sql);
		CHECK(joins.count(JoinType::LEFT));
		CHECK(bool(joins.count(JoinType::SEMI)) == eligible);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		CHECK((SelectedPhysicalCount(fixed, PhysicalOperatorType::COLUMN_DATA_SCAN) +
		       SelectedPhysicalCount(fixed, PhysicalOperatorType::EXPRESSION_SCAN)) == (eligible ? 2 : 1));
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {45010, 45020, 45020, Value(), Value()}));
	};
	// Statistics-dependent bounds above the join must see the unrestricted domain.
	for (auto bounds : {string(), string(",0,2000")}) {
		for (auto over : {string(), string(" OVER ()")}) {
			auto sql = "SELECT bitstring_agg(d.k" + bounds + ")" + over + ", " + (over.empty() ? "sum(a.s)" : "a.s") +
			           " FROM (VALUES (1),(2),(2),(NULL),(2000)) d(k) LEFT JOIN "
			           "(SELECT k,sum(v) s FROM projected_fact GROUP BY k) a USING(k)";
			CAPTURE(sql);
			auto joins = ComparisonJoinCandidates(con, sql);
			CHECK(joins.count(JoinType::LEFT));
			CHECK(bool(joins.count(JoinType::SEMI)) == !bounds.empty());
		}
	}
	check("sum(v)", true);
	check("sum(v)::BIGINT", false);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='duplicate_eliminated_domain'"));
	check("sum(v)", false);
}

TEST_CASE("CBO filtering MARK joins restore the selected marker", "[cbo][cbo_plan_selection][cbo_mark_filter]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE probe(i INTEGER); INSERT INTO probe VALUES (1),(2),(NULL);"
	                          "CREATE TABLE rhs(k INTEGER); INSERT INTO rhs VALUES (1),(1),(NULL);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &sql, JoinType expected, vector<Value> values) {
		CAPTURE(sql);
		auto joins = ComparisonJoinCandidates(con, sql);
		CHECK(joins.count(JoinType::MARK));
		CHECK(bool(joins.count(JoinType::SEMI)) == (expected == JoinType::SEMI));
		CHECK(bool(joins.count(JoinType::ANTI)) == (expected == JoinType::ANTI));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		InstallFixedQuery(con, *prepared, sql);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, values));
	};
	const string prefix = "SELECT __mark_join_marker FROM probe JOIN BY (TYPE MARK) rhs ON ";
	const string positive = prefix + "i=k WHERE __mark_join_marker";
	check(positive, JoinType::SEMI, {Value::BOOLEAN(true)});
	check(prefix + "i=k WHERE NOT __mark_join_marker", JoinType::MARK, {});
	check(prefix + "i IS NOT DISTINCT FROM k WHERE NOT __mark_join_marker", JoinType::ANTI, {Value::BOOLEAN(false)});
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='mark_join_simplifier'"));
	check(positive, JoinType::MARK, {Value::BOOLEAN(true)});
}

TEST_CASE("CBO evaluates nullable scalar MARK expression keys on the correct side", "[cbo][cbo_mark_keys]") {
	const auto quota = GENERATE(idx_t(0), idx_t(300000));
	const auto predicate =
	    GENERATE("sign(i)::INTEGER IN (SELECT k FROM rhs)", "sign(i)::INTEGER <> ANY (SELECT k FROM rhs)",
	             "sign(i)::INTEGER >= ALL (SELECT k FROM rhs)", "i IN (SELECT k FROM rhs)",
	             "nullif(i,0) NOT IN (SELECT k FROM rhs)");
	CAPTURE(quota, predicate);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE probe(i INTEGER); INSERT INTO probe VALUES (-4),(0),(1),(NULL);"
	              "CREATE TABLE rhs(k SMALLINT)"));
	const string sql = string("SELECT i, ") + predicate + " FROM probe ORDER BY i NULLS LAST";
	for (const auto &insert : vector<string> {"", "INSERT INTO rhs VALUES (NULL)", "INSERT INTO rhs VALUES (1),(1)",
	                                          "DELETE FROM rhs WHERE k IS NULL"}) {
		CAPTURE(insert);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		if (!insert.empty()) {
			REQUIRE_NO_FAIL(con.Query(insert));
		}
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		InstallFixedQuery(con, *prepared, sql, quota);
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Equals(*expected));
	}
}

TEST_CASE("CBO correlated MARK evaluates a scalar equality key after its grouping keys",
          "[cbo][cbo_correlated_mark_keys]") {
	const auto quota = GENERATE(idx_t(0), idx_t(300000));
	const auto predicate = GENERATE("sign(p.i)::INTEGER IN", "nullif(p.i,0) NOT IN", "p.i IN");
	CAPTURE(quota, predicate);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE probe(g INTEGER,i INTEGER);"
	              "INSERT INTO probe VALUES (0,NULL),(1,1),(2,0),(2,1),(2,7),(2,NULL),(3,0),(3,NULL),(NULL,1);"
	              "CREATE TABLE rhs(g INTEGER,k SMALLINT);"
	              "INSERT INTO rhs VALUES (1,NULL),(2,NULL),(2,1),(2,1),(3,1),(NULL,1)"));
	const string sql =
	    string("SELECT p.g,p.i, ") + predicate + " (SELECT k FROM rhs WHERE rhs.g=p.g) FROM probe p ORDER BY p.g,p.i";
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	InstallFixedQuery(con, *prepared, sql, quota);
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Equals(*expected));
}

TEST_CASE("CBO range MARK derives UNKNOWN from evaluated keys", "[cbo][cbo_mark_keys]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE probe AS SELECT i FROM range(128) t(i);"
	                          "CREATE TABLE rhs AS SELECT i FROM range(128) t(i)"));
	const string sql = "SELECT p.i,__mark_join_marker FROM probe p JOIN BY (TYPE MARK) rhs r "
	                   "ON nullif(p.i,0)<nullif(r.i,127) ORDER BY p.i";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::PIECEWISE_MERGE_JOIN) == 1);
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Equals(*expected));
}

TEST_CASE("CBO scalarizes only safe singleton markers", "[cbo][cbo_plan_selection][cbo_mark_constant]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE probe(i INTEGER); INSERT INTO probe VALUES (1),(2),(NULL);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=0"));
	auto check = [&](const string &sql, bool scalarized) {
		CAPTURE(sql);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql, 0);
		CHECK((SelectedPhysicalCount(fixed, PhysicalOperatorType::DUMMY_SCAN) == 0) == scalarized);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BOOLEAN(true), Value::BOOLEAN(false), Value()}));
	};
	const string sql = "SELECT i IN (SELECT 1) FROM probe";
	check(sql, true);
	check("SELECT i IN (SELECT 1 UNION ALL SELECT 1) FROM probe", false);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='mark_join_simplifier'"));
	check(sql, false);
}

TEST_CASE("CBO propagates exact constants before filter search", "[cbo][cbo_plan_selection][cbo_const_prop]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE SEQUENCE calls; SET debug_enable_cbo=true; SET debug_cbo_budget=0"));
	auto check = [&](const string &sql, bool folded, vector<Value> expected) {
		CAPTURE(sql);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(fixed.type == PhysicalOperatorType::PROJECTION);
		auto &expr = fixed.Cast<PhysicalProjection>().select_list.at(0);
		CHECK((expr->GetExpressionClass() == ExpressionClass::BOUND_CONSTANT) == folded);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, expected));
	};
	const string sql = "SELECT k+1 FROM (SELECT 41 k FROM range(2)) t WHERE k>0";
	check(sql, true, {42, 42});
	check("SELECT k+1 FROM (VALUES (41)) t(k)", true, {42});
	check("SELECT k+1 FROM (VALUES (41),(42)) t(k)", false, {42, 43});
	check("SELECT k+1 FROM (SELECT NULL::INT k) t", true, {Value()});
	check("SELECT k+1 FROM range(1) r(i) LEFT JOIN (SELECT 41 k) t ON i=k", false, {Value()});
	check("SELECT k+1 FROM (SELECT 41 k FROM range(2)) t WHERE nextval('calls')<=2 AND k=41", true, {42, 42});
	auto count = con.Query("SELECT currval('calls')");
	REQUIRE(CHECK_COLUMN(*count, 0, {2}));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='constant_propagation'"));
	check(sql, false, {42, 42});
}

TEST_CASE("CBO grouped payload reuse preserves independent join inputs",
          "[cbo][cbo_plan_selection][cbo_aggregate_reuse]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE owners(k INTEGER, d INTEGER);"
	                          "INSERT INTO owners VALUES (1,10),(1,10),(2,20),(NULL,10);"
	                          "CREATE TABLE dim(d INTEGER, label VARCHAR); INSERT INTO dim VALUES (10,'x'),(20,'y');"
	                          "CREATE TABLE facts(k INTEGER, v INTEGER, w INTEGER);"
	                          "INSERT INTO facts VALUES (1,10,1),(1,20,2),(2,NULL,3),(NULL,50,4);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO facts SELECT 1,1,0 FROM range(100000); ANALYZE facts"));
	NativeRuleRegistry registry;
	RegisterNativeRowNumberRules(registry);
	RegisterNativeAggregateRules(registry);
	vector<RuleId> rules;
	for (idx_t i = 0; i < registry.GetRuleCount(); i++) {
		if (registry.GetRuleName(RuleId(i)) == "aggregate_reuse") {
			rules.emplace_back(i);
		}
	}
	REQUIRE(rules.size() == 1);
	vector<SearchStage> stages {{SearchStageId(0), vector<RuleId> {}, 4096}, {SearchStageId(1), rules}};
	auto check = [&](const string &column, bool eligible, int64_t expected, bool focused = false) {
		const string sql = "SELECT sum(f." + column +
		                   "),o.k,d.label FROM owners o JOIN dim d ON o.d=d.d "
		                   "JOIN facts f USING(k) WHERE o.k IN (SELECT k FROM facts GROUP BY k HAVING sum(v)>25) "
		                   "GROUP BY o.k,d.label";
		CAPTURE(column, eligible, focused);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed =
		    InstallFixedQuery(con, *prepared, sql, 300000, focused ? optional<vector<SearchStage>>(stages) : nullopt);
		CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == (eligible ? 3 : 4));
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {expected}));
		REQUIRE(CHECK_COLUMN(*result, 1, {1}));
		REQUIRE(CHECK_COLUMN(*result, 2, {"x"}));
	};
	check("v", true, 200060, true);
	check("v", true, 200060);
	check("w", false, 6);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='aggregate_reuse'"));
	check("v", false, 200060);
}

TEST_CASE("CBO reuses duplicate-insensitive payloads across materialized CTE consumers",
          "[cbo][cbo_plan_selection][cbo_materialized_reuse]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE owners(k INTEGER, d INTEGER);"
	                          "INSERT INTO owners VALUES (1,10),(1,10),(2,20),(NULL,10);"
	                          "CREATE TABLE facts(k INTEGER, v INTEGER);"
	                          "INSERT INTO facts VALUES (1,10),(1,20),(2,NULL),(NULL,50);"
	                          "INSERT INTO facts SELECT 3,1 FROM range(10000); ANALYZE;"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &function, bool eligible, int64_t expected) {
		const string sql =
		    "WITH payload AS MATERIALIZED (SELECT o.k,f.v FROM owners o JOIN facts f USING(k) WHERE o.d=10), "
		    "stats AS (SELECT f.k," +
		    function +
		    "(f.v) v FROM facts f WHERE f.k IN (SELECT k FROM payload) GROUP BY f.k) "
		    "SELECT p.k,s.v FROM payload p JOIN stats s USING(k)";
		CAPTURE(function, eligible);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql, 300000);
		CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == (eligible ? 2 : 3));
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {1, 1, 1, 1}));
		REQUIRE(CHECK_COLUMN(*result, 1, {expected, expected, expected, expected}));
	};
	check("min", true, 10);
	check("sum", false, 30);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='aggregate_reuse'"));
	check("min", false, 10);
}

TEST_CASE("CBO aggregate rewrites retain scan pair lineage", "[cbo][cbo_plan_selection][cbo_aggregate_scan_pair]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; SET scalar_aggregate_merge_threshold=1;"
	              "CREATE TABLE src AS SELECT i%100 k,i%3 v FROM range(10000) t(i);"
	              "INSERT INTO src VALUES (NULL,1),(NULL,2),(100,NULL),(101,3);"
	              "CREATE TABLE other AS FROM src; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &sql, bool eligible, idx_t scans, int64_t expected) {
		CAPTURE(sql, scans);
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			bool merged = false;
			auto selection = optimizer.OptimizePhysicalSelectionForTesting(
			    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &, const CostContext &) {
				    for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					    GroupExpressionId id(i);
					    if (memo.IsLogicalExpression(id) && memo.HasMergedScan(id)) {
						    merged = true;
					    }
				    }
			    });
			CHECK(merged == eligible);
			REQUIRE(selection.root);
		}
		con.Commit();
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == scans);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {expected}));
	};
	const string self = "SELECT max(k) FROM (SELECT a.k FROM src a JOIN src b ON a.k=b.k AND a.v<>b.v)";
	const string sibling =
	    "SELECT (a+b)::BIGINT FROM (SELECT max(v) a FROM src WHERE k<5),(SELECT max(v) b FROM src WHERE k>6)";
	check(self, true, 1, 99);
	check("SELECT count(*) FROM (SELECT DISTINCT a.k FROM src a,src b WHERE a.k=b.k AND a.v<>b.v)", true, 1, 100);
	check("SELECT max(k) FROM (SELECT a.k FROM src a JOIN other b ON a.k=b.k AND a.v<>b.v)", false, 2, 99);
	check(sibling, true, 2, 5);
	check("SELECT (a+b)::BIGINT FROM (SELECT max(v) a FROM src WHERE k<10),(SELECT min(v) b FROM src WHERE k<10)", true,
	      1, 2);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='self_join_aggregate,scalar_aggregate_merge'"));
	check(self, false, 2, 99);
	check(sibling, false, 2, 5);
}

TEST_CASE("CBO competes semi joins below duplicate insensitive aggregates",
          "[cbo][cbo_plan_selection][cbo_semi_rewrite]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE l AS SELECT i FROM range(100) t(i);"
	                          "CREATE TABLE r AS SELECT i FROM range(50) t(i);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &sql, bool eligible, int64_t expected) {
		CAPTURE(sql);
		CHECK(bool(ComparisonJoinCandidates(con, sql).count(JoinType::SEMI)) == eligible);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::TABLE_SCAN) == 2);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {expected}));
	};
	const string minimum = "SELECT min(l.i) FROM l JOIN r ON l.i>r.i";
	check(minimum, true, 1);
	check("SELECT max(l.i) FROM l,r WHERE l.i>r.i", true, 99);
	check("SELECT count(*) FROM l JOIN r ON l.i>r.i", false, 3725);
	check("SELECT min(l.i+r.i) FROM l JOIN r ON l.i>r.i", false, 1);
	check("SELECT min(l.i) FROM l JOIN r ON l.i=r.i", false, 0);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='join_to_semi_join'"));
	check(minimum, false, 1);
}

TEST_CASE("CBO pulls proven empty join inputs above a plain scan", "[cbo][cbo_plan_selection][cbo_empty_join]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE small_d AS SELECT i,i+2 k FROM range(10) t(i);"
	                          "CREATE TABLE large_d AS SELECT i FROM range(100000) t(i);"
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	auto check = [&](const string &sql, idx_t scans, idx_t rows) {
		CAPTURE(sql, scans);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == scans);
		if (!scans) {
			CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::EMPTY_RESULT) == 1);
		}
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->RowCount() == rows);
	};
	const string inner = "SELECT a.i,b.i FROM small_d a JOIN large_d b ON a.i=b.i WHERE a.k>500000";
	check(inner, 0, 0);
	check("SELECT b.i,a.k FROM large_d b JOIN small_d a ON b.i=a.i WHERE a.k>500000", 0, 0);
	check("SELECT a.i FROM small_d a CROSS JOIN large_d b WHERE a.k>500000", 0, 0);
	check("SELECT a.i FROM small_d a JOIN large_d b ON a.i=b.i WHERE a.k>10", 2, 1);
	check("SELECT a.i FROM small_d a LEFT JOIN large_d b ON a.i=b.i AND b.i<0", 1, 10);
	check("SELECT a.i FROM small_d a ANTI JOIN large_d b ON a.i=b.i AND b.i<0", 1, 10);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='empty_result_pullup'"));
	check(inner, 1, 0);
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers; INSERT INTO small_d VALUES (12,500001)"));
	check(inner, 2, 1);
}

TEST_CASE("CBO requires row statistics to prune a filtered scan", "[cbo][cbo_plan_selection][cbo_empty_scan]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE domain_rows AS SELECT i,CASE WHEN i%2=0 THEN i END AS k FROM range(20) t(i);"
	    "CREATE VIEW domain_view AS SELECT * FROM domain_rows; SET debug_enable_cbo=true"));
	auto check = [&](const string &sql, bool empty, idx_t rows) {
		CAPTURE(sql, empty);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &root = InstallFixedQuery(con, *prepared, sql);
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::EMPTY_RESULT) == (empty ? 1 : 0));
		CHECK(SelectedPhysicalCount(root, PhysicalOperatorType::TABLE_SCAN) == (empty ? 0 : 1));
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->RowCount() == rows);
	};
	const string sql = "SELECT * FROM domain_view WHERE i>10000";
	check(sql, true, 0);
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = false;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &engine, const CostContext &best) {
			    reference<const CostContext> leaf = best;
			    while (leaf.get().children.size() == 1) {
				    leaf = *leaf.get().children.front();
			    }
			    REQUIRE(memo.GetOperatorSnapshot(leaf.get().expression).GetOperator().type ==
			            LogicalOperatorType::LOGICAL_EMPTY_RESULT);
			    bool priced = false;
			    for (auto &alternative : engine.GetOptimizationContext(leaf.get().context).cost_contexts) {
				    if (alternative->IsExecutable() && !alternative->enforcer &&
				        memo.GetOperatorSnapshot(alternative->expression).GetOperator().type ==
				            LogicalOperatorType::LOGICAL_GET) {
					    CHECK(alternative->cost.total > leaf.get().cost.total);
					    priced = true;
				    }
			    }
			    CHECK(priced);
		    });
	}
	con.Commit();
	check("SELECT k,i FROM domain_rows WHERE k<0", true, 0);
	check("SELECT k FROM domain_rows WHERE k IS NULL", false, 10);
	check("SELECT i FROM domain_rows WHERE i=19", false, 1);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='statistics_propagation'"));
	check(sql, false, 0);
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers;INSERT INTO domain_rows VALUES (10001,NULL)"));
	check(sql, false, 1);
}

TEST_CASE("CBO keeps secure view statistics and caller expressions outside hidden rows",
          "[cbo][cbo_plan_selection][cbo_secure_view]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE private_facts AS SELECT i, CASE WHEN i<3 THEN i::VARCHAR "
	                          "ELSE 'private_token' END AS s FROM range(100) t(i);"
	                          "CREATE SECURE VIEW all_ids AS SELECT i FROM private_facts;"
	                          "CREATE SECURE VIEW public_ids AS SELECT i,s FROM private_facts WHERE i<3;"
	                          "CREATE SECURE VIEW nested_ids AS SELECT i,s FROM public_ids"));
	const vector<string> queries {
	    "SELECT i FROM public_ids WHERE s::INTEGER>0 ORDER BY i", "SELECT stats(i)::VARCHAR FROM all_ids LIMIT 1",
	    "SELECT stats(i)::VARCHAR FROM public_ids LIMIT 1", "SELECT stats(i)::VARCHAR FROM nested_ids LIMIT 1",
	    "SELECT count(*) FROM public_ids WHERE i>100000"};
	for (auto &sql : queries) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::SECURE_VIEW) ==
		        (sql.find("nested_ids") == string::npos ? 1 : 2));
		for (idx_t run = 0; run < 2; run++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Equals(run ? *replay : *expected));
			REQUIRE(&ClientData::Get(*con.context)
			             .prepared_statements.at(Identifier(prepared->GetName()))
			             ->physical_plan->Root() == &fixed);
		}
	}
	for (const string prefix : {"EXPLAIN ", "EXPLAIN ANALYZE ", "EXPLAIN (SQL) "}) {
		CAPTURE(prefix);
		const string sql = prefix + "SELECT s FROM public_ids WHERE i>100000";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		InstallFixedQuery(con, *prepared, sql);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() > 0);
		auto plan = result->Collection().GetValue(1, 0).ToString();
		CAPTURE(plan);
		REQUIRE(plan.find("public_ids") != string::npos);
		REQUIRE(plan.find("private_facts") == string::npos);
		REQUIRE(plan.find("private_token") == string::npos);
		REQUIRE(plan.find("EMPTY_RESULT") == string::npos);
	}
}

TEST_CASE("CBO masks filtered view metadata in both representative and selected statistics",
          "[cbo][cbo_plan_selection][cbo_secure_view]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE base_ids AS SELECT i FROM range(100) t(i);"
	                          "CREATE SECURE VIEW visible AS SELECT i FROM base_ids;"
	                          "CREATE SECURE VIEW restricted AS SELECT i FROM base_ids WHERE i<2"));
	con.BeginTransaction();
	for (bool visible : {false, true}) {
		CAPTURE(visible);
		Parser parser(*con.context);
		parser.ParseQuery(visible ? "SELECT i FROM visible" : "SELECT i FROM restricted");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		LogicalSecureView::AnalyzeStatistics(*planner.plan);
		auto &view = planner.plan->children.at(0)->Cast<LogicalSecureView>();
		REQUIRE(view.propagate_statistics == visible);
		if (!visible) {
			view.SetEstimatedCardinality(73);
		}
		Memo memo;
		auto group = memo.InsertLogicalPlan(std::move(planner.plan->children[0]));
		auto id = memo.GetRepresentativeExpressionId(group);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider provider(*con.context, memo, budget);
		auto child = memo.GetChildGroups(id).at(0);
		auto input = provider.CreateSnapshot(child, provider.GetGroupStatistics(child), budget);
		auto dependencies = memo.GetOperatorSnapshot(id).GetChildStatisticsColumns([]() {});
		REQUIRE(dependencies->forwarded.at(0).empty() == !visible);
		for (auto &stats : {provider.GetGroupStatistics(group), provider.GetPlanStatistics(id, {input})}) {
			REQUIRE(stats.GetEstimatedRows() == (visible ? 100 : 73));
			REQUIRE(bool(stats.columns[0].statistics) == visible);
			if (!visible) {
				CHECK_FALSE(stats.columns[0].distinct_count.IsValid());
				CHECK_FALSE(stats.relation.max_cardinality.IsValid());
				CHECK_FALSE(stats.relation.columns[0].semi_anti_join_domain_evidence.GetDomainBound().IsValid());
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CBO replays both binder strategies for PIVOT", "[cbo][cbo_plan_selection][cbo_pivot]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE pv(k INTEGER,y VARCHAR,v INTEGER);"
	              "INSERT INTO pv VALUES (1,'p',1),(1,'p',12),(1,'q',NULL),(2,'p',20),(3,'other',1),(NULL,'q',3)"));
	const vector<string> queries {
	    "SELECT * FROM (PIVOT pv ON y IN ('q','p','z') USING sum(v) AS total,count(v) AS cnt GROUP BY k) ORDER BY ALL",
	    "SELECT * FROM (PIVOT pv ON y IN ('p','q') USING sum(v) FILTER (WHERE v>1) GROUP BY k) ORDER BY ALL"};
	for (auto &sql : queries) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false; SET pivot_filter_threshold=100"));
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		for (auto threshold : {0, 100}) {
			CAPTURE(threshold);
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET pivot_filter_threshold=" + to_string(threshold)));
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			auto &fixed = InstallFixedQuery(con, *prepared, sql);
			REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::PIVOT) == (threshold == 0 ? 1 : 0));
			REQUIRE_NO_FAIL(con.Query("SET pivot_filter_threshold=" + to_string(100 - threshold)));
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
				REQUIRE(&owner.physical_plan->Root() == &fixed);
				REQUIRE(result->GetNames() == expected->GetNames());
				REQUIRE(result->GetTypes() == expected->GetTypes());
				REQUIRE(result->Collection().Count() == expected->Collection().Count());
				for (idx_t row = 0; row < result->Collection().Count(); row++) {
					for (idx_t col = 0; col < result->GetTypes().size(); col++) {
						REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
						                               expected->Collection().GetValue(col, row)));
					}
				}
			}
		}
	}
}

TEST_CASE("CBO rejects malformed PIVOT groups and lists before Memo insertion",
          "[cbo][cbo_plan_selection][cbo_pivot]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; SET pivot_filter_threshold=0; CREATE TABLE pv(k INTEGER,y VARCHAR,v INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT * FROM (PIVOT pv ON y IN ('q','p') USING sum(v) AS total,count(v) AS cnt GROUP BY k)");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	planner.plan->ResolveOperatorTypes();
	optional_ptr<LogicalOperator> node = *planner.plan;
	while (node->type != LogicalOperatorType::LOGICAL_PIVOT) {
		REQUIRE(node->children.size() == 1);
		node = *node->children[0];
	}
	auto &info = node->Cast<LogicalPivot>().bound_pivot;
	REQUIRE(info.pivot_values.size() == 4);
	SECTION("misaligned labels") {
		info.pivot_values[1] = "other";
	}
	SECTION("incompatible group") {
		info.types[0] = LogicalType::VARCHAR;
	}
	SECTION("unresolved input with wrong list type") {
		auto &child = *node->children[0];
		REQUIRE(child.type == LogicalOperatorType::LOGICAL_PROJECTION);
		child.expressions.back() = make_uniq<BoundConstantExpression>(Value::INTEGER(1));
		child.types.clear();
	}
	Memo memo;
	auto version = memo.GetVersion();
	REQUIRE_THROWS_MATCHES(memo.InsertLogicalPlan(std::move(planner.plan)), std::exception,
	                       ExceptionMatches(ExceptionType::NOT_IMPLEMENTED, Catch::Contains("PIVOT")));
	CHECK(memo.GetVersion() == version);
	con.Rollback();
}

TEST_CASE("CBO preserves the recursive domain proof until consumer filters reach the producer",
          "[cbo][cbo_plan_selection][cbo_domain_preparation]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; SET max_execution_time=10000; SET debug_enable_cbo=true;"
	    "SET debug_cbo_budget=300000; CREATE TABLE people AS SELECT i, i IN (3,17,51) AS keep FROM range(1000) t(i)"));
	const string sql = "WITH chosen AS MATERIALIZED (SELECT i FROM people WHERE keep) "
	                   "SELECT sum(q.x) FROM chosen c JOIN (SELECT p.i,r.x FROM people p,LATERAL ("
	                   "WITH RECURSIVE walk(x) USING KEY(x) AS (SELECT p.i UNION SELECT x+1 FROM walk WHERE x<p.i+2)"
	                   "SELECT max(x) AS x FROM walk) r) q ON c.i=q.i";
	CHECK(ComparisonJoinCandidates(con, sql).count(JoinType::SEMI));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	for (auto budget : {idx_t(0), idx_t(300000)}) {
		CAPTURE(budget);
		InstallFixedQuery(con, *prepared, sql, budget);
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {77}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='cte_filter_pusher'"));
	CHECK_FALSE(ComparisonJoinCandidates(con, sql).count(JoinType::SEMI));
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	CHECK_FALSE(ComparisonJoinCandidates(con, sql).count(JoinType::SEMI));
}

TEST_CASE("CBO materializes inputs reused across recursive event schedules",
          "[cbo][cbo_plan_selection][cbo_recursive_delivery]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; SET max_execution_time=10000; SET debug_enable_cbo=true;"
	              "SET debug_cbo_budget=300000; CREATE TABLE steps(delta INTEGER); INSERT INTO steps VALUES (1)"));
	const string sql = "WITH RECURSIVE s AS MATERIALIZED (SELECT delta FROM steps), "
	                   "walk(x) AS (SELECT delta FROM s UNION ALL SELECT x+delta FROM walk CROSS JOIN s WHERE x<4) "
	                   "SELECT sum(x) FROM walk";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	for (auto budget : {idx_t(0), idx_t(300000)}) {
		CAPTURE(budget);
		auto &root = InstallFixedQuery(con, *prepared, sql, budget);
		REQUIRE(root.type == PhysicalOperatorType::CTE);
		REQUIRE_FALSE(root.Cast<PhysicalCTE>().exchange);
		for (idx_t pass = 0; pass < 2; pass++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(CHECK_COLUMN(*result, 0, {10}));
		}
	}
}

TEST_CASE("CBO extracts comparison joins above recursive and materialized readers",
          "[cbo][cbo_plan_selection][cbo_recursive_join_input]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "WITH RECURSIVE edges(here,there) AS (VALUES (0,1),(1,0)), "
	                   "cc(node,comp) USING KEY(node) AS (VALUES (0,0),(1,1) UNION ALL "
	                   "SELECT current.node,changed.comp FROM cc changed,edges edge,recurring.cc current "
	                   "WHERE (edge.here,edge.there)=(current.node,changed.node) AND changed.comp<current.comp) "
	                   "SELECT * FROM cc ORDER BY node";
	REQUIRE(ComparisonJoinCandidates(con, sql).count(JoinType::INNER));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_KEY_JOIN) == 1);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_RECURRING_CTE_SCAN) == 0);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_RECURRING_CTE_SCAN, true) == 1);
	for (idx_t i = 0; i < 2; i++) {
		auto rows = prepared->Execute();
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(CHECK_COLUMN(*rows, 0, {0, 1}));
		REQUIRE(CHECK_COLUMN(*rows, 1, {0, 0}));
	}
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	REQUIRE(ComparisonJoinCandidates(con, sql).empty());
}

TEST_CASE("CBO replays one-to-many partial recursive key probes", "[cbo][cbo_plan_selection][cbo_partial_key]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "WITH RECURSIVE t(a,b,v) USING KEY(a,b) AS (VALUES (1,1,0),(1,2,0),(2,2,0) UNION ALL "
	                   "SELECT n.a,r.b,r.v+1 FROM t n JOIN recurring.t r ON r.a=n.a WHERE n.b=1 AND n.v<1) "
	                   "SELECT v FROM t ORDER BY a,b";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_KEY_JOIN) == 1);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_RECURRING_CTE_SCAN, true) == 1);
	for (idx_t pass = 0; pass < 2; pass++) {
		auto rows = prepared->Execute();
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(CHECK_COLUMN(*rows, 0, {1, 1, 0}));
	}
}

TEST_CASE("CBO extracts recursive probe keys by batch and filters hits by row", "[cbo][cbo_partial_key]") {
	const bool residual = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "WITH RECURSIVE t(a,b,v) USING KEY(a,b) AS (SELECT i,i%4,1 FROM range(4096) r(i) UNION ALL "
	                   "SELECT n.a,r.b,r.v-1 FROM t n JOIN recurring.t r ON r.a=n.a " +
	                   string(residual ? "AND r.b<=n.b " : "") + "WHERE n.v>0) TABLE t";
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CostBasedOptimizerOptions options;
		options.enable_pruning = false;
		CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
		optimizer.OptimizePhysicalSelectionForTesting(
		    std::move(planner.plan), [&](const Memo &, const SearchEngine &engine, const CostContext &) {
			    bool found = false;
			    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
				    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
					    const auto &input = record->input;
					    if (!record->IsExecutable() || record->enforcer ||
					        input.operation != CostOperation::RECURSIVE_KEY_JOIN) {
						    continue;
					    }
					    REQUIRE(input.recursive_partial_key);
					    const auto &probe = input.inputs[0];
					    const auto hits = MaxValue(probe.local_rows, input.output.local_rows);
					    CHECK(input.extra_cpu_work == probe.Batches().chunks + (residual ? hits : 0));
					    found = true;
				    }
			    }
			    REQUIRE(found);
		    });
	}
	con.Commit();
}

TEST_CASE("CBO preserves projected recursive probe and state layouts",
          "[cbo][cbo_plan_selection][cbo_projected_recursive_key]") {
	const auto partial = GENERATE(false, true);
	CAPTURE(partial);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	const string sql = "WITH RECURSIVE t(a,b,v) USING KEY(a,b) AS (VALUES (1,1,0),(1,2,0),(2,2,0) UNION ALL "
	                   "SELECT n.a,r.b,r.v+1 FROM t n JOIN recurring.t r ON r.a=n.a " +
	                   string(partial ? "" : "AND r.b=n.b ") + "WHERE n.b=1 AND n.v<1) SELECT v FROM t ORDER BY a,b";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		idx_t joins = 0;
		std::function<void(LogicalOperator &)> project = [&](LogicalOperator &op) {
			if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
				auto &join = op.Cast<LogicalComparisonJoin>();
				join.left_projection_map = {ProjectionIndex(2), ProjectionIndex(0), ProjectionIndex(1)};
				join.right_projection_map = {ProjectionIndex(2), ProjectionIndex(1)};
				REQUIRE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::RECURSIVE_KEY_JOIN, 2));
				if (!partial) {
					auto &condition = join.conditions.back();
					const auto comparison = condition.GetComparisonType();
					condition.SetComparisonType(ExpressionType::COMPARE_LESSTHAN);
					CHECK_FALSE(
					    NativeAdmission::IsSupported(join, NativePhysicalImplementation::RECURSIVE_KEY_JOIN, 2));
					condition.SetComparisonType(comparison);
				}
				joins++;
			}
			for (auto &child : op.children) {
				project(*child);
			}
		};
		project(*planner.plan);
		REQUIRE(joins == 1);
		planner.plan->ResolveOperatorTypes();
		CostBasedOptimizer optimizer(*planner.binder, *con.context);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = optimizer.Optimize(std::move(planner.plan));
		optional_ptr<const PhysicalRecursiveCTEKeyJoin> probe;
		std::function<void(const PhysicalOperator &)> inspect = [&](const PhysicalOperator &op) {
			if (op.type == PhysicalOperatorType::RECURSIVE_KEY_JOIN) {
				probe = op.Cast<PhysicalRecursiveCTEKeyJoin>();
			}
			for (auto &child : op.children) {
				inspect(child);
			}
		};
		inspect(owner.physical_plan->Root());
		REQUIRE(probe);
		CHECK(probe->Layout().IsPartial() == partial);
		CHECK(probe->Layout().LeftProjectionMap() == vector<idx_t>({2, 0, 1}));
		CHECK(probe->Layout().RightProjectionMap() == vector<idx_t>({2, 1}));
	}
	con.Commit();
	for (idx_t pass = 0; pass < 2; pass++) {
		auto rows = prepared->Execute();
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(CHECK_COLUMN(*rows, 0, {1, partial ? 1 : 0, 0}));
	}
}

TEST_CASE("CBO matches only canonical recursive key normalization", "[cbo][cbo_plan_selection][cbo_normalized_key]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
	for (const auto &predicate : {string("r.label=n.label"), string("upper(r.label)=n.label")}) {
		CAPTURE(predicate);
		const string sql = "WITH RECURSIVE t(label,id,v) USING KEY(label,id,min(v)) AS ("
		                   "SELECT 'a' COLLATE nocase,1,2 UNION SELECT upper(n.label),n.id,r.v-1 "
		                   "FROM t n JOIN recurring.t r ON " +
		                   predicate + " WHERE n.v>0) SELECT v FROM t";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_KEY_JOIN) ==
		        (predicate == "r.label=n.label" ? 1 : 0));
		for (idx_t pass = 0; pass < 2; pass++) {
			auto rows = prepared->Execute();
			REQUIRE_NO_FAIL(*rows);
			REQUIRE(CHECK_COLUMN(*rows, 0, {0}));
		}
	}
}

TEST_CASE("CBO orients a left recurring reader and restores the output layout",
          "[cbo][cbo_plan_selection][cbo_left_recursive_key]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; SET debug_enable_cbo=true; SET debug_cbo_budget=300000; SET max_execution_time=5000"));
	const string sql = "WITH RECURSIVE t(a,b,v) USING KEY(a,b) AS (VALUES (1,1,0),(1,2,0),(2,2,0) UNION ALL "
	                   "SELECT n.a,r.b,r.v+1 FROM recurring.t r JOIN t n ON r.a=n.a WHERE n.b=1 AND n.v<1) "
	                   "SELECT a,b,v FROM t ORDER BY a,b";
	for (auto disabled : {false, true}) {
		CAPTURE(disabled);
		if (disabled) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='build_side_probe_side'"));
		}
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::RECURSIVE_KEY_JOIN) == (disabled ? 0 : 1));
		for (idx_t pass = 0; pass < 2; pass++) {
			auto rows = prepared->Execute();
			REQUIRE_NO_FAIL(*rows);
			REQUIRE(CHECK_COLUMN(*rows, 0, {1, 1, 2}));
			REQUIRE(CHECK_COLUMN(*rows, 1, {1, 2, 2}));
			REQUIRE(CHECK_COLUMN(*rows, 2, {1, 1, 0}));
		}
	}
}

TEST_CASE("CBO replays fixed recursive unions with fresh work tables", "[cbo][cbo_plan_selection][cbo_recursive_cte]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET max_execution_time=10000;"
	                          "CREATE TABLE increments(step VARCHAR); INSERT INTO increments VALUES ('1')"));
	const string recurring =
	    "WITH RECURSIVE t(k) AS (SELECT 1 UNION ALL SELECT n.k+CASE WHEN n.k=2 THEN step::INTEGER ELSE 1 END "
	    "FROM t n JOIN recurring.t r ON n.k=r.k CROSS JOIN increments WHERE n.k<4) SELECT k FROM t ORDER BY k";
	const string domain = "SELECT d.a,d.b,q.* FROM (VALUES (1,3),(1,4),(1,3),(2,4),(1,NULL)) d(a,b), LATERAL (";
	const string keyed_fault =
	    "WITH RECURSIVE t(k,s) USING KEY (k,sum(s)) AS (SELECT 0,1::BIGINT UNION "
	    "SELECT n.k,CASE WHEN r.s=2 THEN step::BIGINT ELSE 1 END FROM t n JOIN recurring.t r USING(k) "
	    "CROSS JOIN increments WHERE r.s<4) SELECT * FROM t";
	const vector<string> queries {
	    "WITH RECURSIVE t(k) AS (SELECT 1 UNION ALL SELECT k+1 FROM t WHERE k<4) SELECT k FROM t ORDER BY k",
	    "WITH RECURSIVE t(k) AS (SELECT 1 UNION SELECT k FROM t) SELECT k FROM t",
	    recurring,
	    "WITH RECURSIVE t(k,s) USING KEY (k, sum(s)) AS (SELECT 0,1::BIGINT UNION "
	    "SELECT n.k,1::BIGINT FROM t n JOIN recurring.t r USING(k) WHERE r.s<4) SELECT * FROM t",
	    "WITH RECURSIVE t(k,s) USING KEY (k, sum(s)) AS (SELECT 0,1::BIGINT UNION ALL "
	    "SELECT n.k,1::BIGINT FROM t n JOIN recurring.t r USING(k) WHERE r.s<4) SELECT * FROM t",
	    "WITH RECURSIVE t(k) USING KEY(k) AS (SELECT 1 UNION SELECT k+1 FROM t WHERE k<4) SELECT * FROM t ORDER BY k",
	    keyed_fault,
	    "WITH RECURSIVE t(label,id,v) USING KEY (label,id,min(v)) AS (SELECT 'a' COLLATE nocase,1,2 UNION "
	    "SELECT upper(n.label),n.id,r.v-1 FROM t n JOIN recurring.t r ON r.label=n.label WHERE n.v>0) SELECT * FROM t "
	    "ORDER BY ALL",
	    "WITH RECURSIVE t(label,id,v) USING KEY (label,id,min(v)) AS (SELECT 'a' COLLATE nocase,1,2 UNION "
	    "SELECT upper(n.label) COLLATE nocase,n.id,r.v-1 FROM t n JOIN recurring.t r ON r.id=n.id WHERE n.v>0) "
	    "SELECT * FROM t ORDER BY ALL",
	    domain + "WITH RECURSIVE t(n) AS (SELECT d.a UNION ALL SELECT n+1 FROM t WHERE n<d.b) SELECT n FROM t) q ORDER "
	             "BY ALL",
	    domain + "WITH RECURSIVE t(k,s) USING KEY(k,sum(s)) AS (SELECT 0,d.a::BIGINT UNION SELECT k,1::BIGINT FROM t "
	             "WHERE s<d.b) SELECT * FROM t) q ORDER BY ALL",
	    domain + "WITH RECURSIVE t(n) USING KEY(n) AS (SELECT d.a UNION ALL SELECT n+1 FROM t WHERE n<d.b AND NOT "
	             "EXISTS (SELECT 1 FROM recurring.t r WHERE r.n=d.b)) SELECT * FROM t) q ORDER BY ALL"};
	for (auto &sql : queries) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(*fixed, PhysicalOperatorType::RECURSIVE_CTE) == 1);
		REQUIRE(SelectedPhysicalCount(*fixed, PhysicalOperatorType::RECURSIVE_CTE_SCAN) == 1);
		if (sql.find("recurring.t") != string::npos) {
			REQUIRE(SelectedPhysicalCount(*fixed, PhysicalOperatorType::RECURSIVE_RECURRING_CTE_SCAN, true) == 1);
		}
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			if (sql == recurring || sql == keyed_fault) {
				REQUIRE_NO_FAIL(con.Query("UPDATE increments SET step='bad'"));
				auto failed = prepared->Execute();
				REQUIRE(failed->HasError());
				REQUIRE(failed->GetErrorObject().Type() == ExceptionType::CONVERSION);
				REQUIRE(&ClientData::Get(*con.context)
				             .prepared_statements.at(Identifier(prepared->GetName()))
				             ->physical_plan->Root() == fixed.get());
				REQUIRE_NO_FAIL(con.Query("UPDATE increments SET step='1'"));
			}
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			REQUIRE(&owner.physical_plan->Root() == fixed.get());
			REQUIRE(result->Equals(repeat ? *replay : *expected));
		}
	}
}

TEST_CASE("CBO builds scoped raw Delim joins from selected producer statistics",
          "[cbo][cbo_plan_selection][cbo_delim]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; SET delim_join_as_cte=false; SET disabled_optimizers='deliminator';"
	              "CREATE TABLE parent(k INTEGER); INSERT INTO parent VALUES (1),(1),(2),(NULL);"
	              "CREATE TABLE detail(k INTEGER,v INTEGER); INSERT INTO detail VALUES (1,3),(1,4),(NULL,6)"));
	const string lateral =
	    "SELECT p.k,x.v FROM parent p LEFT JOIN LATERAL (SELECT v FROM detail d WHERE d.k=p.k) x ON true ORDER BY ALL";
	const string multi = "SELECT p.k,x.v FROM parent p LEFT JOIN LATERAL (SELECT v FROM detail d WHERE d.k=p.k UNION "
	                     "ALL SELECT v+1 FROM detail d WHERE d.k=p.k) x ON true ORDER BY ALL";
	const string table_function = "SELECT p.k,r.i FROM parent p LEFT JOIN LATERAL range(p.k) r(i) ON true ORDER BY ALL";
	const vector<string> queries {
	    "SELECT p.k,(SELECT max(d.v) FROM detail d WHERE d.k IS NOT DISTINCT FROM p.k) FROM parent p ORDER BY ALL",
	    "SELECT p.k, EXISTS(SELECT 1 FROM detail d WHERE d.k=p.k) FROM parent p ORDER BY ALL",
	    "SELECT p.k,p.k IN (SELECT d.v FROM detail d WHERE d.k=p.k) FROM parent p ORDER BY ALL",
	    lateral,
	    multi,
	    table_function,
	    "SELECT p.k,EXISTS(SELECT 1 FROM detail d WHERE d.k=p.k AND EXISTS(SELECT 1 FROM parent z WHERE z.k=d.k)) FROM "
	    "parent p ORDER BY ALL"};
	auto run = [&](const string &sql, bool flip) {
		CAPTURE(flip);
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> fixed;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			if (flip) {
				auto &root = *planner.plan;
				root.ResolveOperatorTypes();
				auto &join = root.children.at(0)->children.at(0)->Cast<LogicalComparisonJoin>();
				REQUIRE(join.type == LogicalOperatorType::LOGICAL_DELIM_JOIN);
				join.children[0]->SetEstimatedCardinality(4);
				join.children[1]->SetEstimatedCardinality(8192);
				BuildProbeSideOptimizer rule(*con.context, root);
				rule.VisitOperator(root);
				REQUIRE(join.delim_flipped);
			}
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			REQUIRE(optimizer.GetInfo().had_incumbent);
			REQUIRE(SelectedPhysicalCount(physical->Root(), flip ? PhysicalOperatorType::RIGHT_DELIM_JOIN
			                                                     : PhysicalOperatorType::LEFT_DELIM_JOIN) >= 1);
			if (sql == multi) {
				REQUIRE(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::DELIM_SCAN, true) == 2);
			}
			if (sql == table_function) {
				REQUIRE(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::INOUT_FUNCTION, true) == 1);
			}
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			fixed = owner.physical_plan->Root();
		}
		con.Commit();
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			REQUIRE(&owner.physical_plan->Root() == fixed.get());
			REQUIRE(result->Equals(repeat ? *replay : *expected));
		}
	};
	run(lateral, true);
	for (auto &sql : queries) {
		run(sql, false);
	}

	con.BeginTransaction();
	{
		LogicalDelimGet orphan(TableIndex(91), {LogicalType::INTEGER});
		CHECK_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, orphan));
	}
	con.Commit();
}

TEST_CASE("CBO simplifies filtered EXISTS after removing the Delim owner", "[cbo][cbo_delim_mark]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET delim_join_as_cte=false; SET debug_enable_cbo=true;"
	                          "SET debug_cbo_budget=300000; CREATE TABLE parent(k INTEGER);"
	                          "INSERT INTO parent VALUES (1),(1),(2),(NULL); CREATE TABLE detail(k INTEGER);"
	                          "INSERT INTO detail VALUES (1),(1),(NULL)"));
	for (auto disabled : {string(""), string("deliminator"), string("mark_join_simplifier")}) {
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='" + disabled + "'"));
		for (bool negated : {false, true}) {
			CAPTURE(disabled, negated);
			auto sql = string("SELECT p.k FROM parent p WHERE ") + (negated ? "NOT " : "") +
			           "EXISTS (SELECT 1 FROM detail d WHERE d.k=p.k) ORDER BY p.k NULLS LAST";
			auto joins = ComparisonJoinCandidates(con, sql);
			CHECK(bool(joins.count(JoinType::MARK)) == (disabled != "deliminator"));
			CHECK(bool(joins.count(JoinType::SEMI)) == (disabled.empty() && !negated));
			CHECK(bool(joins.count(JoinType::ANTI)) == (disabled.empty() && negated));
			auto prepared = con.Prepare(sql);
			REQUIRE_FALSE(prepared->HasError());
			InstallFixedQuery(con, *prepared, sql);
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			if (negated) {
				REQUIRE(CHECK_COLUMN(*result, 0, {2, Value()}));
			} else {
				REQUIRE(CHECK_COLUMN(*result, 0, {1, 1}));
			}
		}
	}
	REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	const string quantified = "SELECT p.k FROM parent p WHERE p.k NOT IN "
	                          "(SELECT NULL::INTEGER FROM detail d WHERE d.k=p.k) ORDER BY p.k NULLS LAST";
	auto joins = ComparisonJoinCandidates(con, quantified);
	REQUIRE(joins.count(JoinType::MARK));
	CHECK_FALSE(joins.count(JoinType::ANTI));
	auto prepared = con.Prepare(quantified);
	REQUIRE_FALSE(prepared->HasError());
	InstallFixedQuery(con, *prepared, quantified);
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(CHECK_COLUMN(*result, 0, {2, Value()}));
}

TEST_CASE("CBO compares Delim elimination with the original owner", "[cbo][cbo_plan_selection][cbo_delim]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; SET delim_join_as_cte=false;"
	              "CREATE TABLE parent(k INTEGER); INSERT INTO parent VALUES (1),(1),(2),(NULL);"
	              "CREATE TABLE detail(k INTEGER,v INTEGER); INSERT INTO detail VALUES (1,3),(1,4),(NULL,6)"));
	auto check = [&](const string &input, bool eliminate) {
		CAPTURE(input, eliminate);
		const auto sql = "SELECT p.k,x.v FROM parent p LEFT JOIN LATERAL (" + input + ") x ON true ORDER BY ALL";
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			auto &info = optimizer.GetInfo();
			CAPTURE(info.logical_candidates, info.join_candidates, info.incumbent_cost, info.selected_cost);
			REQUIRE(info.had_incumbent);
			CHECK((info.selected_join_alternatives > 0) == eliminate);
			if (eliminate) {
				CHECK(info.selected_cost < info.incumbent_cost);
				CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::LEFT_DELIM_JOIN) == 0);
				CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_JOIN) == 1);
			} else {
				CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::LEFT_DELIM_JOIN) == 1);
			}
		}
		con.Commit();
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		CHECK(result->Equals(*expected));
	};
	const string equality = "SELECT v FROM detail d WHERE d.k=p.k";
	check(equality, true);
	check("SELECT v FROM detail d WHERE d.k IS NOT DISTINCT FROM p.k", true);
	check(equality + " UNION ALL " + equality, true);
	check("SELECT v+1 AS v FROM detail d WHERE d.k=p.k", false);
	REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
	check(equality, false);
}

TEST_CASE("CBO replays sorted ASOF with one range key", "[cbo][cbo_plan_selection][cbo_asof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET asof_loop_join_threshold=0;"
	                          "CREATE TABLE ap(k INTEGER, t INTEGER, payload INTEGER); INSERT INTO ap VALUES "
	                          "(1,1,20),(1,2,30),(NULL,2,40),(2,NULL,50);"
	                          "CREATE TABLE ab(j INTEGER, u INTEGER, v INTEGER); INSERT INTO ab VALUES "
	                          "(1,1,5),(1,1,5),(1,3,6),(NULL,2,7),(2,NULL,8)"));
	for (auto clause : {"ASOF LEFT JOIN ab ON sign(k) IS NOT DISTINCT FROM sign(j) AND t::BIGINT>=u::BIGINT",
	                    "ASOF JOIN ab ON k=j AND t>=u", "ASOF LEFT JOIN ab ON k IS NOT DISTINCT FROM j AND t>u",
	                    "ASOF RIGHT JOIN ab ON k=j AND t<=u", "ASOF FULL JOIN ab ON k=j AND t<u"}) {
		if (StringUtil::Contains(clause, "RIGHT") || StringUtil::Contains(clause, "FULL")) {
			REQUIRE_NO_FAIL(con.Query("RESET asof_loop_join_threshold"));
		}
		auto sql = string("SELECT payload,v FROM ap ") + clause + " ORDER BY payload,v";
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			CHECK(optimizer.GetInfo().had_incumbent);
			CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::ASOF_JOIN) == 1);
		}
		con.Commit();
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		InstallFixedQuery(con, *prepared, sql, 300000);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Equals(repeat ? *replay : *expected));
		}
	}
	REQUIRE_NO_FAIL(con.Query("SET asof_loop_join_threshold=0; SET debug_asof_iejoin=true"));
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT * FROM ap ASOF JOIN ab ON t>=u");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CHECK_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	}
	con.Commit();
}

TEST_CASE("Sorted ASOF restarts on the right after a failed probe", "[cbo][cbo_asof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET asof_loop_join_threshold=0;"
	                          "CREATE SEQUENCE attempts; CREATE TABLE quotes(k INTEGER, u INTEGER);"
	                          "INSERT INTO quotes VALUES (1,2),(1,4),(2,3)"));
	const string sql = "SELECT t,u FROM (SELECT 1 k, CASE WHEN nextval('attempts')=1 THEN error('failed probe') "
	                   "ELSE 3 END t) p ASOF LEFT JOIN quotes q ON p.k=q.k AND p.t>=q.u";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &root = InstallFixedQuery(con, *prepared, sql, 300000);
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::ASOF_JOIN) == 1);
	auto failed = prepared->Execute();
	REQUIRE(failed->HasError());
	REQUIRE(StringUtil::Contains(failed->GetError(), "failed probe"));
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(CHECK_COLUMN(*result, 0, {3}));
		CHECK(CHECK_COLUMN(*result, 1, {2}));
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		CHECK(&owner.physical_plan->Root() == &root);
	}
}

TEST_CASE("CBO charges ASOF expression keys on the selected inputs", "[cbo][cbo_asof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true; SET asof_loop_join_threshold=64;"
	                          "CREATE TABLE ap AS SELECT i t FROM range(3) a(i);"
	                          "CREATE TABLE ab AS SELECT i u FROM range(1024) a(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT * FROM ap ASOF JOIN ab ON t::HUGEINT>=u::HUGEINT");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	CostBasedOptimizerOptions options;
	options.enable_pruning = false;
	CostBasedOptimizer optimizer(*planner.binder, *con.context, options);
	auto selected = optimizer.OptimizePhysicalSelectionForTesting(
	    std::move(planner.plan), [&](const Memo &memo, const SearchEngine &engine, const CostContext &) {
		    bool sorted = false, loop = false;
		    for (idx_t i = 0; i < engine.GetContextCount(); i++) {
			    for (auto &record : engine.GetOptimizationContext(OptimizationContextId(i)).cost_contexts) {
				    auto &input = record->input;
				    if (!record->IsExecutable() || record->enforcer ||
				        (input.operation != CostOperation::ASOF_JOIN &&
				         input.operation != CostOperation::ASOF_LOOP_JOIN)) {
					    continue;
				    }
				    const auto &definition = memo.GetPhysicalExpression(record->physical_expression).op;
				    REQUIRE(definition);
				    REQUIRE(definition->CostModel());
				    const idx_t build = input.operation == CostOperation::ASOF_LOOP_JOIN ? 0 : 1;
				    CHECK(definition->Role(build) == cbo::InputRole::BUILD);
				    CHECK(definition->Role(1 - build) == cbo::InputRole::PROBE);
				    CHECK(input.build_child == build);
				    CHECK(definition->ChildOptimizationOrder() == vector<idx_t> {build, 1 - build});
				    auto left = input.inputs.at(0).local_rows;
				    auto right = input.inputs.at(1).local_rows;
				    auto keys = 2 * (left + right);
				    if (input.operation == CostOperation::ASOF_JOIN) {
					    sorted = true;
					    CHECK(input.extra_cpu_work == keys);
				    } else {
					    loop = true;
					    CHECK(input.extra_cpu_work == keys + left * right);
				    }
			    }
		    }
		    CHECK(sorted);
		    CHECK(loop);
	    });
	REQUIRE(selected.root);
	con.Rollback();
}

TEST_CASE("CBO rejects observable ASOF comparison keys", "[cbo][cbo_asof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; CREATE TABLE ap(t INTEGER); CREATE TABLE ab(u INTEGER)"));
	con.BeginTransaction();
	for (auto key : {"t::TINYINT >= u::TINYINT", "t >= __internal_barrier(u)", "t + random() >= u"}) {
		CAPTURE(key);
		Parser parser(*con.context);
		parser.ParseQuery(string("SELECT * FROM ap ASOF JOIN ab ON ") + key);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		CHECK_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
	}
	con.Rollback();
}

TEST_CASE("CBO prices an inverse ASOF loop with frozen row number and aggregates",
          "[cbo][cbo_plan_selection][cbo_asof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET asof_loop_join_threshold=64;"
	                          "CREATE TABLE ap AS SELECT i AS t, i%2 AS k, i+1 AS payload FROM range(3) a(i);"
	                          "CREATE TABLE ab AS SELECT i AS u, i%2 AS j, i+5 AS v FROM range(8192) a(i)"));
	REQUIRE_NO_FAIL(con.Query("UPDATE ab SET v=NULL WHERE u=1; INSERT INTO ap VALUES (1,1,2)"));
	struct LoopCase {
		string clause;
		idx_t threshold;
		PhysicalOperatorType expected;
	};
	const vector<LoopCase> cases {
	    {"ASOF JOIN ab ON t>=u", 64, PhysicalOperatorType::NESTED_LOOP_JOIN},
	    {"ASOF LEFT JOIN ab ON sign(k)=sign(j) AND t::HUGEINT>=u::HUGEINT", 64, PhysicalOperatorType::NESTED_LOOP_JOIN},
	    {"ASOF LEFT JOIN ab ON k=j AND t<u", 64, PhysicalOperatorType::NESTED_LOOP_JOIN},
	    {"ASOF JOIN ab ON t>=u", 4, PhysicalOperatorType::ASOF_JOIN},
	    {"ASOF LEFT JOIN ab ON t>=u AND (k=j OR v=5)", 0, PhysicalOperatorType::NESTED_LOOP_JOIN}};
	for (auto &entry : cases) {
		REQUIRE_NO_FAIL(con.Query("SET asof_loop_join_threshold=" + to_string(entry.threshold)));
		auto sql = string("SELECT payload,v FROM ap ") + entry.clause + " ORDER BY payload,v";
		CAPTURE(sql, entry.threshold);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			CHECK(optimizer.GetInfo().had_incumbent);
			CHECK(SelectedPhysicalCount(physical->Root(), entry.expected) == 1);
			if (entry.expected == PhysicalOperatorType::NESTED_LOOP_JOIN) {
				CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::STREAMING_WINDOW) == 1);
				CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_GROUP_BY) == 1);
			}
		}
		con.Commit();
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		InstallFixedQuery(con, *prepared, sql, 300000);
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Equals(repeat ? *replay : *expected));
		}
	}
	REQUIRE_NO_FAIL(con.Query("SET asof_loop_join_threshold=64"));
	auto output = con.Query("SELECT payload,v FROM ap ASOF JOIN ab ON t>=u ORDER BY payload,v");
	REQUIRE_NO_FAIL(*output);
	REQUIRE(CHECK_COLUMN(output, 1, {Value::BIGINT(5), Value(), Value(), Value::BIGINT(7)}));
	REQUIRE_NO_FAIL(con.Query("SET asof_loop_join_threshold=0"));
	auto filtered =
	    con.Query("SELECT payload,v FROM ap ASOF LEFT JOIN ab ON t>=u AND (k<>j OR v=5) ORDER BY payload,v");
	REQUIRE_NO_FAIL(*filtered);
	REQUIRE(CHECK_COLUMN(filtered, 1, {Value::BIGINT(5), Value::BIGINT(5), Value::BIGINT(5), Value()}));
}

TEST_CASE("ASOF existence joins bind as ordinary comparisons and reject synthetic ASOF marks",
          "[cbo][cbo_plan_selection][cbo_asof]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; SET debug_enable_cbo=true;"
	              "CREATE TABLE probes(t INTEGER, k INTEGER); INSERT INTO probes VALUES(1,1),(2,1),(NULL,1),(3,2);"
	              "CREATE TABLE quotes(u INTEGER, j INTEGER); INSERT INTO quotes VALUES(2,1),(2,1),(NULL,2)"));
	for (auto type : {JoinType::SEMI, JoinType::ANTI}) {
		const auto semi = type == JoinType::SEMI;
		auto sql = string("SELECT t FROM probes ASOF ") + (semi ? "SEMI" : "ANTI") + " JOIN quotes ON k=j AND t>=u";
		CAPTURE(sql);
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(planner.plan->children.size() == 1);
			auto &join = *planner.plan->children[0];
			REQUIRE(join.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN);
			CHECK(join.Cast<LogicalComparisonJoin>().join_type == type);
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::ASOF_JOIN) == 0);
		}
		con.Commit();
		auto result = con.Query(sql + " ORDER BY t NULLS LAST");
		REQUIRE_NO_FAIL(*result);
		if (semi) {
			CHECK(CHECK_COLUMN(result, 0, {2}));
		} else {
			CHECK(CHECK_COLUMN(result, 0, {Value::INTEGER(1), Value::INTEGER(3), Value()}));
		}
	}
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT * FROM probes ASOF JOIN quotes ON t>=u");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &join = planner.plan->children.at(0)->Cast<LogicalComparisonJoin>();
		REQUIRE(join.type == LogicalOperatorType::LOGICAL_ASOF_JOIN);
		REQUIRE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::ASOF_JOIN, 2));
		join.join_type = JoinType::MARK;
		CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::ASOF_JOIN, 2));
		CHECK_FALSE(NativeAdmission::IsSupported(join, NativePhysicalImplementation::ASOF_LOOP_JOIN, 2));
	}
	con.Commit();
}

TEST_CASE("CBO fixes positional scans and buffered joins before execution",
          "[cbo][cbo_plan_selection][cbo_positional]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pl AS SELECT i FROM range(4097) t(i);"
	                          "CREATE TABLE pr AS SELECT j FROM range(2051) t(j);"
	                          "CREATE TABLE pe(k BIGINT)"));
	using Op = PhysicalOperatorType;
	struct PositionalCase {
		string sql;
		Op expected;
		bool disable_pushdown = false;
	};
	const vector<PositionalCase> cases {
	    {"SELECT * FROM pl POSITIONAL JOIN pr", Op::POSITIONAL_SCAN},
	    {"SELECT * FROM pe POSITIONAL JOIN pr", Op::POSITIONAL_SCAN},
	    {"SELECT * FROM pl POSITIONAL JOIN pe", Op::POSITIONAL_SCAN},
	    {"SELECT * FROM pl POSITIONAL JOIN pr POSITIONAL JOIN pe", Op::POSITIONAL_SCAN},
	    {"SELECT * FROM pl POSITIONAL JOIN (SELECT j,42 AS c FROM pr) t", Op::POSITIONAL_SCAN},
	    {"SELECT * FROM (SELECT * FROM pl ORDER BY i DESC) t POSITIONAL JOIN pr", Op::POSITIONAL_JOIN},
	    {"SELECT * FROM pe POSITIONAL JOIN (SELECT * FROM pr ORDER BY j DESC) t", Op::POSITIONAL_JOIN},
	    {"SELECT * FROM pl POSITIONAL JOIN (SELECT * FROM pr WHERE j%2=1) t", Op::POSITIONAL_SCAN},
	    {"SELECT * FROM pl POSITIONAL JOIN (SELECT * FROM pr WHERE j%2=1) t", Op::POSITIONAL_JOIN, true}};
	for (auto &entry : cases) {
		auto &sql = entry.sql;
		CAPTURE(sql, entry.disable_pushdown);
		if (entry.disable_pushdown) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='filter_pushdown'"));
		}
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			CHECK(optimizer.GetInfo().had_incumbent);
			CHECK(SelectedPhysicalCount(physical->Root(), entry.expected) == 1);
		}
		con.Commit();
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Equals(repeat ? *replay : *expected));
		}
		if (entry.disable_pushdown) {
			REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
		}
	}
}

TEST_CASE("CBO compares native disjunctive branches with the unsplit join",
          "[cbo][cbo_plan_selection][cbo_disjunctive]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true;"
	                          "CREATE TABLE l AS SELECT i::INTEGER AS i,(i+1)::INTEGER AS j FROM range(4096) t(i);"
	                          "CREATE TABLE r AS SELECT * FROM l"));
	const string sql = "SELECT count(*) FROM l LEFT JOIN r ON l.i=r.i OR l.j=r.j";
	for (bool disabled : {false, true}) {
		CAPTURE(disabled);
		if (disabled) {
			REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='disjunctive_join_rewriter'"));
		}
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan) == disabled);
			CostBasedOptimizer optimizer(*planner.binder, *con.context);
			auto physical = optimizer.Optimize(std::move(planner.plan));
			auto &info = optimizer.GetInfo();
			CAPTURE(info.optional_work, info.logical_candidates, info.incumbent_cost, info.selected_cost);
			CHECK(info.had_incumbent);
			CHECK((info.join_candidates > 0) == !disabled);
			CHECK((info.selected_join_alternatives > 0) == !disabled);
			CHECK((info.selected_cost < info.incumbent_cost) == !disabled);
			CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::CTE) == (disabled ? 0 : 2));
			CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::CTE_SCAN) == (disabled ? 0 : 7));
			CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::HASH_JOIN) == (disabled ? 0 : 4));
			CHECK(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::BLOCKWISE_NL_JOIN) ==
			      (disabled ? 1 : 0));
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = std::move(physical);
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
		}
		con.Commit();
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(CHECK_COLUMN(result, 0, {4096}));
		}
	}
}

TEST_CASE("CBO preserves payloads for normalized hash keys", "[cbo][cbo_plan_selection][cbo_blockwise]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE left_names(k VARCHAR, n INTEGER); CREATE TABLE right_names(k VARCHAR, n INTEGER); "
	    "INSERT INTO left_names VALUES ('a',1),('A',2),('b',3),(NULL,4); INSERT INTO right_names VALUES "
	    "('A',1),('B',2),('C',3),(NULL,4)"));
	const string sql = "SELECT l.k,l.n,r.k,r.n FROM left_names l FULL JOIN right_names r ON l.k COLLATE nocase IS NOT "
	                   "DISTINCT FROM r.k ORDER BY l.n,r.n";
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->RowCount() == 5);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::HASH_JOIN) == 1);
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Equals(*expected));
}

TEST_CASE("CBO binds blockwise and hash residual predicates against both full inputs",
          "[cbo][cbo_plan_selection][cbo_blockwise]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE bl(i INTEGER, j INTEGER); CREATE TABLE br(k INTEGER, v INTEGER); "
	              "INSERT INTO bl VALUES (1,10),(1,10),(2,NULL),(NULL,12),(7,40); "
	              "INSERT INTO br VALUES (1,11),(2,10),(4,NULL),(NULL,12)"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery("SELECT a.i,b.v FROM bl a LEFT JOIN br b ON a.i=b.k OR least(a.i,a.j)=b.v");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		REQUIRE_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		REQUIRE_NO_FAIL(con.Query("SET disabled_optimizers='disjunctive_join_rewriter'"));
		REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		REQUIRE_NO_FAIL(con.Query("RESET disabled_optimizers"));
	}
	for (const auto &key : vector<string> {"a.i::TINYINT", "a.i+random()", "__internal_barrier(a.i)"}) {
		CAPTURE(key);
		for (auto comparison : {"=", "<", "<>", "IS DISTINCT FROM"}) {
			Parser parser(*con.context);
			parser.ParseQuery("SELECT * FROM bl a LEFT JOIN br b ON " + key + " " + comparison + " b.k");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE_FALSE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		}
	}
	con.Commit();
	using Type = LogicalOperatorType;
	struct JoinCase {
		string sql;
		Type logical;
		bool hash = false;
		idx_t left_nodes = 1;
		idx_t right_nodes = 1;
	};
	const vector<JoinCase> cases {
	    {"SELECT a.i,b.v FROM bl a FULL JOIN br b ON a.i::BIGINT=b.k::BIGINT ORDER BY ALL",
	     Type::LOGICAL_COMPARISON_JOIN, true, 2, 2},
	    {"SELECT a.i,b.v FROM bl a LEFT JOIN br b ON sign(a.i)::INTEGER=b.k AND (a.j<>b.v OR a.j IS NULL OR b.v IS "
	     "NULL) ORDER "
	     "BY ALL",
	     Type::LOGICAL_COMPARISON_JOIN, true, 3, 1},
	    {"SELECT a.i,b.v FROM bl a LEFT JOIN br b ON a.i IS NOT DISTINCT FROM sign(b.k)::INTEGER ORDER BY ALL",
	     Type::LOGICAL_COMPARISON_JOIN, true, 1, 3},
	    {"SELECT a.i,b.v FROM bl a LEFT JOIN br b ON a.i=b.k AND (a.j<>b.v OR a.j IS NULL OR b.v IS NULL) ORDER BY ALL",
	     Type::LOGICAL_COMPARISON_JOIN, true},
	    {"SELECT a.i,b.v FROM bl a FULL JOIN br b ON a.i IS NOT DISTINCT FROM b.k AND abs(a.j-b.v)<2 ORDER BY ALL",
	     Type::LOGICAL_COMPARISON_JOIN, true},
	    {"SELECT a.j FROM bl a ANTI JOIN br b ON a.i=b.k AND abs(a.j-b.v)<2 ORDER BY ALL",
	     Type::LOGICAL_COMPARISON_JOIN, true},
	    {"SELECT a.i,b.v FROM bl a LEFT JOIN br b ON a.i=b.k OR a.j<b.v ORDER BY ALL", Type::LOGICAL_ANY_JOIN},
	    {"SELECT a.i FROM bl a SEMI JOIN br b ON a.i=b.k OR a.j=b.v+1 ORDER BY ALL", Type::LOGICAL_ANY_JOIN},
	    {"SELECT a.i,b.v FROM bl a LEFT JOIN br b ON abs(a.i-b.k)<2 ORDER BY ALL", Type::LOGICAL_ANY_JOIN},
	    {"SELECT a.j,b.k FROM bl a FULL JOIN br b ON abs(a.j-b.v)<2 ORDER BY ALL", Type::LOGICAL_ANY_JOIN},
	    {"SELECT a.i FROM bl a SEMI JOIN br b ON abs(a.i-b.k)<2 ORDER BY ALL", Type::LOGICAL_ANY_JOIN},
	    {"SELECT a.j FROM bl a ANTI JOIN br b ON abs(a.i-b.k)<2 ORDER BY ALL", Type::LOGICAL_ANY_JOIN},
	    {"SELECT a.i FROM bl a SEMI JOIN br b ON a.i<b.k AND a.j<>b.v ORDER BY ALL", Type::LOGICAL_COMPARISON_JOIN},
	    {"SELECT a.j FROM bl a ANTI JOIN br b ON a.i>b.k AND a.j<>b.v ORDER BY ALL", Type::LOGICAL_COMPARISON_JOIN}};
	for (auto &entry : cases) {
		auto &sql = entry.sql;
		CAPTURE(sql);
		const auto physical_type =
		    entry.hash ? PhysicalOperatorType::HASH_JOIN : PhysicalOperatorType::BLOCKWISE_NL_JOIN;
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		auto replay = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(*replay);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, 300000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			auto join = result.best;
			while (join->children.size() == 1) {
				join = join->children[0];
			}
			REQUIRE(join->children.size() == 2);
			auto &snapshot = memo.GetOperatorSnapshot(join->expression);
			CHECK(snapshot.GetOperator().type == entry.logical);
			CHECK(join->input.build_child == 1);
			const auto nodes = double(snapshot.GetScalarProperties([]() {}).node_count);
			if (entry.hash) {
				CHECK(provider.GetParameters(*join).implementation == NativePhysicalImplementation::HASH_JOIN);
				REQUIRE(nodes > 2);
				CHECK(join->input.extra_cpu_work ==
				      (entry.left_nodes == 1 ? 1 : 5 * entry.left_nodes) +
				          (entry.right_nodes == 1 ? 1 : 4 * entry.right_nodes) +
				          (nodes - entry.left_nodes - entry.right_nodes) *
				              MinValue(20.0, MaxValue(5.0, join->input.output.local_rows)));
			} else {
				CHECK(provider.GetParameters(*join).implementation == NativePhysicalImplementation::BLOCKWISE_NL_JOIN);
				CHECK(join->input.column_data_block.has_value());
				CHECK(join->input.extra_cpu_work == 5 * 4 * nodes);
			}
			CHECK(join->properties.order.keys.empty());
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget,
				                                                     *planner.binder);
				auto physical = SealAndTranslate(*con.context, std::move(tree));
				CHECK(SelectedPhysicalCount(physical->Root(), physical_type) == 1);
			}
		}
		con.Commit();
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		idx_t calls = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			calls++;
			CHECK(SelectedPhysicalCount(data.physical_plan->Root(), physical_type) == 1);
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Equals(repeat ? *replay : *expected));
		}
		config.get_result_collector = nullptr;
		CHECK(calls == 2);
	}
}

TEST_CASE("CBO prices and constructs single and double range joins",
          "[cbo][cbo_plan_selection][cbo_pwmj][cbo_iejoin]") {
	const bool dual = GENERATE(false, true);
	const bool computed = GENERATE(false, true);
	CAPTURE(dual, computed);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE pm_small AS SELECT i AS k,i+2 AS e FROM range(2) t(i); "
	                          "CREATE TABLE pm_large AS SELECT i AS k,i+2 AS e FROM range(256) t(i)"));
	con.BeginTransaction();
	for (bool large : {false, true}) {
		const string table = large ? "pm_large" : "pm_small";
		for (bool pruning : {false, true}) {
			Memo memo;
			shared_ptr<Binder> binder;
			const string key = computed ? "sign(a.k)::BIGINT" : "a.k";
			auto root = BindSelectedQuery(con, memo,
			                              "SELECT a.k,b.k FROM " + table + " a JOIN " + table + " b ON " + key +
			                                  (dual ? " < b.e AND a.e > b.k" : " < b.k"),
			                              binder);
			SearchBudget budget(*con.context, 300000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			const auto &join = SelectedJoin(memo, *result.best);
			using Impl = NativePhysicalImplementation;
			auto expected = large ? (dual ? Impl::IE_JOIN : Impl::PIECEWISE_MERGE_JOIN) : Impl::NESTED_LOOP_JOIN;
			CHECK(provider.GetParameters(join).implementation == expected);
			if (!pruning) {
				unordered_set<Impl> priced;
				for (auto &record : engine.GetOptimizationContext(join.context).cost_contexts) {
					if (record->IsExecutable() && !record->enforcer) {
						const auto &input = record->input;
						const idx_t conditions = dual ? 2 : 1;
						const auto probe_work = computed ? 3 * input.inputs[0].local_rows +
						                                       (conditions - 1) * input.inputs[0].Batches().chunks
						                                 : conditions * input.inputs[0].Batches().chunks;
						CHECK(input.extra_cpu_work == probe_work + conditions * input.inputs[1].Batches().chunks);
						priced.insert(provider.GetParameters(*record).implementation);
						CHECK(record->cost.total >= join.cost.total);
					}
				}
				CHECK(priced.count(Impl::NESTED_LOOP_JOIN) == 1);
				CHECK(priced.count(Impl::PIECEWISE_MERGE_JOIN) == idx_t(!dual || !computed));
				CHECK(priced.count(Impl::HASH_JOIN) == 0);
				CHECK(priced.count(Impl::IE_JOIN) == idx_t(dual));
			}
			auto selected =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			auto physical = SealAndTranslate(*con.context, std::move(selected));
			auto type = large ? (dual ? PhysicalOperatorType::IE_JOIN : PhysicalOperatorType::PIECEWISE_MERGE_JOIN)
			                  : PhysicalOperatorType::NESTED_LOOP_JOIN;
			CHECK((physical->Root().GetSources().size() == 1) == result.best->properties.single_source);
			CHECK(SelectedPhysicalCount(physical->Root(), type) == 1);
		}
	}
	con.Rollback();
}

TEST_CASE("CBO hash joins evaluate mixed comparison keys on the selected inputs", "[cbo][cbo_mixed_hash_keys]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE probe(b BOOLEAN); INSERT INTO probe VALUES(false);"
	                          "CREATE TABLE mixed(k INTEGER, v INTEGER); INSERT INTO mixed VALUES "
	                          "(1,-2),(1,3),(1,NULL),(NULL,1),(NULL,2)"));
	vector<string> queries {"SELECT b FROM probe WHERE (1 IN ((SELECT max(1) WHERE b), 2)) <> b"};
	for (auto comparison : {"<>", "IS DISTINCT FROM", "<", "<=", ">", ">="}) {
		queries.push_back(string("SELECT l.v,r.v FROM mixed l JOIN mixed r ON l.k IS NOT DISTINCT FROM r.k AND "
		                         "sign(l.v)::INTEGER ") +
		                  comparison + " sign(r.v)::INTEGER ORDER BY ALL");
	}
	for (auto &sql : queries) {
		CAPTURE(sql);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true; SET debug_cbo_budget=300000"));
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		auto &fixed = InstallFixedQuery(con, *prepared, sql);
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::HASH_JOIN) > 0);
		auto actual = prepared->Execute();
		REQUIRE_NO_FAIL(*actual);
		REQUIRE(actual->Equals(*expected));
	}
}

TEST_CASE("CBO nested loop evaluates computed range keys on their own inputs", "[cbo][cbo_pwmj]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE small_l(k INTEGER); INSERT INTO small_l VALUES (-2),(3),(NULL); "
	              "CREATE TABLE small_r(k INTEGER); INSERT INTO small_r VALUES (0),(2)"));
	const auto comparison = GENERATE("<", "<>", "IS DISTINCT FROM");
	CAPTURE(comparison);
	const string sql = string("SELECT l.k,r.k FROM small_l l FULL JOIN small_r r ON sign(l.k)::INTEGER ") + comparison +
	                   " r.k ORDER BY ALL";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &fixed = InstallFixedQuery(con, *prepared, sql);
	REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::NESTED_LOOP_JOIN) == 1);
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Equals(*expected));
}

TEST_CASE("CBO range joins execute nullable inputs with a fixed range plan",
          "[cbo][cbo_client][cbo_pwmj][cbo_iejoin]") {
	const auto fixed = GENERATE(false, true);
	CAPTURE(fixed);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET nested_loop_join_threshold=100000; CREATE TABLE pm AS SELECT "
	                          "NULLIF(i%16,0) AS k, i AS id FROM range(128) t(i)"));
	using Op = PhysicalOperatorType;
	const vector<pair<string, Op>> cases {{"a.k < b.k", Op::PIECEWISE_MERGE_JOIN},
	                                      {"sign(a.k)::BIGINT < b.k", Op::PIECEWISE_MERGE_JOIN},
	                                      {"a.k >= sign(b.k)::BIGINT AND a.id <= b.id", Op::IE_JOIN},
	                                      {"a.k <= b.k", Op::PIECEWISE_MERGE_JOIN},
	                                      {"a.k > b.k", Op::PIECEWISE_MERGE_JOIN},
	                                      {"a.k >= b.k", Op::PIECEWISE_MERGE_JOIN},
	                                      {"a.k < b.k AND a.id <> b.id", Op::PIECEWISE_MERGE_JOIN},
	                                      {"a.k < b.k AND a.id > b.id", Op::IE_JOIN},
	                                      {"a.k >= b.k AND a.id <= b.id", Op::IE_JOIN}};
	for (auto &entry : cases) {
		const auto &condition = entry.first;
		const auto algorithm = entry.second;
		for (auto kind : {"INNER", "LEFT", "FULL OUTER"}) {
			const string sql =
			    string("SELECT a.id AS l,b.id AS r FROM pm a ") + kind + " JOIN pm b ON " + condition + " ORDER BY l,r";
			CAPTURE(sql);
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
			auto expected = con.Query(sql);
			auto replay = con.Query(sql);
			REQUIRE_NO_FAIL(*expected);
			REQUIRE_NO_FAIL(*replay);
			REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
			auto prepared = con.Prepare(sql);
			REQUIRE(!prepared->HasError());
			optional_ptr<PhysicalOperator> root;
			if (fixed) {
				root = InstallFixedQuery(con, *prepared, sql, 300000);
			}
			auto &config = ClientConfig::GetConfig(*con.context);
			idx_t calls = 0;
			config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
				calls++;
				if (root) {
					CHECK(&data.physical_plan->Root() == root.get());
				}
				CHECK(SelectedPhysicalCount(data.physical_plan->Root(), algorithm) == 1);
				return PhysicalResultCollector::GetResultCollector(context, data);
			};
			for (idx_t repeat = 0; repeat < 2; repeat++) {
				auto result = prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				REQUIRE(result->Equals(repeat ? *replay : *expected));
			}
			config.get_result_collector = nullptr;
			CHECK(calls == 2);
		}
	}
}

TEST_CASE("CBO full native selection constructs the actual searched join winner", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_one(k INTEGER); INSERT INTO cs_one VALUES(1); "
	                          "CREATE TABLE cs_many(k INTEGER); INSERT INTO cs_many SELECT i FROM range(32) t(i)"));
	con.BeginTransaction();
	bool extracted_non_best_child = false;
	for (auto table : {string("cs_one"), string("cs_many")}) {
		Memo memo;
		shared_ptr<Binder> binder;
		auto root =
		    BindSelectedQuery(con, memo, "SELECT a.k,b.k FROM " + table + " a JOIN " + table + " b ON a.k=b.k", binder);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		const auto &join = SelectedJoin(memo, *result.best);
		auto implementation = provider.GetParameters(join).implementation;
		auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget);
		if (&join != result.best.get()) {
			REQUIRE(tree->children.size() == 1);
		}
		const auto &selected_node = &join == result.best.get() ? *tree : *tree->children[0];
		CHECK(NativeBinding(selected_node).implementation == implementation);
		CHECK(selected_node.selected_cost == join.cost.total);
		REQUIRE(NativeBinding(selected_node).local_operator);
		CHECK(NativeBinding(selected_node).local_operator->children.empty());
		const auto &child_groups = memo.GetChildGroups(join.physical_expression);
		REQUIRE(child_groups.size() == 2);
		REQUIRE(selected_node.children.size() == 2);
		CHECK(selected_node.children[0]->output_bindings != selected_node.children[1]->output_bindings);
		for (idx_t slot = 0; slot < child_groups.size(); slot++) {
			const auto &child = *selected_node.children[slot];
			const auto &expected = memo.GetPhysicalExpression(join.children[slot]->physical_expression);
			CHECK(child.output_bindings == memo.GetOriginalOutputBindings(child_groups[slot]));
			CHECK(child.source_cost_context == join.children[slot]->id.index);
			CHECK(child.selected_cost == join.children[slot]->cost.total);
			CHECK(NativeBinding(child).physical_operator == expected.implementation);
		}
		auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		REQUIRE(selected);
		REQUIRE(selected->output_types == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
		auto physical = SealAndTranslate(*con.context, std::move(selected));
		auto expected = implementation == NativePhysicalImplementation::HASH_JOIN
		                    ? PhysicalOperatorType::HASH_JOIN
		                    : PhysicalOperatorType::NESTED_LOOP_JOIN;
		const auto &root_context = engine.GetOptimizationContext(result.best->context);
		for (const auto &parent : root_context.cost_contexts) {
			if (!parent->IsExecutable() || parent->children.size() != 1 || parent->enforcer) {
				continue;
			}
			const auto &child = parent->children[0];
			const auto &child_context = engine.GetOptimizationContext(child->context);
			if (child_context.best == child) {
				continue;
			}
			REQUIRE(child_context.best);
			auto alternative = NativePlanSelection::ExtractPhysicalTree(memo, root, *parent, provider, budget);
			REQUIRE(alternative->children.size() == 1);
			const auto &physical_child = memo.GetPhysicalExpression(child->physical_expression);
			CHECK(NativeBinding(*alternative->children[0]).physical_operator == physical_child.implementation);
			CHECK(alternative->children[0]->source_cost_context == child->id.index);
			CHECK(alternative->children[0]->source_cost_context != child_context.best->id.index);
			CHECK(alternative->children[0]->selected_cost == child->cost.total);
			extracted_non_best_child = true;
		}
		REQUIRE(SelectedPhysicalCount(physical->Root(), expected) == 1);
		REQUIRE(SelectedPhysicalCount(physical->Root(), expected == PhysicalOperatorType::HASH_JOIN
		                                                    ? PhysicalOperatorType::NESTED_LOOP_JOIN
		                                                    : PhysicalOperatorType::HASH_JOIN) == 0);
	}
	CHECK(extracted_non_best_child);
	con.Rollback();
}

namespace {
struct ScanCompetition : TableFunctionInfo {
	ScanCompetition(double ordinary, double staged, double lookup, double index_bytes, bool available)
	    : ordinary(ordinary), staged(staged), lookup(lookup), index_bytes(index_bytes), available(available) {
	}

	double ordinary;
	double staged;
	double lookup;
	double index_bytes;
	bool available;
	idx_t requests = 0;
	vector<NativePhysicalImplementation> bound;
};

struct CompetingScanPlan : TableScanPlan {
	explicit CompetingScanPlan(NativePhysicalImplementation implementation) : implementation(implementation) {
	}

	void Bind(ClientContext &, LogicalOperator &op) const override {
		auto &get = op.Cast<LogicalGet>();
		REQUIRE(get.table_filters.ColumnFilterCount() == 1);
		get.function.function_info->Cast<ScanCompetition>().bound.push_back(implementation);
	}

	NativePhysicalImplementation implementation;
};

ScanCompetition &ScanFacts(const LogicalGet &get, shared_ptr<TableFunctionInfo> &state) {
	if (!state) {
		state = get.function.function_info;
	}
	REQUIRE(state == get.function.function_info);
	auto &facts = state->Cast<ScanCompetition>();
	facts.requests++;
	return facts;
}

void InstallCompetingScans(LogicalGet &get, const shared_ptr<ScanCompetition> &facts) {
	using Scan = NativePhysicalImplementation;
	get.function.function_info = facts;
	get.function.get_scan_work = [](ClientContext &, const LogicalGet &source, shared_ptr<TableFunctionInfo> &state) {
		auto work = make_uniq<TableScanWork>();
		work->base_gets = ScanFacts(source, state).ordinary;
		return work;
	};
	get.function.get_staged_scan = [](ClientContext &, const LogicalGet &source,
	                                  shared_ptr<TableFunctionInfo> &state) -> shared_ptr<const TableScanPlan> {
		auto plan = make_shared_ptr<CompetingScanPlan>(Scan::STAGED_TABLE_SCAN);
		plan->work.delta_gets = ScanFacts(source, state).staged;
		return plan;
	};
	get.function.get_lookup_scan = [](ClientContext &, const LogicalGet &source,
	                                  shared_ptr<TableFunctionInfo> &state) -> shared_ptr<const TableScanPlan> {
		auto &input = ScanFacts(source, state);
		if (!input.available) {
			return nullptr;
		}
		auto plan = make_shared_ptr<CompetingScanPlan>(Scan::LOOKUP_TABLE_SCAN);
		plan->work.index_gets = input.lookup;
		plan->work.index_bytes = input.index_bytes;
		return plan;
	};
}
} // namespace

TEST_CASE("CBO prices ordinary, staged and lookup scans and binds only the frozen winner",
          "[cbo][cbo_plan_selection][cbo_scan_competition]") {
	using Scan = NativePhysicalImplementation;
	struct Profile {
		double ordinary;
		double staged;
		double lookup;
		double index_bytes;
		bool available;
		Scan expected;
	};
	const Profile profiles[] = {{1, 50, 100, 0, true, Scan::TABLE_SCAN},
	                            {1, 100, 50, 0, true, Scan::TABLE_SCAN},
	                            {50, 1, 100, 0, true, Scan::STAGED_TABLE_SCAN},
	                            {100, 1, 50, 0, true, Scan::STAGED_TABLE_SCAN},
	                            {50, 100, 1, 0, true, Scan::LOOKUP_TABLE_SCAN},
	                            {100, 50, 1, 0, true, Scan::LOOKUP_TABLE_SCAN},
	                            {100, 50, 1, 1024 * 1024, true, Scan::STAGED_TABLE_SCAN},
	                            {100, 50, 1, 0, false, Scan::STAGED_TABLE_SCAN}};
	const auto index = GENERATE(0, 1, 2, 3, 4, 5, 6, 7);
	CAPTURE(index);
	const auto &profile = profiles[index];
	const auto expected = profile.expected;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE scan_choices(k INTEGER); "
	                          "INSERT INTO scan_choices VALUES (NULL), (7), (8), (-7)"));
	const string sql = "SELECT k FROM scan_choices WHERE k = 7";
	double unpruned = 0;
	for (bool pruning : {false, true}) {
		CAPTURE(pruning);
		auto facts = make_shared_ptr<ScanCompetition>(profile.ordinary, profile.staged, profile.lookup,
		                                              profile.index_bytes, profile.available);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		idx_t requests;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_PROJECTION);
			auto &filter = *planner.plan->children.at(0);
			REQUIRE(filter.type == LogicalOperatorType::LOGICAL_FILTER);
			auto source = std::move(filter.children.at(0));
			REQUIRE(source->type == LogicalOperatorType::LOGICAL_GET);
			auto &get = source->Cast<LogicalGet>();
			get.table_filters.PushFilter(ProjectionIndex(0), ExpressionFilter::CreateComparisonFilter(
			                                                     ExpressionType::COMPARE_EQUAL, Value::INTEGER(7)));
			InstallCompetingScans(get, facts);
			source->ResolveOperatorTypes();
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(source));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			REQUIRE_FALSE(budget.IsExhausted());
			unordered_set<Scan> implementations;
			for (auto id : memo.GetGroupExpressions(root)) {
				if (!memo.IsLogicalExpression(id)) {
					const auto &scan = memo.GetPhysicalExpression(id);
					REQUIRE(scan.op);
					REQUIRE(scan.op->CostModel());
					CHECK(scan.op->AcceptsArity(0));
					CHECK_FALSE(scan.op->AcceptsArity(1));
					DerivedProperties local;
					scan.op->DeriveLocalProperties(local);
					if (NativeImplementation(scan.implementation) != Scan::TABLE_SCAN) {
						CHECK_FALSE(local.sample_scan_input);
						CHECK_FALSE(local.filter_scan_input);
					}
					implementations.insert(NativeImplementation(memo.GetPhysicalExpression(id).implementation));
				}
			}
			CHECK(implementations ==
			      unordered_set<Scan> {Scan::TABLE_SCAN, Scan::STAGED_TABLE_SCAN, Scan::LOOKUP_TABLE_SCAN});
			REQUIRE(provider.GetParameters(*result.best).implementation == expected);
			if (pruning) {
				CHECK(result.best->cost.total == unpruned);
			} else {
				unpruned = result.best->cost.total;
				unordered_set<Scan> priced;
				for (auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
					if (candidate->IsExecutable()) {
						const auto kind = provider.GetParameters(*candidate).implementation;
						const auto inserted = priced.insert(kind).second;
						CHECK(inserted);
						const auto gets = kind == Scan::TABLE_SCAN          ? profile.ordinary
						                  : kind == Scan::STAGED_TABLE_SCAN ? profile.staged
						                                                    : profile.lookup;
						const auto bytes = kind == Scan::LOOKUP_TABLE_SCAN ? profile.index_bytes : 0;
						const auto &input = candidate->input;
						REQUIRE(input.scan_work);
						CHECK(candidate->cost.cpu_work == input.output.local_rows + input.extra_cpu_work + gets);
						CHECK(candidate->cost.read_bytes == bytes);
						CHECK(candidate->cost.total == candidate->cost.cpu_work + bytes / 4096.0);
						CHECK(candidate->cost.total >= unpruned);
					}
				}
				CHECK(priced.count(Scan::TABLE_SCAN) == 1);
				CHECK(priced.count(Scan::STAGED_TABLE_SCAN) == 1);
				CHECK(priced.count(Scan::LOOKUP_TABLE_SCAN) == idx_t(facts->available));
			}
			requests = facts->requests;
			REQUIRE(requests >= 3);
			REQUIRE(facts->bound.empty());
			facts->available = false;
			facts->ordinary = 0;
			auto tree =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			REQUIRE(NativeBinding(*tree).implementation == expected);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			selected_root = owner.physical_plan->Root();
			REQUIRE(selected_root->type == PhysicalOperatorType::TABLE_SCAN);
		}
		con.Commit();
		idx_t executions = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			executions++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
			REQUIRE(result->Collection().Count() == 1);
			CHECK(result->Collection().GetValue(0, 0) == Value::INTEGER(7));
		}
		config.get_result_collector = nullptr;
		CHECK(executions == 2);
		CHECK(facts->requests == requests);
		if (expected == Scan::TABLE_SCAN) {
			CHECK(facts->bound.empty());
		} else {
			CHECK(facts->bound == vector<Scan> {expected});
		}
	}
}

TEST_CASE("CBO physical instances retain immutable winners and independent bindings after search",
          "[cbo][cbo_direct_physical_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	cbo::PhysicalPlan first;
	cbo::PhysicalPlan second;
	{
		Memo memo;
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(con, memo, "SELECT i + 1 FROM range(10) t(i) WHERE i > 2", binder);
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, RequiredProperties());
		REQUIRE(result.best);
		first.root = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		second.root = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		cbo::PhysicalExpressionHandle fixed(memo, *result.best);
		REQUIRE(first.root->op.get() == &fixed.Operator());
		REQUIRE(first.root->implementation_version == provider.GetVersion());
	}
	cbo::PhysicalExpressionHandle projection(*first.root);
	REQUIRE(projection.Arity() == 1);
	REQUIRE_THROWS(projection.Descriptor());
	REQUIRE_THROWS(projection.Child(1));
	REQUIRE(&projection.Operator() == second.root->op.get());
	REQUIRE(NativeBinding(projection.Instance()).local_operator.get() !=
	        NativeBinding(*second.root).local_operator.get());
	cbo::PhysicalExpressionHandle filter(projection.Child(0));
	REQUIRE(filter.Arity() == 1);
	cbo::PhysicalExpressionHandle scan(filter.Child(0));
	REQUIRE(scan.Arity() == 0);
	CHECK(NativeImplementation(projection.Operator().family) == NativePhysicalImplementation::PROJECTION);
	CHECK(NativeImplementation(filter.Operator().family) == NativePhysicalImplementation::FILTER);
	CHECK(NativeImplementation(scan.Operator().family) == NativePhysicalImplementation::TABLE_SCAN);
	con.Rollback();
}

TEST_CASE("CBO direct physical extraction preserves the projection and filter above a native scan",
          "[cbo][cbo_plan_selection][cbo_direct_physical_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_filtered(k INTEGER); INSERT INTO cs_filtered VALUES (-1), (2)"));
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	const auto root = BindSelectedQuery(con, memo, "SELECT k + 1 FROM cs_filtered WHERE k > 0", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
	CHECK(NativeBinding(*tree).implementation == NativePhysicalImplementation::PROJECTION);
	REQUIRE(tree->children.size() == 1);
	const auto &filter = *tree->children[0];
	CHECK(NativeBinding(filter).implementation == NativePhysicalImplementation::FILTER);
	REQUIRE(NativeBinding(filter).local_operator);
	CHECK(NativeBinding(filter).local_operator->expressions.size() == 1);
	CHECK(NativeBinding(filter).local_operator->children.empty());
	REQUIRE(filter.children.size() == 1);
	const auto &scan = *filter.children[0];
	CHECK(NativeBinding(scan).implementation == NativePhysicalImplementation::TABLE_SCAN);
	CHECK(scan.children.empty());
	REQUIRE(scan.bound_outputs.size() == 1);
	CHECK(scan.bound_outputs[0] != scan.output_bindings[0]);
	REQUIRE(NativeBinding(scan).local_operator);
	CHECK(NativeBinding(scan).local_operator->Cast<LogicalGet>().bind_data);
	optional_ptr<LogicalOperator> original = *NativeBinding(*tree).local_operator;
	optional_ptr<LogicalOperator> original_child = *NativeBinding(filter).local_operator;
	auto checkpoint = [&]() {
		budget.RecordMandatoryWork();
	};
	tree = NativePlanSelection::WithLogicalView(
	    std::move(tree),
	    [&](LogicalOperator &logical) {
		    CHECK(&logical == original.get());
		    REQUIRE(logical.children.size() == 1);
		    CHECK(logical.children[0].get() == original_child.get());
		    CHECK_FALSE(NativeBinding(filter).local_operator);
		    CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(logical).HasError());
	    },
	    checkpoint);
	CHECK(NativeBinding(*tree).local_operator.get() == original.get());
	CHECK(NativeBinding(filter).local_operator.get() == original_child.get());
	CHECK(NativeBinding(*tree).local_operator->children.empty());
	auto exported = NativePlanSelection::ConsumeLogicalTree(std::move(tree), checkpoint);
	CHECK(exported.get() == original.get());
	REQUIRE(exported->children.size() == 1);
	CHECK(exported->children[0].get() == original_child.get());
	CHECK_FALSE(tree);
	auto malformed = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget);
	CHECK_THROWS_WITH(NativePlanSelection::WithLogicalView(
	                      std::move(malformed), [](LogicalOperator &logical) { logical.children.clear(); }, checkpoint),
	                  Catch::Contains("changed operator structure"));
	CHECK_FALSE(malformed);
	auto throwing = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget);
	CHECK_THROWS_WITH(NativePlanSelection::WithLogicalView(
	                      std::move(throwing),
	                      [](LogicalOperator &) { throw InvalidInputException("native view interruption"); },
	                      checkpoint),
	                  Catch::Contains("native view interruption"));
	CHECK_FALSE(throwing);
	CHECK(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO direct physical extraction expands a shared CostContext for each use",
          "[cbo][cbo_plan_selection][cbo_direct_physical_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	const auto root =
	    BindSelectedQuery(con, memo, "SELECT a.k,b.k FROM (SELECT 1 k) a CROSS JOIN (SELECT 1 k) b", binder);
	auto cross = memo.GetRepresentativeExpressionId(root);
	if (memo.GetOperatorSnapshot(cross).GetOperator().type == LogicalOperatorType::LOGICAL_PROJECTION) {
		const auto &inputs = memo.GetChildGroups(cross);
		REQUIRE(inputs.size() == 1);
		cross = memo.GetRepresentativeExpressionId(inputs[0]);
	}
	REQUIRE(memo.GetOperatorSnapshot(cross).GetOperator().type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT);
	const auto groups = memo.GetChildGroups(cross);
	REQUIRE(groups.size() == 2);
	memo.MergeGroups(groups[0], groups[1], {0});
	REQUIRE(memo.ResolveGroup(groups[0]) == memo.ResolveGroup(groups[1]));
	REQUIRE(memo.GetOriginalOutputBindings(groups[0]) != memo.GetOriginalOutputBindings(groups[1]));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	const auto &selected = best->expression == cross ? *best : *best->children.at(0);
	REQUIRE(selected.expression == cross);
	REQUIRE(selected.children.size() == 2);
	REQUIRE(selected.children[0] == selected.children[1]);
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
	const auto &node = best->expression == cross ? *tree : *tree->children.at(0);
	CHECK(NativeBinding(node).implementation == NativePhysicalImplementation::CROSS_PRODUCT);
	REQUIRE(node.children.size() == 2);
	REQUIRE(node.children[0].get() != node.children[1].get());
	REQUIRE(node.children[0]->bound_outputs.size() == 1);
	REQUIRE(node.children[1]->bound_outputs.size() == 1);
	CHECK(node.children[0]->bound_outputs[0] != node.children[1]->bound_outputs[0]);
	CHECK(node.children[0]->source_cost_context == selected.children[0]->id.index);
	CHECK(node.children[1]->source_cost_context == selected.children[1]->id.index);
	CHECK(node.children[0]->output_bindings == memo.GetOriginalOutputBindings(groups[0]));
	CHECK(node.children[1]->output_bindings == memo.GetOriginalOutputBindings(groups[1]));
	tree = NativePlanSelection::WithLogicalView(
	    std::move(tree),
	    [](LogicalOperator &logical) { CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(logical).HasError()); },
	    [&]() { budget.RecordMandatoryWork(); });
	CHECK_THROWS_WITH(NativePlanSelection::WithLogicalView(
	                      std::move(tree),
	                      [](LogicalOperator &logical) {
		                      auto &cross_product = logical.type == LogicalOperatorType::LOGICAL_CROSS_PRODUCT
		                                                ? logical
		                                                : *logical.children.at(0);
		                      std::swap(cross_product.children[0], cross_product.children[1]);
	                      },
	                      [&]() { budget.RecordMandatoryWork(); }),
	                  Catch::Contains("changed operator structure"));
	CHECK_FALSE(tree);
	con.Rollback();
}

TEST_CASE("CBO direct physical extraction owns the selected zero-budget enforcer and child",
          "[cbo][cbo_plan_selection][cbo_direct_physical_selection]") {
	const auto maximum_depth = GENERATE(idx_t(2), idx_t(3));
	CAPTURE(maximum_depth);
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	unique_ptr<cbo::PhysicalExpression> tree;
	{
		Memo memo(maximum_depth);
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
		SearchBudget budget(*con.context, 0);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
		required.order.scope = PropertyScope::GLOBAL;
		SearchEngine engine(memo, statistics, budget, provider);
		auto best = engine.CreateIncumbent(root, required);
		REQUIRE(best);
		REQUIRE(best->children.size() == 1);
		if (maximum_depth == 2) {
			REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget),
			                    Catch::Contains("extraction limit exceeded"));
			return;
		}
		tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget);
		const auto &selected_child = memo.GetPhysicalExpression(best->children[0]->physical_expression);
		REQUIRE(tree->children.size() == 1);
		CHECK(NativeBinding(*tree->children[0]).physical_operator == selected_child.implementation);
		CHECK(budget.GetConsumedWork() == 0);
		auto pruned = *best;
		pruned.pruned = true;
		pruned.children.clear();
		REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, pruned, provider, budget),
		                    Catch::Contains("Infeasible native selection"));
		auto missing_child = *best;
		missing_child.children[0].reset();
		REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, missing_child, provider, budget),
		                    Catch::Contains("Missing native selection child"));
		auto other_stage = make_shared_ptr<CostContext>(*best->children[0]);
		auto stage_key = make_shared_ptr<OptimizationContextKey>(*other_stage->key);
		stage_key->stage = SearchStageId(best->key->stage.index + 1);
		other_stage->key = std::move(stage_key);
		auto mixed_stage = *best;
		mixed_stage.children[0] = std::move(other_stage);
		REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, mixed_stage, provider, budget),
		                    Catch::Contains("mixes search stages"));
		auto cyclic = make_shared_ptr<CostContext>(*best);
		cyclic->children[0] = cyclic;
		CHECK_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *cyclic, provider, budget),
		                  Catch::Contains("Cyclic native selection"));
		cyclic->children[0].reset();
	}
	CHECK(NativeBinding(*tree).implementation == NativePhysicalImplementation::ORDER);
	CHECK(tree->enforcer);
	CHECK_FALSE(NativeBinding(*tree).local_operator);
	REQUIRE(NativeBinding(*tree).enforced_keys.size() == 1);
	CHECK(tree->output_types == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(NativeBinding(*tree->children[0]).local_operator);
	CHECK(NativeBinding(*tree->children[0]).local_operator->children.empty());
	con.Rollback();
}

TEST_CASE("CBO selected sort enforcer extracts and builds with zero optional quota", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	REQUIRE(best->enforcer);
	auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
	REQUIRE(NativeBinding(*selected).local_operator->type == LogicalOperatorType::LOGICAL_ORDER_BY);
	REQUIRE(budget.GetConsumedWork() == 0);
	auto physical = SealAndTranslate(*con.context, std::move(selected));
	REQUIRE(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::ORDER_BY) == 1);
	con.Rollback();
}

TEST_CASE("CBO extraction rejects a selection registered by another native provider", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession first(*con.context, memo, statistics);
	PhysicalSearchSession other(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = first.GetOutputColumns(root, budget);
	SearchEngine first_engine(memo, statistics, budget, first);
	SearchEngine other_engine(memo, statistics, budget, other);
	auto best = first_engine.CreateIncumbent(root, required);
	REQUIRE(best);
	REQUIRE(other_engine.CreateIncumbent(root, required));
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, other, budget),
	                    Catch::Contains("provider"));
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, other, budget, *binder),
	                    Catch::Contains("provider"));
	con.Rollback();
}

TEST_CASE("CBO selected enforcer and root layout respect typed group aliases", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 7::INTEGER a,'z'::VARCHAR b", binder);
	auto alias = BindSelectedQuery(con, memo, "SELECT 'z'::VARCHAR b,7::INTEGER a", binder);
	memo.MergeGroups(root, alias, {1, 0});
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	required.order.scope = PropertyScope::GLOBAL;
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, alias, *best, provider, budget);
	REQUIRE(tree->op);
	REQUIRE(tree->op->CostModel());
	REQUIRE(tree->op->EnforcedOrder());
	CHECK(*tree->op->EnforcedOrder() == required.order);
	CHECK(best->children.at(0)->key->required.order.keys.empty());
	auto wrong_order = memo.GetPhysicalExpression(best->physical_expression);
	wrong_order.order.keys.front().direction = OrderType::DESCENDING;
	REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(wrong_order, {root}),
	                    Catch::Contains("Invalid physical order enforcement"));
	REQUIRE(tree->enforcer);
	REQUIRE(tree->children.size() == 1);
	CHECK(tree->output_types == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	CHECK(tree->output_bindings == memo.GetOriginalOutputBindings(alias));
	CHECK(tree->children[0]->output_bindings == tree->output_bindings);
	CHECK(tree->children[0]->output_types == tree->output_types);
	auto bound = NativePlanSelection::ExtractPhysicalTree(memo, alias, *best, provider, budget, *binder);
	REQUIRE(bound->layout);
	REQUIRE(bound->output_positions == vector<idx_t> {0, 1});
	REQUIRE(bound->children.size() == 1);
	CHECK(bound->children[0]->enforcer);
	auto exported = NativePlanSelection::ConsumeLogicalTree(std::move(bound), [&]() { budget.RecordMandatoryWork(); });
	CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(*exported).HasError());
	CHECK(exported->types == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	const auto &bound_order = exported->children[0]->Cast<LogicalOrder>();
	CHECK(bound_order.orders[0].expression->GetReturnType() == LogicalType::INTEGER);
	CHECK(bound_order.orders[0].expression->Cast<BoundColumnRefExpression>().Binding() ==
	      bound_order.children[0]->GetColumnBindings()[0]);
	auto selected = NativePlanSelection::ExtractPhysicalTree(memo, alias, *best, provider, budget, *binder);
	REQUIRE(NativeBinding(*selected).local_operator->type == LogicalOperatorType::LOGICAL_PROJECTION);
	REQUIRE(selected->output_types == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	auto physical = SealAndTranslate(*con.context, std::move(selected));
	REQUIRE(physical->Root().GetTypes() == vector<LogicalType> {LogicalType::VARCHAR, LogicalType::INTEGER});
	REQUIRE(SelectedPhysicalCount(physical->Root(), PhysicalOperatorType::ORDER_BY) == 1);
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO logical inspection does not run final native dependency callbacks", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_dependency(k INTEGER)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM cs_dependency");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	reference<LogicalOperator> get(*planner.plan);
	while (get.get().type != LogicalOperatorType::LOGICAL_GET) {
		get = *get.get().children[0];
	}
	get.get().Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
		throw InvalidInputException("selected dependency callback");
	};
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *planner.binder);
	REQUIRE(selected);
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(selected)),
	                    Catch::Contains("selected dependency callback"));
	con.Rollback();
}

TEST_CASE("CBO native selection rejects malformed or stale graphs and preserves cancellation",
          "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto uncosted = *best;
	uncosted.state = CostContextState::UNCOSTED;
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, uncosted, provider, budget),
	                    Catch::Contains("Infeasible native selection"));
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, uncosted, provider, budget, *binder),
	                    Catch::Contains("Infeasible native selection"));
	auto pruned = *best;
	pruned.pruned = true;
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, pruned, provider, budget, *binder),
	                    Catch::Contains("Infeasible native selection"));
	auto missing_parameters = *best;
	missing_parameters.parameters.reset();
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, missing_parameters, provider, budget),
	                    Catch::Contains("Missing or mismatched native implementation parameters"));
	REQUIRE_FALSE(best->children.empty());
	auto foreign_parameters = *best;
	foreign_parameters.parameters = best->children[0]->parameters;
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, foreign_parameters, provider, budget),
	                    Catch::Contains("Missing or mismatched native implementation parameters"));
	auto malformed = *best;
	malformed.children.clear();
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, malformed, provider, budget, *binder),
	                    Catch::Contains("child arity"));
	BindSelectedQuery(con, memo, "SELECT 99 x", binder);
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget),
	                    Catch::Contains("provider"));
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder),
	                    Catch::Contains("provider"));
	con.Interrupt();
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget),
	                    Catch::Contains("Interrupted!"));
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder),
	                    Catch::Contains("Interrupted!"));
	con.Rollback();
}

TEST_CASE("CBO sealed scan filter projection translates once after search and executes repeatedly",
          "[cbo][cbo_direct_physical_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE frozen_input(k INTEGER, v VARCHAR, p INTEGER[]); "
	                          "INSERT INTO frozen_input VALUES (1,'a',[1,NULL]),(-1,'b',[]),(3,NULL,NULL)"));
	const auto wide = GENERATE(false, true);
	CAPTURE(wide);
	string sql = "SELECT p, k+2 AS n, v, p AS repeated FROM frozen_input WHERE k > 0";
	if (wide) {
		for (idx_t i = 0; i < 16; i++) {
			sql += " AND k < " + to_string(4 + i);
		}
	}
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	for (auto allowance : {idx_t(0), idx_t(100000)}) {
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		class TestKernel final : public selfevol::FilterKernel {
		public:
			idx_t Id() const override {
				return 1;
			}
			const char *Implementation() const override {
				return "test";
			}
			std::optional<idx_t> TrySelect(const DataChunk &, SelectionVector &) const override {
				return std::nullopt;
			}
		};
		using Experiment = selfevol::FilterExperiment;
		idx_t bindings = 0;
		const bool priced = allowance != 0;
		if (priced) {
			Experiment::EnableCosting(*con.context, [&]() {
				Experiment::Offer offer = [](const Expression &) {
					return std::make_optional(selfevol::FilterChoice {1, 2, 0.5, 0});
				};
				Experiment::Binder binder = [&](const Expression &) -> unique_ptr<selfevol::FilterKernel> {
					bindings++;
					return make_uniq<TestKernel>();
				};
				return std::make_pair(offer, binder);
			});
		}
		auto active = con.Submit("SELECT * FROM range(8192)");
		REQUIRE_FALSE(active->HasError());
		auto seal = [&]() {
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, allowance);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			cbo::PhysicalPlan plan;
			plan.root =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			return NativePlanSelection::Seal(*con.context, std::move(plan));
		};
		auto sealed = seal();
		if (priced) {
			REQUIRE(bindings == 1);
			Experiment::Disable(*con.context);
		}
		active.reset();
		owner.physical_plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
		REQUIRE_THROWS(CBOPlanTranslator::Translate(*con.context, std::move(sealed)));
		auto &physical = owner.physical_plan->Root();
		CHECK(SelectedPhysicalCount(physical, PhysicalOperatorType::TABLE_SCAN) == 1);
		CHECK(SelectedPhysicalCount(physical, PhysicalOperatorType::FILTER) == 1);
		CHECK(SelectedPhysicalCount(physical, PhysicalOperatorType::PROJECTION) >= 1);
		con.Commit();
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < expected->Collection().Count(); row++) {
				for (idx_t column = 0; column < expected->ColumnCount(); column++) {
					CHECK(Value::NotDistinctFrom(result->Collection().GetValue(column, row),
					                             expected->Collection().GetValue(column, row)));
				}
			}
		}
	}
}

TEST_CASE("CBO searched native graphs execute after Memo and Binder destruction", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cs_exec(k INTEGER,v INTEGER,p INTEGER[]); "
	              "INSERT INTO cs_exec VALUES(1,10,[1,NULL]),(1,20,[]),(2,NULL,NULL),(3,7,[3]),(NULL,9,[NULL]); "
	              "CREATE TABLE cs_dim(k INTEGER); INSERT INTO cs_dim VALUES(1),(1),(2),(3),(NULL)"));
	const vector<string> queries {
	    "SELECT a.k,a.p FROM cs_exec a JOIN cs_dim b ON a.k=b.k ORDER BY a.k,a.p NULLS LAST LIMIT 4",
	    "SELECT a.k,sum(a.v) total FROM cs_exec a JOIN cs_dim b ON a.k=b.k "
	    "WHERE a.k<3 GROUP BY a.k ORDER BY a.k LIMIT 2",
	    "SELECT k,p FROM cs_exec", "SELECT k,p,p p_again FROM cs_exec"};
	for (idx_t query = 0; query < queries.size(); query++) {
		const auto &sql = queries[query];
		CAPTURE(sql);
		const bool enforce = query >= 2;
		auto expected = con.Query(sql + (enforce ? " ORDER BY k DESC NULLS FIRST,p ASC NULLS LAST" : ""));
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, query == 2 ? 0 : 200000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			if (enforce) {
				required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""},
				                       {1, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
				required.order.scope = PropertyScope::GLOBAL;
			}
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			auto selected =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			selected_root = owner.physical_plan->Root();
			if (enforce) {
				REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::ORDER_BY) == 1);
				if (query == 2) {
					REQUIRE(budget.GetConsumedWork() == 0);
				} else {
					REQUIRE_FALSE(result.best->enforcer);
					REQUIRE(result.best->children.size() == 1);
					REQUIRE(result.best->children[0]->enforcer);
				}
			}
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->GetNames() == expected->GetNames());
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				for (idx_t col = 0; col < result->ColumnCount(); col++) {
					REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
					                               expected->Collection().GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO rejected native view changes leave the Memo unchanged", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	auto expression = memo.GetRepresentativeExpressionId(root);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
	auto checkpoint = [&]() {
		budget.RecordMandatoryWork();
	};
	REQUIRE_THROWS_WITH(NativePlanSelection::WithLogicalView(
	                        std::move(selected), [](LogicalOperator &view) { view.children.clear(); }, checkpoint),
	                    Catch::Contains("changed operator structure"));
	REQUIRE(memo.GetOperatorSnapshot(expression).GetOperator().types == vector<LogicalType> {LogicalType::INTEGER});
	auto unchanged = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
	auto physical = SealAndTranslate(*con.context, std::move(unchanged));
	REQUIRE(physical->Root().GetTypes() == vector<LogicalType> {LogicalType::INTEGER});
	REQUIRE(budget.GetConsumedWork() == 0);
	con.Rollback();
}

TEST_CASE("CBO selected collation enforcers execute native string ordering", "[cbo][cbo_plan_selection]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_collation(s VARCHAR); "
	                          "INSERT INTO cs_collation VALUES ('Z'),('a'),('B'),('á'),(NULL),('a')"));
	for (auto collation : {string("nocase"), string("noaccent"), string("nocase.noaccent")}) {
		CAPTURE(collation);
		const string sql = "SELECT s FROM cs_collation";
		auto expected =
		    con.Query(sql + " ORDER BY s COLLATE " + collation + " DESC NULLS FIRST, s COLLATE \"binary\" ASC");
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			SearchBudget budget(*con.context, 0);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			required.order.keys = {{0, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, collation},
			                       {0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, "binary"}};
			required.order.scope = PropertyScope::GLOBAL;
			SearchEngine engine(memo, statistics, budget, provider);
			auto best = engine.CreateIncumbent(root, required);
			REQUIRE(best);
			REQUIRE(best->enforcer);
			REQUIRE(best->properties.order.Satisfies(required.order));
			auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
			REQUIRE(budget.GetConsumedWork() == 0);
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				CAPTURE(row, result->Collection().GetValue(0, row).ToString(),
				        expected->Collection().GetValue(0, row).ToString());
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(0, row),
				                               expected->Collection().GetValue(0, row)));
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO selected enforcers preserve native normalized type ordering", "[cbo][cbo_plan_selection]") {
	const vector<pair<string, string>> inputs {
	    {"INTERVAL", "(INTERVAL '1 month'),(INTERVAL '31 days'),(NULL)"},
	    {"VARCHAR COLLATE nocase", "('B'),('a'),(NULL)"},
	    {"VARCHAR[]", "(['B']),(['a']),(NULL)"},
	    {"TIME WITH TIME ZONE", "(TIMETZ '12:00:00+01:00'),(TIMETZ '11:30:00+00:00'),(NULL)"},
	    {"BIT", "('01'),('1'),('00'),('0'),(NULL)"}};
	for (auto &input : inputs) {
		CAPTURE(input.first);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET default_collation=nocase; CREATE TABLE cs_normalized(v " + input.first +
		                          "); INSERT INTO cs_normalized VALUES " + input.second));
		const string sql = "SELECT v FROM cs_normalized";
		auto expected = con.Query(sql + " ORDER BY v ASC NULLS LAST");
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			SearchBudget budget(*con.context, 0);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
			required.order.scope = PropertyScope::GLOBAL;
			SearchEngine engine(memo, statistics, budget, provider);
			auto best = engine.CreateIncumbent(root, required);
			REQUIRE(best);
			REQUIRE(best->enforcer);
			REQUIRE(best->properties.order.Satisfies(required.order));
			auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *best, provider, budget, *binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
			REQUIRE(budget.GetConsumedWork() == 0);
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				CAPTURE(row, result->Collection().GetValue(0, row).ToString(),
				        expected->Collection().GetValue(0, row).ToString());
				REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(0, row),
				                               expected->Collection().GetValue(0, row)));
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO source proofs match native graphs across blocking and composite recipes", "[cbo][cbo_single_source]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_sources AS SELECT i::INTEGER k FROM range(32) t(i)"));
	struct SourceCase {
		string sql;
		bool single;
	};
	vector<SourceCase> cases {
	    {"SELECT k+1 FROM cs_sources WHERE k>2", true},
	    {"SELECT unnest([k,k+1]) FROM cs_sources", true},
	    {"SELECT a.k FROM cs_sources a,cs_sources b", true},
	    {"SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources", false},
	    {"SELECT a.k FROM (SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) a,cs_sources b", false},
	    {"SELECT unnest([k,k+1]) FROM (SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) t", false},
	    {"(SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) UNION ALL SELECT k FROM cs_sources", false},
	    {"SELECT k FROM cs_sources UNION SELECT k FROM cs_sources", true},
	    {"SELECT a.k,b.k FROM cs_sources a FULL OUTER JOIN cs_sources b ON a.k=b.k", false},
	    {"SELECT k FROM cs_sources EXCEPT ALL SELECT k FROM cs_sources", false},
	    {"SELECT k FROM cs_sources INTERSECT ALL SELECT k FROM cs_sources", false},
	    {"SELECT k FROM cs_sources EXCEPT SELECT k FROM cs_sources", true},
	    {"SELECT count(*) FROM (SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) t", true},
	    {"SELECT * FROM (SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) t ORDER BY k", true},
	    {"SELECT * FROM (SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) t ORDER BY k LIMIT 3", true},
	    {"SELECT * FROM (SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources) t LIMIT 3", false}};
	con.BeginTransaction();
	for (auto &entry : cases) {
		INFO(entry.sql);
		for (auto limit : {idx_t(0), idx_t(200000)}) {
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, entry.sql, binder);
			SearchBudget budget(*con.context, limit);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			CHECK(result.best->properties.single_source == entry.single);
			auto selected =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			REQUIRE(selected->single_source == entry.single);
			auto physical = SealAndTranslate(*con.context, std::move(selected));
			REQUIRE((physical->Root().GetSources().size() == 1) == entry.single);
			if (!limit) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
	}
	con.Rollback();
}

TEST_CASE("CBO single source requests search legal joins and reject forged construction proofs",
          "[cbo][cbo_single_source]") {
	const auto work_limit = GENERATE(idx_t(0), idx_t(200000));
	const auto left_join = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_sources AS SELECT i::INTEGER k FROM range(32) t(i)"));
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo,
	                              "SELECT a.k,b.k FROM cs_sources a " + string(left_join ? "LEFT JOIN" : "JOIN") +
	                                  " cs_sources b ON a.k=b.k",
	                              binder);
	SearchBudget budget(*con.context, work_limit);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto first = engine.Optimize(root, required);
	REQUIRE(first.best);
	required.single_source = true;
	auto single = engine.Optimize(root, required);
	REQUIRE(single.best);
	REQUIRE_FALSE(*first.best->key == *single.best->key);
	REQUIRE(single.best->properties.single_source);
	REQUIRE(provider.GetParameters(SelectedJoin(memo, *single.best)).implementation ==
	        NativePhysicalImplementation::NESTED_LOOP_JOIN);
	auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *single.best, provider, budget, *binder);
	auto physical = SealAndTranslate(*con.context, std::move(selected));
	REQUIRE(physical->Root().GetSources().size() == 1);
	auto forged_join = NativePlanSelection::ExtractPhysicalTree(memo, root, *single.best, provider, budget, *binder);
	bool changed_join = false;
	VisitSelectedFixture(*forged_join, [&](cbo::PhysicalExpression &node) {
		if (NativeBinding(node).implementation == NativePhysicalImplementation::NESTED_LOOP_JOIN) {
			REQUIRE(node.single_source);
			NativeBinding(node).implementation = NativePhysicalImplementation::HASH_JOIN;
			changed_join = true;
		}
	});
	REQUIRE(changed_join);
	REQUIRE_THROWS_WITH(NativePlanSelection::Seal(*con.context, {std::move(forged_join)}),
	                    Catch::Contains("physical operator changed before sealing"));

	auto forged_proof = NativePlanSelection::ExtractPhysicalTree(memo, root, *first.best, provider, budget, *binder);
	bool changed_proof = false;
	VisitSelectedFixture(*forged_proof, [&](cbo::PhysicalExpression &node) {
		if (NativeBinding(node).implementation == NativePhysicalImplementation::HASH_JOIN) {
			REQUIRE_FALSE(node.single_source);
			node.single_source = true;
			changed_proof = true;
		}
	});
	REQUIRE(changed_proof);
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(forged_proof)), Catch::Contains("single source"));

	Memo union_memo;
	auto union_root =
	    BindSelectedQuery(con, union_memo, "SELECT k FROM cs_sources UNION ALL SELECT k FROM cs_sources", binder);
	NativeStatisticsProvider union_statistics(*con.context, union_memo, budget);
	PhysicalSearchSession union_provider(*con.context, union_memo, union_statistics);
	RequiredProperties union_required;
	union_required.columns = union_provider.GetOutputColumns(union_root, budget);
	SearchEngine union_engine(union_memo, union_statistics, budget, union_provider);
	auto union_result = union_engine.Optimize(union_root, union_required);
	REQUIRE(union_result.best);
	auto forged = NativePlanSelection::ExtractPhysicalTree(union_memo, union_root, *union_result.best, union_provider,
	                                                       budget, *binder);
	forged->single_source = true;
	REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(forged)), Catch::Contains("single source"));
	union_required.single_source = true;
	REQUIRE_FALSE(union_engine.Optimize(union_root, union_required).best);
	union_required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	auto sorted_union = union_engine.Optimize(union_root, union_required);
	REQUIRE(sorted_union.best);
	REQUIRE(sorted_union.best->enforcer);
	REQUIRE(sorted_union.best->properties.single_source);
	auto sorted = NativePlanSelection::ExtractPhysicalTree(union_memo, union_root, *sorted_union.best, union_provider,
	                                                       budget, *binder);
	auto sorted_physical = SealAndTranslate(*con.context, std::move(sorted));
	REQUIRE(sorted_physical->Root().GetSources().size() == 1);
	if (!work_limit) {
		REQUIRE(budget.GetConsumedWork() == 0);
	}

	con.Rollback();
}

TEST_CASE("CBO fixed Window selections execute native modes after provider lifetime", "[cbo][cbo_window_fixed]") {
	const auto optional_work = GENERATE(idx_t(0), idx_t(200000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE cs_window AS SELECT CASE WHEN i=5 THEN NULL ELSE i END::INTEGER a,"
	              "CASE WHEN i%5=0 THEN NULL ELSE i%3 END::INTEGER b,('s'||i)::VARCHAR s FROM range(24) t(i)"));
	const vector<string> expressions {
	    "a,b,row_number() OVER () n,sum(a) OVER (ROWS BETWEEN UNBOUNDED PRECEDING AND CURRENT ROW) r",
	    "a,b,row_number() OVER () n,sum(a) OVER (PARTITION BY b) p,"
	    "sum(a) OVER (ORDER BY a ROWS BETWEEN CURRENT ROW AND CURRENT ROW) d",
	    "a,b,sum(a ORDER BY a DESC) OVER (PARTITION BY b ORDER BY a ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING) w",
	    "a,b,lead(a,2,-1) OVER () l,lag(a,2,-1) OVER () p",
	    "a,b,count(DISTINCT a) OVER (PARTITION BY b) d,list(s) OVER (ORDER BY a ROWS 1 PRECEDING) l",
	    "a,b,sum(a) OVER (ORDER BY b GROUPS BETWEEN 1 PRECEDING AND CURRENT ROW EXCLUDE TIES) g"};
	for (auto &expression : expressions) {
		CAPTURE(expression, optional_work);
		const string sql = "SELECT " + expression + " FROM cs_window";
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Parser native_parser(*con.context);
			native_parser.ParseQuery(sql);
			Planner native_planner(*con.context);
			native_planner.CreatePlan(std::move(native_parser.statements[0]));
			PhysicalPlanGenerator native_generator(*con.context);
			auto native = native_generator.Plan(std::move(native_planner.plan));
			const auto blocking_count = SelectedPhysicalCount(native->Root(), PhysicalOperatorType::WINDOW);
			const auto streaming_count = SelectedPhysicalCount(native->Root(), PhysicalOperatorType::STREAMING_WINDOW);
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			SearchBudget budget(*con.context, optional_work);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			vector<shared_ptr<const CostContext>> pending {result.best};
			idx_t programs = 0;
			while (!pending.empty()) {
				auto node = pending.back();
				pending.pop_back();
				auto &recipe = provider.GetParameters(*node);
				if (recipe.implementation == NativePhysicalImplementation::WINDOW) {
					programs++;
					REQUIRE(recipe.GetProgram<NativeWindowRecipe>());
					auto first = recipe.GetProgram<NativeWindowRecipe>()->Copy();
					auto second = recipe.GetProgram<NativeWindowRecipe>()->Copy();
					REQUIRE(first.projection[0].get() != second.projection[0].get());
					first.projection[0].reset();
					first.groups.clear();
					REQUIRE(recipe.GetProgram<NativeWindowRecipe>()->Copy().projection[0]);
					REQUIRE(recipe.GetProgram<NativeWindowRecipe>()->Copy().groups.size() == second.groups.size());
				}
				for (auto &child : node->children) {
					pending.push_back(child);
				}
			}
			REQUIRE(programs == 1);
			CHECK(result.best->cost.memory_is_estimate);
			SearchEnvironment strict;
			strict.resources.require_known_memory = true;
			CHECK_FALSE(engine.Optimize(root, required, strict).best);
			SearchEnvironment constrained;
			constrained.resources.memory_limit_bytes = 0;
			CHECK_FALSE(engine.Optimize(root, required, constrained).best);
			auto missing =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			VisitSelectedFixture(*missing, [](cbo::PhysicalExpression &node) {
				if (NativeBinding(node).implementation == NativePhysicalImplementation::WINDOW) {
					NativeBinding(node).parameters.reset();
				}
			});
			REQUIRE_THROWS_WITH(SealAndTranslate(*con.context, std::move(missing)), Catch::Contains("Missing frozen"));
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			owner.physical_plan = SealAndTranslate(*con.context, std::move(tree));
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
			CHECK(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::WINDOW) == blocking_count);
			CHECK(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::STREAMING_WINDOW) == streaming_count);
			if (!optional_work) {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
		}
		con.Commit();
		auto tuples = [](QueryResult &result) {
			vector<string> rows;
			for (idx_t row = 0; row < result.Collection().Count(); row++) {
				string tuple;
				for (idx_t column = 0; column < result.ColumnCount(); column++) {
					auto value = result.Collection().GetValue(column, row).ToString();
					tuple += std::to_string(value.size()) + ":" + value;
				}
				rows.push_back(std::move(tuple));
			}
			std::sort(rows.begin(), rows.end());
			return rows;
		};
		auto expected_tuples = tuples(*expected);
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(tuples(*result) == expected_tuples);
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO fixed Window metadata preserves volatile RANGE evaluation counts", "[cbo][cbo_window_volatile_fixed]") {
	const auto optional_work = GENERATE(idx_t(0), idx_t(200000));
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_window_volatile AS SELECT i::INTEGER a FROM range(24) t(i);"
	                          "CREATE SEQUENCE cs_window_actual; CREATE SEQUENCE cs_window_expected;"));
	REQUIRE_NO_FAIL(con.Query("SELECT nextval('cs_window_actual'),nextval('cs_window_expected')"));
	const string prefix = "SELECT a,sum(a) OVER (ORDER BY nextval('";
	const string suffix = "') RANGE BETWEEN 1 PRECEDING AND 1 FOLLOWING) w FROM cs_window_volatile";
	const string sql = prefix + "cs_window_actual" + suffix;
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> selected_root;
	con.BeginTransaction();
	{
		Memo memo;
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(con, memo, sql, binder);
		SearchBudget budget(*con.context, optional_work);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.properties.always_require_rebind = false;
		selected_root = owner.physical_plan->Root();
		if (!optional_work) {
			REQUIRE(budget.GetConsumedWork() == 0);
		}
	}
	con.Commit();
	auto untouched = con.Query("SELECT currval('cs_window_actual')");
	REQUIRE_NO_FAIL(*untouched);
	REQUIRE(CHECK_COLUMN(untouched, 0, {1}));
	auto tuples = [](QueryResult &result) {
		vector<string> values;
		for (idx_t row = 0; row < result.Collection().Count(); row++) {
			values.push_back(result.Collection().GetValue(0, row).ToString() + "," +
			                 result.Collection().GetValue(1, row).ToString());
		}
		std::sort(values.begin(), values.end());
		return values;
	};
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		auto expected = con.Query(prefix + "cs_window_expected" + suffix);
		REQUIRE_NO_FAIL(*expected);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		auto actual = prepared->Execute();
		config.get_result_collector = nullptr;
		REQUIRE_NO_FAIL(*actual);
		CHECK(tuples(*actual) == tuples(*expected));
	}
	CHECK(collections == 2);
	auto counters = con.Query("SELECT currval('cs_window_actual'),currval('cs_window_expected')");
	REQUIRE_NO_FAIL(*counters);
	CHECK(CHECK_COLUMN(counters, 0, {49}));
	CHECK(CHECK_COLUMN(counters, 1, {49}));
}

TEST_CASE("CBO fixed aggregate metadata survives provider lifetime under zero budget",
          "[cbo][cbo_aggregate_metadata_fixed]") {
	const auto optional_work = GENERATE(idx_t(0), idx_t(200000));
	const auto aliases = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cam_fixed(k INTEGER,g INTEGER); "
	                          "INSERT INTO cam_fixed VALUES (1,0),(2,0),(3,1),(NULL,1); "
	                          "CREATE TABLE cam_nn(k INTEGER NOT NULL); INSERT INTO cam_nn VALUES(1),(2),(3)"));
	const vector<string> queries {"SELECT bitstring_agg(k)::VARCHAR FROM cam_fixed",
	                              "SELECT g,bitstring_agg(k)::VARCHAR,count(k) FROM cam_fixed GROUP BY g",
	                              "SELECT k,bitstring_agg(k) OVER ()::VARCHAR,count(k) OVER () FROM cam_fixed",
	                              "SELECT k,bitstring_agg(k) OVER (ORDER BY k ROWS BETWEEN UNBOUNDED PRECEDING AND "
	                              "CURRENT ROW)::VARCHAR FROM cam_fixed",
	                              "SELECT k,count(k) OVER (),count(k) OVER (ORDER BY k ROWS BETWEEN UNBOUNDED "
	                              "PRECEDING AND CURRENT ROW) FROM cam_nn",
	                              "SELECT count(k) FROM cam_nn"};
	for (auto sql : queries) {
		if (aliases) {
			const string source = sql.find("cam_fixed") != string::npos ? "cam_fixed" : "cam_nn";
			auto position = sql.find("FROM " + source);
			REQUIRE(position != string::npos);
			sql.replace(position, source.size() + 5,
			            "FROM (SELECT k," + string(source == "cam_fixed" ? "g" : "k AS extra") + " FROM " + source +
			                ") metadata_input");
		}
		CAPTURE(sql, optional_work);
		auto expected = con.Query(sql);
		REQUIRE_NO_FAIL(*expected);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
		con.BeginTransaction();
		{
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			if (aliases) {
				GroupExpressionId original;
				for (idx_t i = 0; i < memo.GetExpressionCount(); i++) {
					if (!memo.IsLogicalExpression(GroupExpressionId(i))) {
						continue;
					}
					auto expression = GroupExpressionId(i);
					auto &op = memo.GetOperatorSnapshot(expression).GetOperator();
					if (op.type == LogicalOperatorType::LOGICAL_PROJECTION && op.expressions.size() == 2 &&
					    memo.GetChildGroups(expression).size() == 1 &&
					    memo.GetOperatorSnapshot(memo.GetRepresentativeExpressionId(memo.GetChildGroups(expression)[0]))
					            .GetOperator()
					            .type == LogicalOperatorType::LOGICAL_GET) {
						original = expression;
						break;
					}
				}
				REQUIRE(original.IsValid());
				auto &snapshot = memo.GetOperatorSnapshot(original);
				auto alternative = snapshot.CopyOperatorWithoutChildren();
				std::swap(alternative->expressions[0], alternative->expressions[1]);
				alternative->Cast<LogicalProjection>().table_index = binder->GenerateTableIndex();
				alternative->children.push_back(make_uniq<LogicalEmptyResult>(snapshot.GetChildOutputTypes()[0],
				                                                              snapshot.GetChildOutputBindings()[0]));
				alternative->ResolveOperatorTypes();
				auto captured = NativeOperatorSnapshot::CaptureOperator(std::move(alternative));
				auto original_group = memo.GetExpressionGroup(original);
				auto children = memo.GetChildGroups(original);
				auto permuted = memo.InsertGroupExpression(std::move(captured.snapshot), children).group;
				memo.MergeGroups(permuted, original_group, {1, 0});
			}

			SearchBudget budget(*con.context, optional_work);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			auto direct = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			auto logical =
			    NativePlanSelection::ConsumeLogicalTree(std::move(direct), [&]() { budget.RecordMandatoryWork(); });
			CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(*logical).HasError());
			auto selected =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			CHECK(logical->types == selected->output_types);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
			owner.properties.always_require_rebind = false;
			selected_root = owner.physical_plan->Root();
			if (!optional_work) {
				CHECK(budget.GetConsumedWork() == 0);
			}
		}
		con.Commit();
		auto tuples = [](QueryResult &result) {
			vector<string> rows;
			for (idx_t row = 0; row < result.Collection().Count(); row++) {
				string tuple;
				for (idx_t column = 0; column < result.ColumnCount(); column++) {
					auto value = result.Collection().GetValue(column, row).ToString();
					tuple += std::to_string(value.size()) + ":" + value;
				}
				rows.push_back(std::move(tuple));
			}
			std::sort(rows.begin(), rows.end());
			return rows;
		};
		auto expected_tuples = tuples(*expected);
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto actual = prepared->Execute();
			REQUIRE_NO_FAIL(*actual);
			CHECK(tuples(*actual) == expected_tuples);
		}
		config.get_result_collector = nullptr;
	}
}

TEST_CASE("CBO extraction rejects mixed stage and statistics selection graphs", "[cbo][cbo_selection_integrity]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo, "SELECT 42 x", binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto best = engine.CreateIncumbent(root, required);
	REQUIRE(best);
	auto malformed = *best;
	SECTION("child from another stage") {
		REQUIRE(best->children.size() == 1);
		auto child = make_shared_ptr<CostContext>(*best->children[0]);
		auto child_key = make_shared_ptr<OptimizationContextKey>(*child->key);
		child_key->stage = SearchStageId(1);
		child->key = std::move(child_key);
		malformed.children[0] = child;
	}
	SECTION("foreign current statistics") {
		auto version = best->key->statistics;
		version.session++;
		malformed.statistics = make_shared_ptr<const NativeStatisticsSnapshot>(
		    version, best->key->group, best->statistics->CopyStatistics(budget), budget,
		    best->statistics->group_version, best->statistics->dependencies);
	}
	SECTION("foreign baseline statistics") {
		auto version = best->key->statistics;
		version.session++;
		malformed.baseline_statistics = make_shared_ptr<const NativeStatisticsSnapshot>(
		    version, best->key->group, best->baseline_statistics->CopyStatistics(budget), budget,
		    best->baseline_statistics->group_version, best->baseline_statistics->dependencies);
	}
	REQUIRE_THROWS_MATCHES(NativePlanSelection::ExtractPhysicalTree(memo, root, malformed, provider, budget, *binder),
	                       std::exception, ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("selection")));
	con.Rollback();
}

TEST_CASE("CBO native first path executes fixed scan filter project join and sort graphs", "[cbo][cbo_first_path]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE fp_fact(k INTEGER,v INTEGER,p INTEGER); "
	                          "INSERT INTO fp_fact VALUES(1,10,NULL),(1,20,5),(2,NULL,9),(3,7,NULL),(NULL,9,8); "
	                          "CREATE TABLE fp_dim(k INTEGER); INSERT INTO fp_dim VALUES(1),(1),(2),(3),(NULL)"));
	const string sql = "SELECT a.k key_name,a.p+1 value_name FROM fp_fact a JOIN fp_dim b ON a.k=b.k "
	                   "WHERE a.v>=7 ORDER BY a.k,a.v";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	REQUIRE(expected->Collection().Count() == 5);
	REQUIRE(expected->Collection().GetValue(1, 0).IsNull());
	REQUIRE(expected->Collection().GetValue(1, 2) == Value::INTEGER(6));
	for (idx_t limit : {idx_t(0), idx_t(200000)}) {
		CAPTURE(limit);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> selected_root;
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
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			REQUIRE(result.outcome == (limit ? SearchOutcome::COMPLETED : SearchOutcome::BUDGET_WITH_PLAN));
			REQUIRE(engine.GetStageResults().size() == 1);
			REQUIRE(engine.GetStageResults()[0].result.best == result.best);
			vector<shared_ptr<const CostContext>> pending {result.best};
			while (!pending.empty()) {
				auto plan = pending.back();
				pending.pop_back();
				REQUIRE(plan->IsExecutable());
				REQUIRE(plan->key->stage == SearchStageId(0));
				REQUIRE(plan->key->statistics == statistics.GetVersion());
				REQUIRE(plan->statistics->version == plan->key->statistics);
				REQUIRE(plan->baseline_statistics->version == plan->key->statistics);
				REQUIRE(plan->statistics->group == plan->key->group);
				REQUIRE(plan->baseline_statistics->group == plan->key->group);
				REQUIRE(provider.GetParameters(*plan).expression == plan->expression);
				for (auto &child : plan->children) {
					pending.push_back(child);
				}
			}
			vector<SearchTaskType> completed;
			for (const auto &event : engine.GetJobEvents()) {
				if (!limit) {
					REQUIRE(event.type != SearchEventType::STARTED);
				}
				if (event.type == SearchEventType::COMPLETED) {
					completed.push_back(event.key.type);
				}
			}
			if (limit) {
				for (auto kind : {SearchTaskType::MAIN, SearchTaskType::EXPLORE_GROUP, SearchTaskType::IMPLEMENT_GROUP,
				                  SearchTaskType::OPTIMIZE, SearchTaskType::OPTIMIZE_EXPRESSION}) {
					REQUIRE(std::find(completed.begin(), completed.end(), kind) != completed.end());
				}
			} else {
				REQUIRE(budget.GetConsumedWork() == 0);
			}
			auto selected =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			selected_root = owner.physical_plan->Root();
			REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::TABLE_SCAN) == 2);
			REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::FILTER) == 1);
			REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::PROJECTION) >= 1);
			REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::ORDER_BY) == 1);
			REQUIRE(SelectedPhysicalCount(*selected_root, PhysicalOperatorType::HASH_JOIN) +
			            SelectedPhysicalCount(*selected_root, PhysicalOperatorType::NESTED_LOOP_JOIN) ==
			        1);
		}
		con.Commit();
		idx_t collections = 0;
		auto &config = ClientConfig::GetConfig(*con.context);
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == selected_root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->GetNames() == expected->GetNames());
			REQUIRE(result->Collection().Count() == 5);
			for (idx_t row = 0; row < 5; row++) {
				for (idx_t col = 0; col < 2; col++) {
					REQUIRE(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
					                               expected->Collection().GetValue(col, row)));
				}
			}
		}
		config.get_result_collector = nullptr;
		REQUIRE(collections == 3);
	}
}

TEST_CASE("CBO scopes inherited inputs to the readers of each nested CTE branch", "[cbo][cbo_cte_reader_scope]") {
	DuckDB db(nullptr);
	Connection con(db);
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("WITH a AS MATERIALIZED (SELECT i FROM range(5) t(i)), "
	                  "b AS MATERIALIZED (SELECT j FROM range(7) t(j)) SELECT a.i,b.j FROM a JOIN b ON i=j");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	idx_t readers = 0;
	idx_t joins = 0;
	std::function<void(const CostContext &)> inspect = [&](const CostContext &node) {
		auto &op = memo.GetOperatorSnapshot(node.expression).GetOperator();
		auto &inputs = node.key->inputs;
		if (op.type == LogicalOperatorType::LOGICAL_CTE_REF) {
			readers++;
			auto id = op.Cast<LogicalCTERef>().cte_index;
			REQUIRE(inputs.cte_plans.size() == 1);
			REQUIRE(inputs.cte_statistics.size() == 1);
			CHECK(inputs.cte_plans[0].cte == id);
			CHECK(inputs.cte_statistics[0].cte == id);
			CHECK(inputs.cte_statistics[0].selected == inputs.cte_plans[0].producer->statistics);
			CHECK(inputs.cte_statistics[0].baseline == inputs.cte_plans[0].producer->baseline_statistics);
		} else if (op.type == LogicalOperatorType::LOGICAL_COMPARISON_JOIN) {
			joins++;
			CHECK(inputs.cte_plans.size() == 2);
			CHECK(inputs.cte_statistics.size() == 2);
		}
		for (auto &child : node.children) {
			inspect(*child);
		}
	};
	inspect(*result.best);
	CHECK(readers == 2);
	CHECK(joins == 1);
	con.Rollback();
}

TEST_CASE("CBO native CTE search passes the selected producer pair to both consumers and executes its fixed winner",
          "[cbo][cbo_plan_selection][cbo_a54_cte_search]") {
	const auto quota = GENERATE(0, 200000);
	const auto side_effects = GENERATE(false, true);
	CAPTURE(quota, side_effects);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_cte(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte VALUES(1,10),(1,20),(2,NULL),(NULL,40); CREATE SEQUENCE cs_cte_seq"));
	const string producer = side_effects ? "SELECT k,v,nextval('cs_cte_seq') n FROM cs_cte" : "SELECT k,v FROM cs_cte";
	const string sql = "WITH q AS MATERIALIZED (" + producer + ") SELECT a.k,a.v,b.v" +
	                   (side_effects ? ",a.n,b.n" : "") + " FROM q a JOIN q b ON a.k=b.k ORDER BY a.k,a.v,b.v";
	auto expected = con.Query("SELECT * FROM (VALUES (1,10,10),(1,10,20),(1,20,10),(1,20,20),"
	                          "(2,NULL,NULL)) t(k,v,w) ORDER BY k,v,w");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> selected_root;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		if (quota) {
			bool priced = false;
			for (auto &event : engine.GetJobEvents()) {
				if (event.key.type == SearchTaskType::OPTIMIZE_EXPRESSION && event.type == SearchEventType::STATE &&
				    event.state == static_cast<idx_t>(ExpressionOptimizationState::SELF_OPTIMIZED)) {
					auto &context = engine.GetOptimizationContext(OptimizationContextId(event.key.object));
					priced = priced || context.key->group == memo.ResolveGroup(root);
				}
			}
			CHECK(priced);
		}
		auto &cte = *result.best;
		REQUIRE(memo.GetOperatorSnapshot(cte.expression).GetOperator().type ==
		        LogicalOperatorType::LOGICAL_MATERIALIZED_CTE);
		REQUIRE(cte.children.size() == 2);
		auto id = memo.GetOperatorSnapshot(cte.expression).GetOperator().Cast<LogicalMaterializedCTE>().table_index;
		idx_t consumers = 0;
		std::function<void(const CostContext &)> inspect = [&](const CostContext &node) {
			if (!node.enforcer &&
			    memo.GetOperatorSnapshot(node.expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
				consumers++;
				REQUIRE(node.key->inputs.cte_statistics.size() == 1);
				auto &population = node.key->inputs.cte_statistics[0];
				CHECK(population.cte == id);
				CHECK(population.selected == cte.children[0]->statistics);
				CHECK(population.baseline == cte.children[0]->baseline_statistics);
				CHECK(node.statistics->estimated_rows == 4);
				REQUIRE(node.key->inputs.cte_plans.size() == 1);
				CHECK(node.key->inputs.cte_plans[0].producer == cte.children[0]);
				auto caps = provider.GetSourceCapabilities(node, budget);
				CHECK(node.properties.native_source_order == caps.source_order);
				REQUIRE(node.properties.native_source_batch_index);
				CHECK(*node.properties.native_source_batch_index == caps.supports_batch_index);
			}
			for (auto &child : node.children) {
				inspect(*child);
			}
		};
		inspect(cte);
		CHECK(consumers == 2);
		CHECK(cte.cost.child_cost == cte.children[0]->cost.total + cte.children[1]->cost.total);
		CHECK(cte.cost.memory_is_estimate);
		CHECK(cte.properties.native_source_order == OrderPreservationType::FIXED_ORDER);
		CHECK(cte.properties.native_source_batch_index.value_or(false));
		CHECK(cte.properties.order.keys.size() == 3);
		auto extracted = NativePlanSelection::ExtractPhysicalTree(memo, root, cte, provider, budget, *planner.binder);
		REQUIRE(NativeBinding(*extracted).implementation == NativePhysicalImplementation::MATERIALIZED_CTE);
		const auto program = NativeBinding(*extracted).Require<NativeCTEParameters>();
		REQUIRE(program);
		CHECK(program->execution_policy == cte.input.cte_policy);
		auto checkpoint = [&]() {
			budget.RecordMandatoryWork();
		};
		auto exported = NativePlanSelection::ConsumeLogicalTree(std::move(extracted), checkpoint);
		const auto rebound_id = exported->Cast<LogicalMaterializedCTE>().table_index;
		CHECK(rebound_id != id);
		vector<TableIndex> consumer_instances;
		std::function<void(LogicalOperator &)> verify_refs = [&](LogicalOperator &node) {
			if (node.type == LogicalOperatorType::LOGICAL_CTE_REF) {
				auto &ref = node.Cast<LogicalCTERef>();
				CHECK(ref.cte_index == rebound_id);
				consumer_instances.push_back(ref.table_index);
			}
			for (auto &child : node.children) {
				verify_refs(*child);
			}
		};
		verify_refs(*exported);
		REQUIRE(consumer_instances.size() == 2);
		CHECK(consumer_instances[0] != consumer_instances[1]);
		CHECK_FALSE(LogicalPlanVerifier::VerifyResolvedBindings(*exported).HasError());
		SearchEnvironment strict;
		strict.resources.require_known_memory = true;
		CHECK_FALSE(engine.Optimize(root, required, strict).best);
		SearchEnvironment constrained;
		constrained.resources.memory_limit_bytes = 0;
		CHECK_FALSE(engine.Optimize(root, required, constrained).best);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(
		    *con.context, NativePlanSelection::ExtractPhysicalTree(memo, root, cte, provider, budget, *planner.binder));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		selected_root = owner.physical_plan->Root();
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	auto collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == selected_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		if (side_effects) {
			config.get_result_collector = nullptr;
			auto base = std::to_string(repeat * 4);
			expected = con.Query("SELECT k,v,w,(n+" + base + ")::BIGINT n,(m+" + base +
			                     ")::BIGINT m FROM (VALUES (1,10,10,1,1),(1,10,20,1,2),"
			                     "(1,20,10,2,1),(1,20,20,2,2),(2,NULL,NULL,3,3)) t(k,v,w,n,m) ORDER BY k,v,w");
			REQUIRE_NO_FAIL(*expected);
		}
		config.get_result_collector = collector;
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == 5);
		for (idx_t row = 0; row < 5; row++) {
			for (idx_t col = 0; col < expected->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO CTE consumers inherit selected producer ordering and native exchange declarations",
          "[cbo][cbo_plan_selection][cbo_a54_cte_properties]") {
	const auto threads = GENERATE(1, 2);
	const auto preserve = GENERATE(false, true);
	const auto ordered = GENERATE(false, true);
	CAPTURE(threads, preserve, ordered);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	REQUIRE_NO_FAIL(con.Query(string("SET preserve_insertion_order=") + (preserve ? "true" : "false")));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_cte_props(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_props VALUES(2,NULL),(1,20),(1,10),(NULL,40),(1,10)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_props" + string(ordered ? " ORDER BY k,v" : "") +
	                   ") SELECT k,v FROM q";
	auto expected = con.Query("SELECT * FROM (VALUES (1,10),(1,10),(1,20),(2,NULL),(NULL,40)) t(k,v) ORDER BY k,v");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> selected_root;
	optional_ptr<const PhysicalOperator> selected_scan;
	const auto expected_order = ordered    ? OrderPreservationType::FIXED_ORDER
	                            : preserve ? OrderPreservationType::INSERTION_ORDER
	                                       : OrderPreservationType::NO_ORDER;
	const bool expected_batch = (ordered || preserve) && threads > 1;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		idx_t consumers = 0;
		std::function<void(const CostContext &)> inspect = [&](const CostContext &node) {
			if (!node.enforcer &&
			    memo.GetOperatorSnapshot(node.expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
				consumers++;
				CHECK(node.properties.native_source_order == expected_order);
				REQUIRE(node.properties.native_source_batch_index);
				CHECK(*node.properties.native_source_batch_index == expected_batch);
				CHECK(node.properties.order.keys.size() == (ordered ? 2 : 0));
				auto caps = provider.GetSourceCapabilities(node, budget);
				CHECK(caps.source_order == expected_order);
				CHECK(caps.supports_batch_index == expected_batch);
			}
			for (auto &child : node.children) {
				inspect(*child);
			}
		};
		inspect(*result.best);
		CHECK(consumers == 1);
		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		selected_root = owner.physical_plan->Root();
		auto &physical = selected_root->Cast<PhysicalCTE>();
		REQUIRE(physical.cte_scans.size() == 1);
		selected_scan = physical.cte_scans[0].get();
		CHECK(selected_scan->SourceOrder() == expected_order);
		CHECK(selected_scan->SupportsPartitioning(OperatorPartitionInfo::BatchIndex()) == expected_batch);
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == selected_root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 5);
		vector<bool> used(5, false);
		for (idx_t row = 0; row < 5; row++) {
			bool matched = false;
			for (idx_t target = 0; target < 5; target++) {
				if (used[target] || (ordered && row != target)) {
					continue;
				}
				bool equal = true;
				for (idx_t col = 0; col < 2; col++) {
					equal = equal && Value::NotDistinctFrom(result->Collection().GetValue(col, row),
					                                        expected->Collection().GetValue(col, target));
				}
				if (equal) {
					used[target] = true;
					matched = true;
					break;
				}
			}
			CHECK(matched);
		}
		CHECK(selected_scan->SourceOrder() == expected_order);
		CHECK(selected_scan->SupportsPartitioning(OperatorPartitionInfo::BatchIndex()) == expected_batch);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO CTE physical input contexts distinguish equal populations with different selected producer plans",
          "[cbo][cbo_plan_selection][cbo_a54_cte_properties]") {
	const auto permuted = GENERATE(false, true);
	CAPTURE(permuted);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE cs_cte_context(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_context VALUES(2,20),(1,10)"));
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo,
	                              "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_context) SELECT k,v FROM q", binder);
	auto producer_group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root))[0];
	if (permuted) {
		auto expression = memo.GetRepresentativeExpressionId(producer_group);
		auto children = memo.GetChildGroups(expression);
		auto &source = memo.GetOperatorSnapshot(expression).GetOperator();
		REQUIRE(source.type == LogicalOperatorType::LOGICAL_PROJECTION);
		vector<unique_ptr<Expression>> values;
		values.push_back(source.expressions[1]->Copy());
		values.push_back(source.expressions[0]->Copy());
		auto projection = make_uniq<LogicalProjection>(binder->GenerateTableIndex(), std::move(values));
		projection->children.push_back(memo.CopyRepresentativePlan(children[0]));
		projection->ResolveOperatorTypes();
		auto capture = NativeOperatorSnapshot::CaptureOperator(std::move(projection));
		auto reverse = memo.InsertGroupExpression(std::move(capture.snapshot), children);
		memo.MergeGroups(reverse.group, producer_group, {1, 0});
		REQUIRE(memo.GetOutputSlotMapping(producer_group) == vector<idx_t> {1, 0});
	}
	SearchBudget budget(*con.context, 200000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto baseline = engine.Optimize(root, required);
	REQUIRE(baseline.best);
	shared_ptr<const CostContext> consumer;
	std::function<void(shared_ptr<const CostContext>)> find = [&](shared_ptr<const CostContext> node) {
		if (memo.GetOperatorSnapshot(node->expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
			consumer = node;
		}
		for (auto &child : node->children) {
			find(child);
		}
	};
	find(baseline.best);
	REQUIRE(consumer);
	REQUIRE(consumer->key->inputs.cte_plans.size() == 1);
	RequiredProperties ordered;
	ordered.columns = provider.GetOutputColumns(producer_group, budget);
	ordered.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
	                      {1, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	ordered.order.scope = PropertyScope::GLOBAL;
	auto producer = engine.Optimize(producer_group, ordered);
	REQUIRE(producer.best);
	CHECK(*producer.best->statistics == *baseline.best->children[0]->statistics);
	CHECK(*producer.best->baseline_statistics == *baseline.best->children[0]->baseline_statistics);
	auto inputs = consumer->key->inputs;
	inputs.cte_plans[0].producer = producer.best;
	inputs.cte_statistics[0].selected = producer.best->statistics;
	inputs.cte_statistics[0].baseline = producer.best->baseline_statistics;
	auto search_consumer = [&](idx_t allowance) {
		SearchEngine staged(memo, statistics, budget, provider);
		auto start = budget.GetConsumedWork(SearchWork::GENERATE);
		SearchResult result;
		for (idx_t step = 0; step < 512; step++) {
			auto before = budget.GetConsumedWork();
			result = staged.OptimizeStages(consumer->key->group, consumer->key->required,
			                               {{SearchStageId(0), nullopt, allowance}}, {}, inputs);
			CHECK(budget.GetConsumedWork() - before <= allowance);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			CHECK(result.best->properties.order == ordered.order);
			CHECK_FALSE(result.best->enforcer);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		return budget.GetConsumedWork(SearchWork::GENERATE) - start;
	};
	const auto serial = search_consumer(10000);
	for (idx_t allowance : {2, 3, 7}) {
		CAPTURE(allowance);
		const auto resumed = search_consumer(allowance);
		CHECK(resumed == serial);
	}
	auto selected = engine.Optimize(consumer->key->group, consumer->key->required, {}, SearchStageId(0), inputs);
	REQUIRE(selected.best);
	CHECK(selected.best->context != consumer->context);
	CHECK(selected.best->key->inputs.cte_plans[0].producer == producer.best);
	REQUIRE(selected.best->properties.order.keys.size() == 2);
	CHECK(selected.best->properties.order.keys[0].slot == 0);
	CHECK(selected.best->properties.order.keys[1].slot == 1);
	CHECK_FALSE(selected.best->enforcer);
	CHECK(consumer->properties.order.keys.empty());
	// Switching only the producer must invalidate a suspended order, even for identical statistics.
	auto candidate = FirstSeedForTest(provider, consumer->key->group, consumer->key->required, {}, budget);
	REQUIRE(candidate);
	REQUIRE(candidate->pricing);
	auto owner = *selected.best;
	owner.state = CostContextState::COSTING;
	const auto before = budget.GetConsumedWork();
	auto complete = candidate->pricing.Evaluate(owner, budget, false);
	REQUIRE(complete);
	REQUIRE(complete->properties.order == ordered.order);
	const auto work = budget.GetConsumedWork() - before;
	REQUIRE(work > 2);
	{
		SearchBudget::WorkScope scope(budget, work - 2, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
		REQUIRE_FALSE(candidate->pricing.Evaluate(owner, budget, false));
		REQUIRE(scope.IsSearchStopped());
	}
	auto owner_key = make_shared_ptr<OptimizationContextKey>(*owner.key);
	owner_key->inputs.cte_plans = consumer->key->inputs.cte_plans;
	owner.key = std::move(owner_key);
	auto rebound = candidate->pricing.Evaluate(owner, budget, false);
	REQUIRE(rebound);
	CHECK(rebound->properties.order.keys.empty());
	CHECK(rebound->properties.native_source_order == consumer->properties.native_source_order);
	auto ordered_consumer = consumer->key->required;
	ordered_consumer.order = ordered.order;
	auto already_ordered = engine.Optimize(consumer->key->group, ordered_consumer, {}, SearchStageId(0), inputs);
	REQUIRE(already_ordered.best);
	CHECK_FALSE(already_ordered.best->enforcer);
	CHECK(provider.GetParameters(*already_ordered.best).implementation ==
	      NativePhysicalImplementation::COLUMN_DATA_SCAN);
	auto missing = inputs;
	missing.cte_plans.clear();
	auto batch = consumer->key->required;
	batch.source_batch_index = true;
	CHECK_FALSE(engine.Optimize(consumer->key->group, batch, {}, SearchStageId(0), missing).best);
	auto check_invalid = [&](const OptimizationInputs &invalid, SearchStageId stage, const string &reason) {
		SearchEngine isolated(memo, statistics, budget, provider);
		REQUIRE_THROWS_WITH(isolated.Optimize(consumer->key->group, consumer->key->required, {}, stage, invalid),
		                    Catch::Contains(reason));
	};
	auto invalid = inputs;
	invalid.cte_plans[0].producer.reset();
	check_invalid(invalid, SearchStageId(0), "current selected producer");
	invalid = inputs;
	invalid.cte_statistics.clear();
	check_invalid(invalid, SearchStageId(0), "statistics pair");
	invalid = inputs;
	invalid.cte_plans.push_back(consumer->key->inputs.cte_plans[0]);
	check_invalid(invalid, SearchStageId(0), "ambiguous producers");
	check_invalid(inputs, SearchStageId(1), "current selected producer");
	con.Rollback();
}

TEST_CASE("CBO shared CTE consumers keep incompatible property requests independent",
          "[cbo][cbo_plan_selection][cbo_a54_cte_independent_properties]") {
	const auto quota = GENERATE(0, 200000);
	const auto threads = GENERATE(1, 2);
	const auto pruning = GENERATE(false, true);
	CAPTURE(quota, threads, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_cte_independent(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_independent VALUES(2,20),(1,10),(1,30),(NULL,40),(2,NULL)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_independent) "
	                   "SELECT a.k,a.v,b.v FROM q a JOIN q b ON a.k=b.k";
	auto expected = con.Query("SELECT * FROM (VALUES (1,10,30),(1,10,10),(1,30,30),(1,30,10),"
	                          "(2,20,NULL),(2,20,20),(2,NULL,NULL),(2,NULL,20)) t(k,v,w) "
	                          "ORDER BY k ASC NULLS LAST,v ASC NULLS LAST,w DESC NULLS FIRST");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.order.scope = PropertyScope::GLOBAL;
		required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
		                       {1, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
		                       {2, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		vector<shared_ptr<const CostContext>> consumers;
		std::function<void(shared_ptr<const CostContext>)> find = [&](shared_ptr<const CostContext> node) {
			if (!node->enforcer &&
			    memo.GetOperatorSnapshot(node->expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
				consumers.push_back(node);
			}
			for (auto &child : node->children) {
				find(child);
			}
		};
		find(result.best);
		REQUIRE(consumers.size() == 2);
		REQUIRE(consumers[0]->key->inputs.cte_plans.size() == 1);
		REQUIRE(consumers[1]->key->inputs.cte_plans.size() == 1);
		auto original = consumers[0]->key->inputs.cte_plans[0].producer;
		REQUIRE(original);
		CHECK(consumers[1]->key->inputs.cte_plans[0].producer == original);
		CHECK(consumers[0]->context != consumers[1]->context);
		RequiredProperties producer_required;
		producer_required.columns = provider.GetOutputColumns(original->key->group, budget);
		producer_required.order.scope = PropertyScope::GLOBAL;
		producer_required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
		auto producer = engine.Optimize(original->key->group, producer_required);
		REQUIRE(producer.best);
		vector<shared_ptr<const CostContext>> selected;
		for (idx_t i = 0; i < 2; i++) {
			auto inputs = consumers[i]->key->inputs;
			inputs.cte_plans[0].producer = producer.best;
			inputs.cte_statistics[0].selected = producer.best->statistics;
			inputs.cte_statistics[0].baseline = producer.best->baseline_statistics;
			auto request = consumers[i]->key->required;
			request.order.scope = PropertyScope::GLOBAL;
			request.order.keys = {{i, i ? OrderType::DESCENDING : OrderType::ASCENDING,
			                       i ? OrderByNullType::NULLS_FIRST : OrderByNullType::NULLS_LAST, ""}};
			CAPTURE(i);
			auto ordered = engine.Optimize(consumers[i]->key->group, request, {}, SearchStageId(0), inputs);
			REQUIRE(ordered.best);
			CHECK(ordered.best->properties.Satisfies(request, {}));
			CHECK(ordered.best->enforcer == bool(i));
			CHECK(ordered.best->key->inputs.cte_plans[0].producer == producer.best);
			selected.push_back(ordered.best);
			auto scan = i ? ordered.best->children[0] : ordered.best;
			REQUIRE(provider.GetParameters(*scan).implementation == NativePhysicalImplementation::COLUMN_DATA_SCAN);
			REQUIRE(scan->properties.order.keys.size() == 1);
			CHECK(scan->properties.order.keys[0].slot == 0);
			CHECK(scan->properties.order.keys[0].direction == OrderType::ASCENDING);
			CHECK(scan->properties.native_source_order == OrderPreservationType::FIXED_ORDER);
			REQUIRE(scan->properties.native_source_batch_index);
			CHECK(*scan->properties.native_source_batch_index == (threads > 1));
			auto native = consumers[i]->key->required;
			native.native_source_order = OrderPreservationType::FIXED_ORDER;
			native.native_source_batch_index = threads > 1;
			CHECK(engine.Optimize(consumers[i]->key->group, native, {}, SearchStageId(0), inputs).best);
			native.native_source_batch_index = threads == 1;
			CHECK_FALSE(engine.Optimize(consumers[i]->key->group, native, {}, SearchStageId(0), inputs).best);
			for (idx_t rewind = 0; rewind < 3; rewind++) {
				auto unsupported = consumers[i]->key->required;
				unsupported.rewindability.rescan = rewind == 0;
				unsupported.rewindability.replay = rewind == 1;
				unsupported.rewindability.mark_restore = rewind == 2;
				CHECK_FALSE(engine.Optimize(consumers[i]->key->group, unsupported, {}, SearchStageId(0), inputs).best);
			}
			CHECK(consumers[i]->key->inputs.cte_plans[0].producer == original);
		}
		CHECK(selected[0]->context != selected[1]->context);
		CHECK(selected[0]->properties.order.keys[0].slot == 0);
		CHECK(selected[1]->properties.order.keys[0].slot == 1);
		auto artifact =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == 8);
		for (idx_t row = 0; row < 8; row++) {
			for (idx_t col = 0; col < 3; col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO CTE consumer sort keeps its enforced order through fixed native execution",
          "[cbo][cbo_plan_selection][cbo_a54_cte_independent_properties]") {
	const auto threads = GENERATE(1, 2);
	const auto pruning = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_cte_enforced(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_enforced VALUES(2,20),(1,10),(1,30),(NULL,40),(2,NULL)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_enforced ORDER BY k ASC NULLS LAST) "
	                   "SELECT k,v FROM q";
	auto expected = con.Query("SELECT * FROM (VALUES (2,NULL),(NULL,40),(1,30),(2,20),(1,10)) t(k,v) "
	                          "ORDER BY v DESC NULLS FIRST");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		SearchEngine engine(memo, statistics, budget, provider, pruning);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.order.scope = PropertyScope::GLOBAL;
		required.order.keys = {{1, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		std::function<bool(const CostContext &)> has_consumer_sort = [&](const CostContext &plan) {
			if (plan.enforcer &&
			    memo.GetOperatorSnapshot(plan.expression).GetOperator().type == LogicalOperatorType::LOGICAL_CTE_REF) {
				REQUIRE(plan.children.size() == 1);
				const auto &input_order = plan.children[0]->properties.order;
				if (input_order.keys.size() != 1 || input_order.keys[0].slot != 0) {
					return false;
				}
				CHECK(input_order.keys[0].direction == OrderType::ASCENDING);
				CHECK(plan.properties.order == required.order);
				CHECK(plan.properties.native_source_order == OrderPreservationType::FIXED_ORDER);
				REQUIRE(plan.properties.native_source_batch_index);
				CHECK(*plan.properties.native_source_batch_index);
				return true;
			}
			for (auto &child : plan.children) {
				if (has_consumer_sort(*child)) {
					return true;
				}
			}
			return false;
		};
		shared_ptr<const CostContext> chosen;
		for (auto &plan : engine.GetOptimizationContext(result.best->context).cost_contexts) {
			if (plan->IsExecutable() && !plan->enforcer && has_consumer_sort(*plan) &&
			    (!chosen || plan->cost.total < chosen->cost.total)) {
				chosen = plan;
			}
		}
		REQUIRE(chosen);
		auto artifact =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == 5);
		for (idx_t row = 0; row < 5; row++) {
			for (idx_t col = 0; col < 2; col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO checks shared producer safety once per selected CTE plan", "[cbo][cbo_cte_shared_safety]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE shared_input(k INTEGER, v INTEGER); INSERT INTO shared_input VALUES (1,2)"));

	auto run = [&](idx_t depth) {
		CAPTURE(depth);
		string sql = "WITH q0 AS MATERIALIZED (SELECT k,v FROM shared_input)";
		for (idx_t i = 1; i <= depth; i++) {
			auto previous = "q" + to_string(i - 1);
			sql += ",q" + to_string(i) + " AS MATERIALIZED (SELECT a.k,b.v FROM " + previous + " a CROSS JOIN " +
			       previous + " b)";
		}
		sql += " SELECT v,k FROM q" + to_string(depth) + " ORDER BY v,k DESC";
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		Memo memo;
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(con, memo, sql, binder);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.OptimizeStages(root, required, {{SearchStageId(0), nullopt, 1}});
		REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		REQUIRE(result.best);
		const auto contexts = engine.GetContextCount();
		auto sequence = result.best;
		for (idx_t i = 0; i < depth; i++) {
			REQUIRE(sequence->children.size() == 2);
			sequence = sequence->children[1];
		}
		REQUIRE(sequence->children.size() == 2);
		REQUIRE(sequence->children[1]->properties.order.keys.size() == 2);
		auto start = budget.GetConsumedWork(SearchWork::GENERATE);
		auto refine = memo.GetPhysicalExpression(sequence->physical_expression).op->Refinement();
		REQUIRE(refine);
		REQUIRE(refine->slot == 0);
		auto task = refine->start(memo, statistics);
		auto request = task->Next(*sequence, budget);
		auto work = budget.GetConsumedWork(SearchWork::GENERATE) - start;
		REQUIRE(request);
		REQUIRE(request->order.keys.size() == 2);
		CHECK(request->order.keys[0].slot == 1);
		CHECK(request->order.keys[1].slot == 0);
		CHECK(request->order.keys[0].direction == OrderType::ASCENDING);
		CHECK(request->order.keys[1].direction == OrderType::DESCENDING);
		for (idx_t slice : {1, 7}) {
			start = budget.GetConsumedWork(SearchWork::GENERATE);
			optional<RequiredProperties> resumed;
			task = refine->start(memo, statistics);
			for (idx_t i = 0; i <= work && !resumed; i++) {
				SearchBudget::WorkScope scope(budget, slice, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				resumed = task->Next(*sequence, budget);
				REQUIRE((resumed || scope.IsSearchStopped()));
			}
			REQUIRE(resumed == request);
			CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - start == work);
		}
		if (depth == 2) {
			auto complete = engine.Optimize(root, required);
			REQUIRE(complete.outcome == SearchOutcome::COMPLETED);
			REQUIRE(complete.best);
			auto &nested = *complete.best->children.at(1);
			bool adaptive = false, materialized = false;
			for (auto &record : engine.GetOptimizationContext(nested.context).cost_contexts) {
				if (record->IsExecutable() && record->input.operation == CostOperation::CTE) {
					adaptive |= record->input.cte_policy == CTEExecutionPolicy::ADAPTIVE;
					materialized |= record->input.cte_policy == CTEExecutionPolicy::MATERIALIZE;
				}
			}
			CHECK(adaptive);
			CHECK(materialized);
		}
		auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.properties.always_require_rebind = false;
		auto &fixed = owner.physical_plan->Root();
		CHECK(SelectedPhysicalCount(fixed, PhysicalOperatorType::CTE) == depth + 1);
		con.Commit();
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto rows = prepared->Execute();
			REQUIRE_NO_FAIL(*rows);
			CHECK(&owner.physical_plan->Root() == &fixed);
			REQUIRE(rows->Collection().Count() == 1);
			CHECK(rows->Collection().GetValue(0, 0) == Value::INTEGER(2));
			CHECK(rows->Collection().GetValue(1, 0) == Value::INTEGER(1));
		}
		return make_pair(work, contexts);
	};
	const auto shallow = run(2);
	const auto middle = run(4);
	const auto deep = run(8);
	const auto deepest = run(16);
	auto check_growth = [](idx_t a, idx_t b, idx_t c, idx_t d) {
		CAPTURE(a, b, c, d);
		REQUIRE(b > a);
		REQUIRE(c > b);
		REQUIRE(d > c);
		CHECK(c - b <= 2 * (b - a));
		CHECK(d - c <= 2 * (c - b));
	};
	check_growth(shallow.first, middle.first, deep.first, deepest.first);
	check_growth(shallow.second, middle.second, deep.second, deepest.second);
}

TEST_CASE("CBO bounds nested CTE seed work under sustained memory pressure", "[cbo][cbo_cte_pressure]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE pressure_input AS SELECT 42 AS k"));
	const auto block = BufferManager::GetBufferManager(*con.context).GetBlockAllocSize();
	const auto limit = GENERATE(1, 2, 3);
	const auto memory = limit == 1 ? idx_t(1) : limit == 2 ? block - 1 : block;
	CAPTURE(memory);
	auto run = [&](idx_t depth, idx_t allowance = 0) {
		CAPTURE(depth);
		string sql = "WITH q0 AS MATERIALIZED (SELECT k FROM pressure_input)";
		for (idx_t i = 1; i <= depth; i++) {
			sql += ",q" + to_string(i) + " AS MATERIALIZED (SELECT k FROM q" + to_string(i - 1) + ")";
		}
		sql += " SELECT k FROM q" + to_string(depth);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		Memo memo;
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(con, memo, sql, binder);
		SearchBudget budget(*con.context, allowance);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEnvironment environment;
		environment.resources.memory_limit_bytes = memory;
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required, environment);
		REQUIRE(result.best);
		if (allowance) {
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			auto &nested = *result.best->children.at(1);
			REQUIRE(nested.input.operation == CostOperation::CTE);
			bool attempted = false;
			for (auto &record : engine.GetOptimizationContext(nested.context).cost_contexts) {
				if (record->input.operation == CostOperation::CTE &&
				    record->input.cte_policy == CTEExecutionPolicy::MATERIALIZE) {
					attempted = true;
				}
			}
			CHECK(attempted);
		} else {
			CHECK(budget.GetConsumedWork() == 0);
		}
		auto contexts = engine.GetContextCount();
		auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.properties.always_require_rebind = false;
		auto &fixed = owner.physical_plan->Root();
		REQUIRE(SelectedPhysicalCount(fixed, PhysicalOperatorType::CTE) == depth + 1);
		con.Commit();
		auto rows = prepared->Execute();
		REQUIRE_NO_FAIL(*rows);
		REQUIRE(&owner.physical_plan->Root() == &fixed);
		REQUIRE(rows->Collection().Count() == 1);
		CHECK(rows->Collection().GetValue(0, 0) == Value::INTEGER(42));
		return contexts;
	};
	auto a = run(2), b = run(4), c = run(8), d = run(16);
	CAPTURE(a, b, c, d);
	CHECK(c - b <= 2 * (b - a));
	CHECK(d - c <= 2 * (c - b));
	run(2, 200000);
}

TEST_CASE("CBO nested CTE seeds preserve the materialization fallback until adaptive admission",
          "[cbo][cbo_cte_shared_safety]") {
	const bool constrained = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE seed_input AS SELECT 42 AS k"));
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root = BindSelectedQuery(con, memo,
	                              "WITH a AS MATERIALIZED (SELECT k FROM seed_input), "
	                              "b AS MATERIALIZED (SELECT k FROM a) SELECT k FROM b",
	                              binder);
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEnvironment environment;
	if (constrained) {
		environment.resources.memory_limit_bytes = 1;
	}
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required, environment);
	REQUIRE(result.best);
	CHECK(budget.GetConsumedWork() == 0);
	auto &nested = *result.best->children.at(1);
	REQUIRE(nested.input.operation == CostOperation::CTE);
	CHECK(nested.input.cte_policy == CTEExecutionPolicy::ADAPTIVE);
	bool attempted = false;
	for (auto &record : engine.GetOptimizationContext(nested.context).cost_contexts) {
		if (record->input.operation == CostOperation::CTE &&
		    record->input.cte_policy == CTEExecutionPolicy::MATERIALIZE) {
			attempted = true;
			CHECK(record->cost.rejection == CostRejection::MEMORY);
		}
	}
	CHECK(attempted == constrained);
	con.Rollback();
}

TEST_CASE("CBO staged CTE producer requests preserve job counts and selected costs",
          "[cbo][cbo_plan_selection][cbo_a54_cte_reoptimization]") {
	const auto pruning = GENERATE(false, true);
	const auto effects = GENERATE(false, true);
	CAPTURE(pruning, effects);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=1; CREATE TABLE t(k INTEGER,v INTEGER); INSERT INTO t VALUES (1,2),(0,3); CREATE SEQUENCE seq"));
	con.BeginTransaction();
	const string sql = "WITH q AS MATERIALIZED (SELECT k,v" + string(effects ? ",nextval('seq') n" : "") +
	                   " FROM t) SELECT v,k FROM q";
	struct Metrics {
		double cost;
		idx_t generated;
		idx_t jobs;
		idx_t records;
	};
	auto run = [&](idx_t allowance) {
		Memo memo;
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(con, memo, sql, binder);
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
		                       {1, OrderType::DESCENDING, OrderByNullType::NULLS_FIRST, ""}};
		required.order.scope = PropertyScope::GLOBAL;
		SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, nullptr, true);
		SearchResult result;
		for (idx_t step = 0; step < 4096; step++) {
			auto start = budget.GetConsumedWork();
			result = engine.OptimizeStages(root, required, {{SearchStageId(0), nullopt, allowance}});
			CHECK(budget.GetConsumedWork() - start <= allowance);
			REQUIRE(result.best);
			REQUIRE(result.best->IsExecutable());
			CHECK(result.best->properties.order == required.order);
			if (result.outcome == SearchOutcome::COMPLETED) {
				break;
			}
			REQUIRE(result.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
		}
		REQUIRE(result.outcome == SearchOutcome::COMPLETED);
		auto &records = engine.GetOptimizationContext(result.best->context).cost_contexts;
		Metrics metrics {result.best->cost.total, budget.GetConsumedWork(SearchWork::GENERATE), 0, records.size()};
		for (auto &event : engine.GetJobEvents()) {
			if (event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::REFINE_INPUT) {
				metrics.jobs++;
			}
		}
		CHECK((metrics.jobs > 0) == !effects);
		bool refined = false;
		for (auto &plan : records) {
			if (!plan->IsExecutable() || plan->enforcer || plan->children.size() != 2) {
				continue;
			}
			auto &order = plan->children[0]->key->required.order;
			if (order.keys.empty()) {
				continue;
			}
			auto expected = required.order;
			expected.keys[0].slot = 1;
			expected.keys[1].slot = 0;
			CHECK(order == expected);
			refined = true;
		}
		CHECK(refined == !effects);
		return metrics;
	};
	auto serial = run(200000);
	for (idx_t allowance : {17, 11, 7, 2}) {
		CAPTURE(allowance);
		auto resumed = run(allowance);
		CHECK(resumed.cost == serial.cost);
		CHECK(resumed.generated == serial.generated);
		CHECK(resumed.jobs == serial.jobs);
		CHECK(resumed.records == serial.records);
	}
	con.Rollback();
}

TEST_CASE("CBO CTE reoptimization maps consumer order and waits for a complete producer and query reselection",
          "[cbo][cbo_plan_selection][cbo_a54_cte_reoptimization]") {
	const auto quota = GENERATE(0, 200000);
	const auto pruning = GENERATE(false, true);
	const auto multiple = GENERATE(false, true);
	const auto effects = GENERATE(false, true);
	CAPTURE(quota, pruning, multiple, effects);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query(
	    "SET threads=2; CREATE TABLE cs_cte_reopt(k INTEGER,v INTEGER); "
	    "INSERT INTO cs_cte_reopt VALUES(2,2),(1,1),(1,3),(3,NULL),(NULL,4),(1,1); CREATE SEQUENCE cs_cte_reopt_seq"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k,v" + string(effects ? ",nextval('cs_cte_reopt_seq') n" : "") +
	                   " FROM cs_cte_reopt) " +
	                   string(multiple ? "SELECT a.k,b.v FROM q a JOIN q b ON a.k=b.v" : "SELECT k,v FROM q");
	auto expected =
	    con.Query(multiple ? "SELECT * FROM (VALUES (1,1),(1,1),(1,1),(1,1),(1,1),(1,1),(2,2),(3,3)) t(k,v) "
	                         "ORDER BY k ASC NULLS LAST,v DESC NULLS LAST"
	                       : "SELECT * FROM (VALUES (1,3),(1,1),(1,1),(2,2),(3,NULL),(NULL,4)) t(k,v) "
	                         "ORDER BY k ASC NULLS LAST,v DESC NULLS LAST");
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	bool consumer_sort = false;
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""},
		                       {1, OrderType::DESCENDING, OrderByNullType::NULLS_LAST, ""}};
		required.order.scope = PropertyScope::GLOBAL;
		SearchEngine engine(memo, statistics, budget, provider, pruning, 100000, nullptr, true);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		shared_ptr<const CostContext> baseline;
		shared_ptr<const CostContext> refined;
		for (auto &plan : engine.GetOptimizationContext(result.best->context).cost_contexts) {
			if (!plan->IsExecutable() || plan->enforcer || plan->children.size() != 2 ||
			    memo.GetOperatorSnapshot(plan->expression).GetOperator().type !=
			        LogicalOperatorType::LOGICAL_MATERIALIZED_CTE) {
				continue;
			}
			if (plan->children[0]->key->required.order.keys.empty()) {
				if (!baseline || plan->cost.total < baseline->cost.total) {
					baseline = plan;
				}
			} else if (!refined || plan->cost.total < refined->cost.total) {
				refined = plan;
			}
		}
		vector<SearchTaskId> jobs;
		vector<SearchTaskId> parents;
		for (auto &event : engine.GetJobEvents()) {
			if (event.type == SearchEventType::CREATED && event.key.type == SearchTaskType::REFINE_INPUT) {
				jobs.push_back(event.task);
			}
		}
		if (quota && !effects) {
			REQUIRE(baseline);
			REQUIRE(refined);
			REQUIRE_FALSE(jobs.empty());
			for (auto &event : engine.GetJobEvents()) {
				if (event.type == SearchEventType::WAITING &&
				    std::find(jobs.begin(), jobs.end(), event.dependency) != jobs.end()) {
					parents.push_back(event.task);
				}
			}
			CHECK_FALSE(parents.empty());
			bool resumed = false;
			for (auto &event : engine.GetJobEvents()) {
				resumed = resumed || (event.type == SearchEventType::RESUMED &&
				                      std::find(parents.begin(), parents.end(), event.task) != parents.end());
			}
			CHECK(resumed);
			auto &order = refined->children[0]->key->required.order;
			REQUIRE(order.keys.size() == 2);
			CHECK(order.keys[0].slot == 0);
			CHECK(order.keys[1].slot == 1);
			CHECK(order.keys[0].direction == OrderType::ASCENDING);
			CHECK(order.keys[1].direction == OrderType::DESCENDING);
			CHECK(refined->children[1]->key->inputs.cte_plans[0].producer == refined->children[0]);
			CHECK(refined->children[1]->context != baseline->children[1]->context);
			if (!multiple) {
				std::function<idx_t(const CostContext &)> sorts = [&](const CostContext &plan) {
					idx_t count = provider.GetParameters(plan).implementation == NativePhysicalImplementation::ORDER;
					for (auto &child : plan.children) {
						count += sorts(*child);
					}
					return count;
				};
				CHECK(sorts(*refined->children[1]) == 0);
				CHECK(sorts(*baseline->children[1]) == 1);
				CHECK(baseline->input.cte_delivery.buffered == 1);
				CHECK(refined->input.cte_delivery.buffered == 1);
				CHECK(refined->cost.total == Approx(baseline->cost.total));
			}
			CHECK(result.best->cost.total <= baseline->cost.total);
			CHECK(result.best->cost.total <= refined->cost.total);
		} else {
			CHECK_FALSE(refined);
			CHECK(jobs.empty());
		}
		if (quota) {
			REQUIRE(baseline);
			const auto before = budget.GetConsumedWork(SearchWork::GENERATE);
			auto refine = memo.GetPhysicalExpression(baseline->physical_expression).op->Refinement();
			REQUIRE(refine);
			REQUIRE(refine->slot == 0);
			auto task = refine->start(memo, statistics);
			auto serial = task->Next(*baseline, budget);
			const auto work = budget.GetConsumedWork(SearchWork::GENERATE) - before;
			REQUIRE(bool(serial) == !effects);
			if (serial) {
				REQUIRE(*serial == refined->children[0]->key->required);
			}
			for (idx_t allowance : {1, 2, 7}) {
				CAPTURE(allowance, work);
				auto start = budget.GetConsumedWork(SearchWork::GENERATE);
				optional<RequiredProperties> resumed;
				bool complete = false;
				task = refine->start(memo, statistics);
				for (idx_t step = 0; step <= work; step++) {
					SearchBudget::WorkScope scope(budget, allowance, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
					resumed = task->Next(*baseline, budget);
					if (!scope.IsSearchStopped()) {
						complete = true;
						break;
					}
					REQUIRE_FALSE(resumed);
				}
				REQUIRE(complete);
				REQUIRE(resumed == serial);
				CHECK(budget.GetConsumedWork(SearchWork::GENERATE) - start == work);
			}
		}
		auto chosen = refined ? refined : result.best;
		if (refined && !multiple) {
			consumer_sort = GENERATE(false, true);
			CAPTURE(consumer_sort);
			if (consumer_sort) {
				chosen = baseline;
			}
		}
		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *chosen, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	auto collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == fixed.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		config.get_result_collector = collector;
		auto result = prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		if (quota && !effects && !multiple) {
			auto &cte = fixed->Cast<PhysicalCTE>();
			REQUIRE(cte.exchange);
			// The batch-ordered result sink can accept a direct push when the producer sorts.
			const auto summary = cte.exchange->GetConsumerSummary();
			CAPTURE(consumer_sort, summary.direct, summary.buffered, summary.materialized);
			CHECK(summary.buffered == idx_t(consumer_sort));
			CHECK(summary.direct == idx_t(!consumer_sort));
			REQUIRE(cte.working_table);
			CHECK(cte.working_table->Count() == 0);
		}
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			for (idx_t col = 0; col < 2; col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
		if (effects) {
			config.get_result_collector = nullptr;
			auto sequence = con.Query("SELECT currval('cs_cte_reopt_seq')");
			REQUIRE_NO_FAIL(*sequence);
			CHECK(sequence->Collection().GetValue(0, 0) == Value::BIGINT((repeat + 1) * 6));
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

TEST_CASE("CBO CTE selection rejects a query that retained a different producer physical context",
          "[cbo][cbo_plan_selection][cbo_a54_cte_reoptimization]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_cte_mixed(k INTEGER); INSERT INTO cs_cte_mixed VALUES(2),(1)"));
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root =
	    BindSelectedQuery(con, memo, "WITH q AS MATERIALIZED (SELECT k FROM cs_cte_mixed) SELECT k FROM q", binder);
	SearchBudget budget(*con.context, 200000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto baseline = engine.Optimize(root, required);
	REQUIRE(baseline.best);
	REQUIRE_FALSE(baseline.best->enforcer);
	REQUIRE(baseline.best->children.size() == 2);
	auto producer_group = memo.GetChildGroups(baseline.best->expression)[0];
	RequiredProperties ordered;
	ordered.columns = provider.GetOutputColumns(producer_group, budget);
	ordered.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
	ordered.order.scope = PropertyScope::GLOBAL;
	auto producer = engine.Optimize(producer_group, ordered);
	REQUIRE(producer.best);
	auto mixed = make_shared_ptr<CostContext>(*baseline.best);
	mixed->children[0] = producer.best;
	REQUIRE_THROWS(NativePlanSelection::ExtractPhysicalTree(memo, root, *mixed, provider, budget, *binder));
	REQUIRE_THROWS_WITH(NativePlanSelection::ExtractPhysicalTree(memo, root, *mixed, provider, budget, *binder),
	                    Catch::Contains("different selected producer"));
	REQUIRE_NOTHROW(NativePlanSelection::ExtractPhysicalTree(memo, root, *baseline.best, provider, budget, *binder));
	con.Rollback();
}

TEST_CASE("CBO interrupted CTE refinement budgets retain a complete executable incumbent",
          "[cbo][cbo_plan_selection][cbo_a54_cte_reoptimization]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_cte_budget(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_budget VALUES(2,2),(1,1),(3,NULL)"));
	con.BeginTransaction();
	auto run = [&](idx_t quota) {
		Memo memo;
		shared_ptr<Binder> binder;
		auto root = BindSelectedQuery(
		    con, memo, "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_budget) SELECT k,v FROM q", binder);
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		required.order.keys = {{0, OrderType::ASCENDING, OrderByNullType::NULLS_LAST, ""}};
		required.order.scope = PropertyScope::GLOBAL;
		SearchEngine engine(memo, statistics, budget, provider, true, 100000, nullptr, true);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		CHECK(budget.GetConsumedWork() <= quota);
		vector<SearchTaskId> incomplete;
		for (auto &event : engine.GetJobEvents()) {
			if (event.key.type != SearchTaskType::REFINE_INPUT) {
				continue;
			}
			if (event.type == SearchEventType::CREATED) {
				incomplete.push_back(event.task);
			} else if (event.type == SearchEventType::COMPLETED) {
				incomplete.erase(std::remove(incomplete.begin(), incomplete.end(), event.task), incomplete.end());
			}
		}
		if (!incomplete.empty()) {
			CHECK(result.outcome == SearchOutcome::BUDGET_WITH_PLAN);
			CHECK(budget.IsExhausted());
		}
		auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
		auto physical = SealAndTranslate(*con.context, std::move(selected));
		CHECK(physical->Root().GetTypes() == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
		return std::make_pair(budget.GetConsumedWork(), !incomplete.empty());
	};
	auto total = run(200000).first;
	REQUIRE(total > 0);
	const auto step = MaxValue<idx_t>(1, total / 64);
	bool pending = false;
	for (idx_t quota = step; quota < total && !pending; quota += step) {
		CAPTURE(quota, total);
		pending = run(quota).second;
	}
	CHECK(pending);
	con.Rollback();
}

TEST_CASE("CBO CTE construction rejects changed planning policy before native dependencies",
          "[cbo][cbo_plan_selection][cbo_a54_cte_parameters]") {
	const auto threads = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET preserve_insertion_order=true; "
	                          "CREATE TABLE cs_cte_frozen(k INTEGER); INSERT INTO cs_cte_frozen VALUES(2),(1)"));
	con.BeginTransaction();
	Memo memo;
	shared_ptr<Binder> binder;
	auto root =
	    BindSelectedQuery(con, memo, "WITH q AS MATERIALIZED (SELECT k FROM cs_cte_frozen) SELECT k FROM q", binder);
	SearchBudget budget(*con.context, 200000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	SearchEngine engine(memo, statistics, budget, provider);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto selected = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
	static idx_t dependencies;
	dependencies = 0;
	std::function<void(LogicalOperator &)> instrument = [&](LogicalOperator &node) {
		if (node.type == LogicalOperatorType::LOGICAL_GET) {
			node.Cast<LogicalGet>().function.dependency = [](LogicalDependencyList &, const FunctionData *) {
				dependencies++;
			};
		}
		for (auto &child : node.children) {
			instrument(*child);
		}
	};
	selected =
	    NativePlanSelection::WithLogicalView(std::move(selected), instrument, [&]() { budget.RecordMandatoryWork(); });
	REQUIRE_NO_FAIL(con.Query(threads ? "SET threads=1" : "SET preserve_insertion_order=false"));
	REQUIRE_THROWS(SealAndTranslate(*con.context, std::move(selected)));
	CHECK(dependencies == 0);
	con.Rollback();
}

TEST_CASE("CBO fixed CTE graphs preserve all native adaptive fanout modes across executions",
          "[cbo][cbo_plan_selection][cbo_a54_cte_parameters]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	CAPTURE(mode);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE TABLE cs_cte_modes(k INTEGER,v INTEGER); "
	                          "INSERT INTO cs_cte_modes VALUES(1,10),(2,NULL),(NULL,30)"));
	const string body = "WITH q AS MATERIALIZED (SELECT k,v FROM cs_cte_modes) ";
	string sql;
	string oracle;
	if (mode == CTEExecutionMode::STREAMING_FANOUT) {
		sql = body + "SELECT sum(k) s FROM q";
		oracle = "SELECT 3::HUGEINT s";
	} else if (mode == CTEExecutionMode::MATERIALIZED) {
		sql = body + "SELECT a.k,a.v,b.k,b.v FROM (SELECT k,v FROM q ORDER BY k,v) a,"
		             "(SELECT k,v FROM q ORDER BY k,v) b ORDER BY a.k,a.v,b.k,b.v";
		oracle = "SELECT a.k,a.v,b.k,b.v FROM (VALUES (1,10),(2,NULL),(NULL,30)) a(k,v),"
		         "(VALUES (1,10),(2,NULL),(NULL,30)) b(k,v) ORDER BY a.k,a.v,b.k,b.v";
	} else {
		sql = body + "SELECT a.s,b.k,b.v FROM (SELECT sum(k) s FROM q) a,"
		             "(SELECT k,v FROM q ORDER BY k,v) b ORDER BY b.k,b.v";
		oracle = "SELECT 3::HUGEINT s,k,v FROM (VALUES (1,10),(2,NULL),(NULL,30)) t(k,v) ORDER BY k,v";
	}
	auto expected = con.Query(oracle);
	REQUIRE_NO_FAIL(*expected);
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	optional_ptr<PhysicalOperator> fixed;
	con.BeginTransaction();
	{
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 200000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto parameters = provider.GetParameters(*result.best).GetProgram<NativeCTEParameters>();
		REQUIRE(parameters);
		CHECK(parameters->threads == 2);
		CHECK(parameters->producer_types == vector<LogicalType> {LogicalType::INTEGER, LogicalType::INTEGER});
		CHECK(parameters->producer_source_order == result.best->children[0]->properties.native_source_order);
		CHECK(parameters->producer_batch_index == result.best->children[0]->properties.native_source_batch_index);
		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		REQUIRE(selected);
		CHECK(NativeBinding(*selected).Require<NativeCTEParameters>() == parameters);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		fixed = owner.physical_plan->Root();
		REQUIRE(fixed->type == PhysicalOperatorType::CTE);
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
		CHECK(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			for (idx_t col = 0; col < expected->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
		auto &cte = fixed->Cast<PhysicalCTE>();
		CHECK(cte.pipeline_selection_state == CTEPipelineSelectionState::RESOLVED);
		CHECK(cte.GetExecutionMode() == mode);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == (mode == CTEExecutionMode::STREAMING_FANOUT ? 0 : 3));
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
}

namespace {
struct CTELifecycleSource {
	static constexpr idx_t ROWS = 200000;
	enum class Fault : uint8_t { NONE, INTERRUPT, CONVERSION };
	struct Control {
		atomic<idx_t> active {0};
		atomic<idx_t> rows {ROWS};
		atomic<idx_t> initialized {0};
		atomic<idx_t> emitted {0};
		atomic<idx_t> memory_at_fault {0};
		atomic<idx_t> swap_at_eof {0};
		atomic<idx_t> columns_at_eof {0};
		atomic<Fault> fault {Fault::NONE};
		atomic<bool> wait_for_interrupt {false};
		atomic<bool> waiting {false};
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
			return control == other.Cast<Data>().control;
		}
	};
	struct State : GlobalTableFunctionState {
		explicit State(shared_ptr<Control> control_p) : control(std::move(control_p)), rows(control->rows.load()) {
			control->active++;
			control->initialized++;
			control->emitted = 0;
			control->memory_at_fault = 0;
			control->waiting = false;
		}
		~State() override {
			control->active--;
		}
		shared_ptr<Control> control;
		idx_t offset = 0;
		idx_t rows;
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
		if (state.offset >= 3 * STANDARD_VECTOR_SIZE) {
			if (state.control->wait_for_interrupt) {
				state.control->memory_at_fault = BufferManager::GetBufferManager(context).GetUsedMemory();
				state.control->waiting = true;
				const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
				while (state.control->wait_for_interrupt) {
					context.InterruptCheck();
					if (std::chrono::steady_clock::now() >= deadline) {
						throw InternalException("Timed out waiting for CTE lifecycle interrupt");
					}
					ThreadUtil::SleepMs(1);
				}
			}
			auto fault = state.control->fault.load();
			if (fault != Fault::NONE) {
				state.control->memory_at_fault = BufferManager::GetBufferManager(context).GetUsedMemory();
				if (fault == Fault::INTERRUPT) {
					context.Interrupt();
					context.InterruptCheck();
				}
				throw ConversionException("CTE lifecycle source failure");
			}
		}
		if (state.offset == state.rows) {
			auto &buffers = BufferManager::GetBufferManager(context);
			state.control->swap_at_eof = buffers.GetUsedSwap();
			state.control->columns_at_eof = buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
		}
		auto count = MinValue<idx_t>(STANDARD_VECTOR_SIZE, state.rows - state.offset);
		{
			auto integers = FlatVector::Writer<int64_t>(output.data[0], count);
			auto strings = FlatVector::Writer<string_t>(output.data[1], count);
			for (idx_t row = 0; row < count; row++) {
				auto i = state.offset + row;
				integers.WriteValue(int64_t(i));
				if (i % 17 == 0) {
					strings.WriteNull();
				} else {
					strings.WriteValue(string_t(string(64, char('a' + i % 26))));
				}
			}
		}
		state.offset += count;
		state.control->emitted = state.offset;
		output.SetChildCardinality(count);
	}
	static shared_ptr<Control> Register(Connection &con, bool known_cardinality = true) {
		auto control = make_shared_ptr<Control>();
		con.BeginTransaction();
		TableFunction function("cbo_cte_lifecycle_source", {}, Scan, Bind);
		function.supports_bind_data_copy = true;
		function.init_global = Init;
		function.function_info = make_shared_ptr<Info>(control);
		if (known_cardinality) {
			function.cardinality = [](ClientContext &, const FunctionData *) {
				return make_uniq<NodeStatistics>(ROWS);
			};
		}
		CreateTableFunctionInfo info(function);
		Catalog::GetSystemCatalog(*con.context).CreateTableFunction(*con.context, info);
		con.Commit();
		return control;
	}
};

struct CTELifecyclePlan {
	idx_t producer_batch = 0;
	double delivery_writes = 0;
	PipelineBroadcastExchangeConsumerSummary delivery;
	unique_ptr<PreparedStatement> prepared;
	optional_ptr<PhysicalOperator> root;
	CostEstimate cost;
};

string CTELifecycleQuery(CTEExecutionMode mode) {
	const string body = "WITH q AS MATERIALIZED (SELECT i,s FROM cbo_cte_lifecycle_source()) ";
	if (mode == CTEExecutionMode::STREAMING_FANOUT) {
		return body + "SELECT sum(i) n,sum(length(s)) bytes FROM q";
	}
	const string sorted = "(SELECT i,s FROM q ORDER BY i LIMIT 2)";
	if (mode == CTEExecutionMode::MATERIALIZED) {
		return body + "SELECT a.i,a.s,b.i,b.s FROM " + sorted + " a," + sorted + " b ORDER BY a.i,b.i";
	}
	return body + "SELECT a.n,b.i,b.s FROM (SELECT sum(i) n FROM q) a," + sorted + " b ORDER BY b.i";
}

unique_ptr<QueryResult> CTELifecycleExpected(Connection &con, CTEExecutionMode mode,
                                             idx_t rows = CTELifecycleSource::ROWS) {
	const auto sum = rows ? std::to_string(rows * (rows - 1) / 2) + "::HUGEINT" : "NULL::HUGEINT";
	if (mode == CTEExecutionMode::STREAMING_FANOUT) {
		const auto bytes = rows ? std::to_string(64 * (rows - (rows + 16) / 17)) + "::HUGEINT" : "NULL::HUGEINT";
		return con.Query("SELECT " + sum + " n," + bytes + " bytes");
	}
	const string first_rows = "(SELECT i,s FROM (VALUES (0::BIGINT,NULL::VARCHAR),(1,repeat('b',64))) t(i,s) "
	                          "WHERE i < " +
	                          std::to_string(rows) + ")";
	if (mode == CTEExecutionMode::MATERIALIZED) {
		return con.Query("SELECT a.i,a.s,b.i,b.s FROM " + first_rows + " a," + first_rows + " b ORDER BY a.i,b.i");
	}
	return con.Query("SELECT " + sum + " n,i,s FROM " + first_rows + " t ORDER BY i");
}

CTELifecyclePlan PrepareFixedSharingPlan(Connection &con, const string &sql, idx_t quota,
                                         PhysicalOperatorType root_type, bool unknown_source = false,
                                         bool verify_client_input = false,
                                         optional<CTEExecutionPolicy> execution_policy = nullopt) {
	CTELifecyclePlan result;
	result.prepared = con.Prepare(sql);
	REQUIRE_FALSE(result.prepared->HasError());
	con.BeginTransaction();
	{
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		if (unknown_source || verify_client_input) {
			CHECK(CostBasedOptimizer::CanOptimize(*con.context, *planner.plan));
			CHECK(CostBasedOptimizer::ShouldOptimize(*con.context, *planner.plan));
		}

		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, quota);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider, !execution_policy);
		auto selected = engine.Optimize(root, required);
		REQUIRE(selected.best);
		if (execution_policy) {
			const auto &candidates = engine.GetOptimizationContext(selected.best->context).cost_contexts;
			auto found = std::find_if(candidates.begin(), candidates.end(), [&](const auto &candidate) {
				return candidate->IsExecutable() && candidate->cost.feasible &&
				       candidate->input.operation == CostOperation::CTE &&
				       candidate->input.cte_policy == *execution_policy;
			});
			REQUIRE(found != candidates.end());
			selected.best = *found;
		}
		if (unknown_source) {
			CHECK(selected.best->cost.statistics_unknown);
			CHECK(selected.best->cost.memory_is_estimate);
			CHECK(selected.best->cost.memory_check_deferred);
			idx_t sources = 0;
			idx_t consumers = 0;
			std::function<void(const CostContext &)> inspect = [&](const CostContext &plan) {
				const auto type = memo.GetOperatorSnapshot(plan.expression).GetOperator().type;
				if (!plan.enforcer &&
				    (type == LogicalOperatorType::LOGICAL_GET || type == LogicalOperatorType::LOGICAL_CTE_REF)) {
					sources += type == LogicalOperatorType::LOGICAL_GET;
					consumers += type == LogicalOperatorType::LOGICAL_CTE_REF;
					CHECK_FALSE(plan.statistics->rows.IsValid());
					CHECK_FALSE(plan.baseline_statistics->rows.IsValid());
					CHECK(plan.cost.statistics_unknown);
				}
				for (auto &child : plan.children) {
					inspect(*child);
				}
			};
			inspect(*selected.best);
			CHECK(sources == 1);
			CHECK(consumers > 0);
			SearchEnvironment strict;
			strict.resources.require_known_memory = true;
			CHECK_FALSE(engine.Optimize(root, required, strict).best);
		}

		if (selected.best->input.operation == CostOperation::CTE) {
			result.producer_batch = selected.best->input.inputs[0].batch_rows;
			result.delivery_writes = selected.best->cost.write_bytes;
			for (auto &child : selected.best->children) {
				result.delivery_writes -= child->cost.write_bytes;
			}
		}
		result.delivery = selected.best->input.cte_delivery;
		result.cost = selected.best->cost;
		auto artifact =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(result.prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		result.root = owner.physical_plan->Root();
		REQUIRE(result.root->type == root_type);
		if (!quota) {
			CHECK(budget.GetConsumedWork() == 0);
		}
	}
	con.Commit();
	return result;
}

CTELifecyclePlan PrepareFixedCTEPlan(Connection &con, const string &sql, idx_t quota, bool unknown_source = false,
                                     bool verify_client_input = false,
                                     optional<CTEExecutionPolicy> execution_policy = nullopt) {
	return PrepareFixedSharingPlan(con, sql, quota, PhysicalOperatorType::CTE, unknown_source, verify_client_input,
	                               execution_policy);
}

void InterruptWaitingCTE(Connection &con, CTELifecyclePlan &plan, CTELifecycleSource::Control &control) {
	control.waiting = false;
	control.wait_for_interrupt = true;
	atomic<bool> finished {false};
	atomic<bool> interrupted_while_active {false};
	thread interrupter([&]() {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
		while (!finished && std::chrono::steady_clock::now() < deadline) {
			if (control.waiting) {
				interrupted_while_active = control.active == 1 && control.emitted == 3 * STANDARD_VECTOR_SIZE;
				con.Interrupt();
				return;
			}
			ThreadUtil::SleepMs(1);
		}
	});
	unique_ptr<QueryResult> failed;
	try {
		failed = plan.prepared->Execute();
	} catch (...) {
		finished = true;
		interrupter.join();
		throw;
	}
	finished = true;
	interrupter.join();
	control.wait_for_interrupt = false;
	REQUIRE(interrupted_while_active);
	REQUIRE(failed);
	REQUIRE(failed->HasError());
	CHECK(failed->GetErrorObject().Type() == ExceptionType::INTERRUPT);
	failed.reset();
}

void CheckCTELifecycleResult(QueryResult &result, QueryResult &expected, PhysicalOperator &root, CTEExecutionMode mode,
                             idx_t rows = CTELifecycleSource::ROWS) {
	REQUIRE_NO_FAIL(result);
	CHECK(result.GetTypes() == expected.GetTypes());
	REQUIRE(result.Collection().Count() == expected.Collection().Count());
	for (idx_t row = 0; row < expected.Collection().Count(); row++) {
		for (idx_t col = 0; col < expected.ColumnCount(); col++) {
			CHECK(Value::NotDistinctFrom(result.Collection().GetValue(col, row),
			                             expected.Collection().GetValue(col, row)));
		}
	}
	auto &cte = root.Cast<PhysicalCTE>();
	CHECK(cte.pipeline_selection_state == CTEPipelineSelectionState::RESOLVED);
	CHECK(cte.GetExecutionMode() == mode);
	REQUIRE(cte.exchange);
	CHECK(cte.exchange->RegisteredConsumerCount() == (mode == CTEExecutionMode::STREAMING_FANOUT ? 1 : 2));
	CHECK(cte.exchange->GetConsumerSummary().unresolved == 0);
	REQUIRE(cte.working_table);
	CHECK(cte.working_table->Count() == (mode == CTEExecutionMode::STREAMING_FANOUT ? 0 : rows));
}
} // namespace

TEST_CASE("CBO fixed independent and materialized aggregates preserve UNION ALL multiplicity",
          "[cbo][cbo_plan_selection][cbo_shared_aggregate_replay]") {
	const bool shared = GENERATE(false, true);
	CAPTURE(shared);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE share_input AS SELECT i % 4 AS k FROM range(100) t(i)"));
	const string branch = "SELECT k, count(*) AS n FROM share_input GROUP BY k";
	const auto sql = shared ? "WITH q AS MATERIALIZED (" + branch + ") SELECT * FROM q UNION ALL SELECT * FROM q"
	                        : branch + " UNION ALL " + branch;
	auto plan = shared ? PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::MATERIALIZE)
	                   : PrepareFixedSharingPlan(con, sql, 200000, PhysicalOperatorType::UNION);
	const idx_t producers = shared ? 1 : 2;
	CHECK(SelectedPhysicalCount(*plan.root, PhysicalOperatorType::TABLE_SCAN) == producers);
	CHECK(SelectedPhysicalCount(*plan.root, PhysicalOperatorType::HASH_GROUP_BY) +
	          SelectedPhysicalCount(*plan.root, PhysicalOperatorType::PERFECT_HASH_GROUP_BY) ==
	      producers);
	CHECK(SelectedPhysicalCount(*plan.root, PhysicalOperatorType::CTE_SCAN) == (shared ? 2 : 0));
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 8);
		REQUIRE(result->GetTypes() == vector<LogicalType> {LogicalType::BIGINT, LogicalType::BIGINT});
		vector<idx_t> counts(4, 0);
		for (idx_t row = 0; row < 8; row++) {
			const auto key = result->Collection().GetValue(0, row).GetValue<int64_t>();
			REQUIRE(key >= 0);
			REQUIRE(key < 4);
			counts[idx_t(key)]++;
			CHECK(result->Collection().GetValue(1, row) == Value::BIGINT(25));
		}
		CHECK(counts == vector<idx_t> {2, 2, 2, 2});
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(plan.prepared->GetName()));
		REQUIRE(&owner.physical_plan->Root() == plan.root.get());
		if (shared) {
			auto &cte = plan.root->Cast<PhysicalCTE>();
			REQUIRE(cte.working_table);
			CHECK(cte.working_table->Count() == 4);
			CHECK(cte.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
		}
	}
}

TEST_CASE("CBO CTE string storage accounts for descriptors and out-of-line payloads",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy][cbo_cte_string_storage]") {
	const auto size = GENERATE(idx_t(string_t::INLINE_LENGTH), idx_t(string_t::INLINE_LENGTH + 1), idx_t(64),
	                           idx_t(128), idx_t(257), idx_t(512), idx_t(0));
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto length = size ? size : buffers.GetBlockSize() + 17;
	const auto rows = size ? 15 * STANDARD_VECTOR_SIZE : 3;
	const bool nullable = (size == 64 || size == 128 || !size) && GENERATE(false, true);
	const auto valid = nullable ? (rows + 1) / 2 : rows;
	CAPTURE(length, nullable);
	auto value = "lpad(i::VARCHAR, " + to_string(length) + ", 'x')";
	if (nullable) {
		value = "IF(i%2=0, " + value + ", NULL)";
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cte_strings AS SELECT " + value + " k FROM range(" +
	                          to_string(rows) + ") t(i)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k FROM cte_strings) SELECT k FROM q";
	auto fixed = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::MATERIALIZE);
	auto adaptive = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = fixed.root->Cast<PhysicalCTE>();
	auto returned = fixed.prepared->Execute();
	REQUIRE_NO_FAIL(*returned);
	REQUIRE(returned->Collection().Count() == rows);
	REQUIRE(cte.working_table);
	REQUIRE(cte.working_table->Count() == rows);
	const auto bytes = cte.working_table->AllocationSize();
	idx_t reserved;
	if (length > buffers.GetBlockSize()) {
		REQUIRE(bytes == buffers.GetBlockSize() + valid * AlignValue(length));
		reserved = buffers.GetBlockAllocSize() +
		           valid * BufferManager::GetAllocSize(AlignValue(length) + Storage::DEFAULT_BLOCK_HEADER_SIZE);
	} else {
		REQUIRE(bytes % buffers.GetBlockSize() == 0);
		reserved = bytes / buffers.GetBlockSize() * buffers.GetBlockAllocSize();
	}
	CHECK(fixed.cost.memory_is_estimate);
	CHECK(fixed.cost.GetRequiredPeakMemory() == reserved);
	REQUIRE(adaptive.cost.deferred_memory);
	CHECK(adaptive.delivery.buffered == 1);
	CHECK(adaptive.cost.deferred_memory->retained_bytes == reserved);
	CHECK(adaptive.cost.deferred_memory->conditional_peak_bytes ==
	      reserved + MaxValue<idx_t>(rows, STANDARD_VECTOR_SIZE) * sizeof(string_t));
	CHECK(adaptive.cost.GetRequiredPeakMemory() == 0);
	auto other = adaptive.prepared->Execute();
	REQUIRE_NO_FAIL(*other);
	REQUIRE(other->Collection().Count() == rows);
	for (auto &result : {reference<QueryResult>(*returned), reference<QueryResult>(*other)}) {
		idx_t row = 0;
		while (auto chunk = result.get().Fetch()) {
			for (idx_t i = 0; i < chunk->size(); i++) {
				const auto index = row++;
				if (nullable && index % 2) {
					REQUIRE(chunk->GetValue(0, i).IsNull());
					continue;
				}
				const auto suffix = to_string(index);
				REQUIRE(chunk->GetValue(0, i) == Value(string(length - suffix.size(), 'x') + suffix));
			}
		}
		CHECK(row == rows);
	}
}

TEST_CASE("CBO CTE mixed oversized strings reserve dedicated buffers only for long values",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy][cbo_cte_string_storage]") {
	const idx_t small = GENERATE(8, 64);
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto large = buffers.GetBlockSize() + 17;
	const idx_t rows = 8;
	CAPTURE(small);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cte_strings AS SELECT lpad(i::VARCHAR, IF(i%2=0," +
	                          to_string(large) + "," + to_string(small) + "), 'x') k FROM range(" + to_string(rows) +
	                          ") t(i)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k FROM cte_strings) SELECT k FROM q";
	auto fixed = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::MATERIALIZE);
	auto adaptive = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = fixed.root->Cast<PhysicalCTE>();
	auto returned = fixed.prepared->Execute();
	REQUIRE_NO_FAIL(*returned);
	REQUIRE(returned->Collection().Count() == rows);
	REQUIRE(cte.working_table);
	REQUIRE(cte.working_table->Count() == rows);
	const auto bytes = cte.working_table->AllocationSize();
	const auto ordinary = small <= string_t::INLINE_LENGTH ? 1 : 1 + rows / 2;
	REQUIRE(bytes == ordinary * buffers.GetBlockSize() + rows / 2 * AlignValue(large));
	const auto reserved =
	    ordinary * buffers.GetBlockAllocSize() +
	    rows / 2 * BufferManager::GetAllocSize(AlignValue(large) + Storage::DEFAULT_BLOCK_HEADER_SIZE);
	CHECK(fixed.cost.memory_is_estimate);
	CHECK(fixed.cost.GetRequiredPeakMemory() == reserved);
	REQUIRE(adaptive.cost.deferred_memory);
	CHECK(adaptive.delivery.buffered == 1);
	CHECK(adaptive.cost.deferred_memory->retained_bytes == reserved);
	CHECK(adaptive.cost.deferred_memory->conditional_peak_bytes == reserved + STANDARD_VECTOR_SIZE * sizeof(string_t));
	CHECK(adaptive.cost.GetRequiredPeakMemory() == 0);
	auto other = adaptive.prepared->Execute();
	REQUIRE_NO_FAIL(*other);
	REQUIRE(other->Collection().Count() == rows);
	for (auto &result : {reference<QueryResult>(*returned), reference<QueryResult>(*other)}) {
		idx_t row = 0;
		while (auto chunk = result.get().Fetch()) {
			for (idx_t i = 0; i < chunk->size(); i++) {
				const auto length = row % 2 == 0 ? large : small;
				const auto suffix = to_string(row++);
				REQUIRE(chunk->GetValue(0, i) == Value(string(length - suffix.size(), 'x') + suffix));
			}
		}
		CHECK(row == rows);
	}
}

TEST_CASE("CBO CTE heaps follow the observed bytes of mixed length columns",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy][cbo_cte_string_storage]") {
	const bool reverse = GENERATE(false, true);
	const idx_t profile = GENERATE(0, 1, 2);
	const idx_t short_a = profile ? string_t::INLINE_LENGTH : 16;
	const idx_t long_a = profile == 0 ? 208 : profile == 1 ? string_t::INLINE_LENGTH + 1 : 512;
	const idx_t short_b = profile ? 8 : 32;
	const idx_t long_b = profile == 0 ? 288 : profile == 1 ? 257 : 1024;
	CAPTURE(reverse, profile);
	DuckDB db(nullptr);
	Connection con(db);
	const auto rows = 8 * STANDARD_VECTOR_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE mixed AS SELECT "
	                          "lpad(i::VARCHAR, IF(i%4=0," +
	                          to_string(long_a) + "," + to_string(short_a) +
	                          "), 'x') a, "
	                          "lpad(i::VARCHAR, IF(i%4=0," +
	                          to_string(long_b) + "," + to_string(short_b) + "), 'y') b FROM range(" + to_string(rows) +
	                          ") t(i)"));
	const string sql =
	    string("WITH q AS MATERIALIZED (SELECT ") + (reverse ? "b,a" : "a,b") + " FROM mixed) SELECT a,b FROM q";
	auto fixed = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::MATERIALIZE);
	auto adaptive = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = fixed.root->Cast<PhysicalCTE>();
	auto result = fixed.prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(cte.working_table);
	REQUIRE(cte.working_table->Count() == rows);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto bytes = cte.working_table->AllocationSize();
	REQUIRE(bytes % buffers.GetBlockSize() == 0);
	const auto reserved = bytes / buffers.GetBlockSize() * buffers.GetBlockAllocSize();
	CHECK(fixed.cost.memory_is_estimate);
	CHECK(fixed.cost.GetRequiredPeakMemory() == reserved);
	REQUIRE(adaptive.cost.deferred_memory);
	CHECK(adaptive.delivery.buffered == 1);
	CHECK(adaptive.cost.deferred_memory->retained_bytes == reserved);
	CHECK(adaptive.cost.deferred_memory->conditional_peak_bytes == reserved + 2 * rows * sizeof(string_t));
	CHECK(adaptive.cost.GetRequiredPeakMemory() == 0);
	auto other = adaptive.prepared->Execute();
	REQUIRE_NO_FAIL(*other);
	for (auto &output : {reference<QueryResult>(*result), reference<QueryResult>(*other)}) {
		idx_t row = 0;
		while (auto chunk = output.get().Fetch()) {
			for (idx_t i = 0; i < chunk->size(); i++, row++) {
				const auto suffix = to_string(row);
				const auto wide = row % 4 == 0;
				REQUIRE(chunk->GetValue(0, i) ==
				        Value(string((wide ? long_a : short_a) - suffix.size(), 'x') + suffix));
				REQUIRE(chunk->GetValue(1, i) ==
				        Value(string((wide ? long_b : short_b) - suffix.size(), 'y') + suffix));
			}
		}
		CHECK(row == rows);
	}
}

TEST_CASE("CBO CTE storage does not divide full scan string totals by a limited row count",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy][cbo_cte_string_storage]") {
	DuckDB db(nullptr);
	Connection con(db);
	const auto rows = 8 * STANDARD_VECTOR_SIZE;
	// The prefix averages 104 bytes. Using the full column total for this prefix would predict 120.
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE limited_strings AS SELECT "
	                          "lpad(i::VARCHAR, IF(i<" +
	                          to_string(rows) +
	                          " AND i%2=0,192,16), 'z') k "
	                          "FROM range(" +
	                          to_string(2 * rows) + ") t(i)"));
	const auto sql =
	    "WITH q AS MATERIALIZED (SELECT k FROM limited_strings LIMIT " + to_string(rows) + ") SELECT k FROM q";
	auto fixed = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::MATERIALIZE);
	auto &cte = fixed.root->Cast<PhysicalCTE>();
	auto result = fixed.prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(cte.working_table);
	REQUIRE(cte.working_table->Count() == rows);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto bytes = cte.working_table->AllocationSize();
	REQUIRE(bytes % buffers.GetBlockSize() == 0);
	CHECK(fixed.cost.GetRequiredPeakMemory() == bytes / buffers.GetBlockSize() * buffers.GetBlockAllocSize());
	idx_t row = 0;
	while (auto chunk = result->Fetch()) {
		for (idx_t i = 0; i < chunk->size(); i++, row++) {
			const auto suffix = to_string(row);
			REQUIRE(chunk->GetValue(0, i) == Value(string((row % 2 ? 16 : 192) - suffix.size(), 'z') + suffix));
		}
	}
	CHECK(row == rows);
}

static void CheckCTEFanout(PhysicalCTE &cte, const CTELifecycleSource::Control &control, idx_t run, bool adaptive,
                           idx_t buffered_rows) {
	const auto rows = CTELifecycleSource::ROWS;
	const bool buffered = buffered_rows > 0;
	CHECK(control.active == 0);
	CHECK(control.initialized == run + 1);
	CHECK(control.emitted == rows);
	REQUIRE(cte.working_table);
	CHECK(cte.working_table->Count() == (adaptive ? 0 : rows));
	if (!adaptive) {
		CHECK(cte.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
		return;
	}
	REQUIRE(cte.exchange);
	CHECK(cte.GetExecutionMode() == CTEExecutionMode::STREAMING_FANOUT);
	const auto summary = cte.exchange->GetConsumerSummary();
	CHECK(summary.direct == (buffered ? 1 : 2));
	CHECK(summary.buffered == (buffered ? 1 : 0));
	CHECK(summary.materialized == 0);
	CHECK(summary.unresolved == 0);
	for (idx_t idx = 0; idx < 2; idx++) {
		const auto mode = cte.exchange->GetConsumerMode(idx);
		const auto progress = cte.exchange->ScanProgress(idx, 0);
		REQUIRE(progress.IsValid());
		CHECK(progress.total == double(rows));
		// Direct pushes bypass the exchange scan counter.
		CHECK(progress.done == (mode == PipelineBroadcastExchangeConsumerMode::BUFFERED ? double(buffered_rows) : 0));
	}
}

TEST_CASE("CBO evaluates repeated case conversions on the consumer side of a CTE exchange",
          "[cbo][cbo_filter_reuse_exchange]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_cbo=true;"
	                          "CREATE TABLE words AS SELECT CASE i%4 WHEN 0 THEN NULL WHEN 1 THEN 'Ab' "
	                          "WHEN 2 THEN 'CD' ELSE 'AB' END s FROM range(8192) t(i)"));
	const string sql = "WITH t AS MATERIALIZED (SELECT s FROM words) "
	                   "SELECT sum(length(lower(s))) FROM t WHERE lower(s)='ab'";
	auto plan = PrepareFixedCTEPlan(con, sql, 300000, false, true, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::HUGEINT(8192)}));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->RegisteredConsumerCount() == 1);
		CHECK(cte.exchange->GetConsumerSummary().unresolved == 0);
	}
}

TEST_CASE("CBO prices grouped CTE inputs alongside direct and materialized consumers",
          "[cbo][cbo_plan_selection][cbo_cte_grouped_readers]") {
	const auto shape = GENERATE(0, 1, 2);
	const auto threads = GENERATE(1, 2);
	CAPTURE(shape, threads);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads) +
	                          "; CREATE TABLE t AS SELECT (i%4)::INTEGER k FROM range(8192) t(i)"));
	const string body = "WITH q AS MATERIALIZED (SELECT k FROM t) ";
	const string first = "SELECT k,count(*) FROM q GROUP BY k";
	const string second = shape == 0   ? "SELECT k%4,count(*) FROM q GROUP BY k%4"
	                      : shape == 1 ? "SELECT k,1::BIGINT FROM q"
	                                   : "SELECT k,count(*) FROM (SELECT k+1 k FROM q) p GROUP BY k";
	auto plan = PrepareFixedCTEPlan(con, body + first + " UNION ALL " + second, 200000, false, false,
	                                CTEExecutionPolicy::ADAPTIVE);
	const auto hash = SelectedPhysicalCount(*plan.root, PhysicalOperatorType::HASH_GROUP_BY);
	const auto perfect = SelectedPhysicalCount(*plan.root, PhysicalOperatorType::PERFECT_HASH_GROUP_BY);
	CAPTURE(hash, perfect);
	REQUIRE(hash + perfect == idx_t(shape == 1 ? 1 : 2));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == idx_t(shape == 1 ? 8196 : 8));
		vector<idx_t> counts(5, 0);
		for (idx_t i = 0; i < result->Collection().Count(); i++) {
			const auto k = result->Collection().GetValue(0, i).GetValue<int32_t>();
			REQUIRE(k >= 0);
			REQUIRE(k < 5);
			counts[k]++;
			REQUIRE(result->Collection().GetValue(1, i) == Value::BIGINT(shape == 1 && i >= 4 ? 1 : 2048));
		}
		for (idx_t k = 0; k < 5; k++) {
			CHECK(counts[k] == idx_t(k < 4) + (shape == 1 ? 2048 * idx_t(k < 4) : idx_t(shape == 2 ? k > 0 : k < 4)));
		}
		REQUIRE(cte.exchange);
		const auto summary = cte.exchange->GetConsumerSummary();
		CHECK(summary.direct == idx_t(shape == 1 ? 1 : 2));
		CHECK(summary.materialized == idx_t(shape == 1));
		CHECK(plan.delivery.direct == summary.direct);
		CHECK(plan.delivery.materialized == summary.materialized);
		CHECK(plan.delivery_writes == double((shape == 1 ? 8192 : 0) * sizeof(int32_t)));
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == idx_t(shape == 1 ? 8192 : 0));
	}
}

TEST_CASE("CBO limits above grouped CTE sinks do not bound their inputs",
          "[cbo][cbo_plan_selection][cbo_cte_grouped_readers][cbo_cte_sink_limit]") {
	const auto threads = GENERATE(1, 2);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=" + to_string(threads) + "; CREATE TABLE t AS SELECT i%4 k FROM range(8192) t(i)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k FROM t) "
	                   "(SELECT k,count(*) FROM q GROUP BY k LIMIT 2) UNION ALL "
	                   "SELECT k,count(*) FROM q GROUP BY k";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(SelectedPhysicalCount(cte, PhysicalOperatorType::STREAMING_LIMIT) == 1);
	for (idx_t run = 0; run < 2; run++) {
		CAPTURE(threads, run);
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 6);
		vector<idx_t> counts(4, 0);
		for (idx_t i = 0; i < 6; i++) {
			auto key = result->Collection().GetValue(0, i).GetValue<int64_t>();
			REQUIRE(key >= 0);
			REQUIRE(key < 4);
			counts[idx_t(key)]++;
			CHECK(result->Collection().GetValue(1, i) == Value::BIGINT(2048));
		}
		for (auto count : counts) {
			CHECK(count >= 1);
			CHECK(count <= 2);
		}
		REQUIRE(cte.exchange);
		const auto actual = cte.exchange->GetConsumerSummary();
		REQUIRE(actual.direct == 2);
		CHECK(plan.delivery.direct == actual.direct);
		CHECK(plan.delivery_writes == 0);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == 0);
	}
}

TEST_CASE("CBO prices the nearest aggregate sink for nested CTE consumers",
          "[cbo][cbo_plan_selection][cbo_cte_grouped_readers][cbo_cte_nested_sinks]") {
	const auto threads = GENERATE(1, 2);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads) +
	                          "; CREATE TABLE t AS SELECT CASE WHEN i%5=0 THEN NULL ELSE i%257 END x,"
	                          "i%509 y FROM range(65536) t(i)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT x,y FROM t) "
	                   "SELECT a.n,b.n FROM (SELECT count(x) n FROM (SELECT x FROM q GROUP BY x) dx) a,"
	                   "(SELECT count(y) n FROM (SELECT y FROM q GROUP BY y) dy) b";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(plan.cost.memory_check_deferred);
	REQUIRE(cte.direct_grouped_consumers == 2);
	REQUIRE(plan.cost.deferred_memory);
	CHECK(plan.cost.deferred_memory->retained_bytes == 0);
	for (idx_t run = 0; run < 2; run++) {
		CAPTURE(threads, run);
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(257));
		CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(509));
		REQUIRE(cte.exchange);
		const auto summary = cte.exchange->GetConsumerSummary();
		REQUIRE(summary.direct == 2);
		CHECK(plan.delivery.direct == summary.direct);
		CHECK(plan.delivery_writes == 0);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == 0);
	}
}

TEST_CASE("CBO excludes ordered group projections from direct CTE delivery",
          "[cbo][cbo_plan_selection][cbo_cte_grouped_readers]") {
	const bool extracted = GENERATE(false, true);
	CAPTURE(extracted);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; CREATE SEQUENCE delivery_seq"));
	const string key = "(nextval('delivery_seq')%4)::INTEGER";
	const auto grouped = extracted ? "SELECT count(*) FROM q GROUP BY " + key
	                               : "SELECT count(*) FROM (SELECT " + key + " AS k FROM q) p GROUP BY k";
	const auto sql =
	    "WITH q AS MATERIALIZED (SELECT i FROM range(8192) t(i)) " + grouped + " UNION ALL SELECT i FROM q";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	REQUIRE(plan.delivery.direct == 0);
	CHECK(plan.root->Cast<PhysicalCTE>().direct_grouped_consumers == 0);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 8196);
		for (idx_t i = 0; i < 4; i++) {
			CHECK(result->Collection().GetValue(0, i) == Value::BIGINT(2048));
		}
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->GetConsumerSummary().direct == 0);
		auto sequence = con.Query("SELECT currval('delivery_seq')");
		REQUIRE_NO_FAIL(*sequence);
		CHECK(sequence->Collection().GetValue(0, 0) == Value::BIGINT(8192 * (run + 1)));
	}
}

TEST_CASE("CBO direct CTE consumers share producer chunks with independent filters and buffered prefixes",
          "[cbo][cbo_plan_selection][cbo_cte_direct]") {
	const bool buffered = GENERATE(false, true);
	const bool adaptive = GENERATE(false, true);
	CAPTURE(buffered, adaptive);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	const string body = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) ";
	const string left = "(SELECT sum(i) n FROM q WHERE i % 2 = 0) a";
	const string right = buffered ? "(SELECT i AS n FROM q LIMIT 1) b" : "(SELECT sum(i) n FROM q WHERE i % 2 = 1) b";
	const auto sql = body + "SELECT a.n,b.n FROM " + left + ", " + right;
	const auto policy = adaptive ? CTEExecutionPolicy::ADAPTIVE : CTEExecutionPolicy::MATERIALIZE;
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, policy);
	CHECK(plan.delivery.direct == (adaptive ? (buffered ? 1 : 2) : 0));
	CHECK(plan.delivery.buffered == idx_t(adaptive && buffered));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	const auto rows = CTELifecycleSource::ROWS;
	const auto copies = adaptive ? (buffered ? 2 : 0) : 1;
	CHECK(plan.delivery_writes == double(copies * rows * sizeof(int64_t)));
	const auto half = rows / 2;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::HUGEINT(half * (half - 1)));
		CHECK(result->Collection().GetValue(1, 0) == (buffered ? Value::BIGINT(0) : Value::HUGEINT(half * half)));
		CheckCTEFanout(cte, *control, run, adaptive, buffered ? STANDARD_VECTOR_SIZE : 0);
	}
}

TEST_CASE("CBO direct and buffered CTE consumers preserve nullable strings across chunk reuse",
          "[cbo][cbo_plan_selection][cbo_cte_strings_fanout]") {
	const bool buffered = GENERATE(false, true);
	const bool adaptive = GENERATE(false, true);
	CAPTURE(buffered, adaptive);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	const idx_t prefix = STANDARD_VECTOR_SIZE + 1;
	const string body = "WITH q AS MATERIALIZED (SELECT i,s FROM cbo_cte_lifecycle_source()) ";
	const string left = "(SELECT sum(length(s)) n FROM q) a";
	const string right =
	    buffered ? "(SELECT i,s FROM q LIMIT " + to_string(prefix) + ") b" : "(SELECT count(s) i, max(s) s FROM q) b";
	const auto sql = body + "SELECT a.n,b.i,b.s FROM " + left + ", " + right;
	const auto policy = adaptive ? CTEExecutionPolicy::ADAPTIVE : CTEExecutionPolicy::MATERIALIZE;
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, policy);
	CHECK(plan.delivery.direct == (adaptive ? (buffered ? 1 : 2) : 0));
	CHECK(plan.delivery.buffered == idx_t(adaptive && buffered));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	const auto rows = CTELifecycleSource::ROWS;
	const auto valid = rows - (rows + 16) / 17;
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	auto column_memory = [&] {
		return buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
	};
	const auto baseline = column_memory();
	for (idx_t run = 0; run < 2; run++) {
		{
			auto result = plan.prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == (buffered ? prefix : 1));
			auto values = result->Collection().GetRows();
			for (idx_t row = 0; row < result->Collection().Count(); row++) {
				CHECK(values.GetValue(0, row) == Value::HUGEINT(64 * valid));
				CHECK(values.GetValue(1, row) == Value::BIGINT(buffered ? row : valid));
				auto str = values.GetValue(2, row);
				if (buffered && row % 17 == 0) {
					CHECK(str.IsNull());
				} else {
					CHECK(str == Value(string(64, buffered ? char('a' + row % 26) : 'z')));
				}
			}
		}
		CheckCTEFanout(cte, *control, run, adaptive, buffered ? 2 * STANDARD_VECTOR_SIZE : 0);
		// The cross product retains its RHS across executions. Isolate it after the last replay.
		if (run == 1) {
			auto &body_root = cte.children[1].get();
			auto &cross = body_root.type == PhysicalOperatorType::PROJECTION ? body_root.children[0].get() : body_root;
			REQUIRE(cross.type == PhysicalOperatorType::CROSS_PRODUCT);
			REQUIRE(cross.sink_state);
			const auto held = column_memory();
			cross.sink_state.reset();
			CHECK(column_memory() < held);
			const auto blocks = cte.working_table->AllocationSize() / buffers.GetBlockSize();
			CHECK(column_memory() == baseline + blocks * buffers.GetBlockAllocSize());
		}
	}
}

TEST_CASE("CBO prices small producer batches at the selected cross product boundaries",
          "[cbo][cbo_plan_selection][cbo_cte_small_batches]") {
	const auto shape = GENERATE(0, 1, 2);
	const bool swapped = GENERATE(false, true);
	const idx_t width = STANDARD_VECTOR_SIZE / 4;
	const idx_t batches = 2 * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 3;
	const auto rows = width * batches;
	CAPTURE(shape, swapped, width, batches);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const auto left = swapped ? batches : width;
	const auto right = swapped ? width : batches;
	const auto body = "WITH q AS MATERIALIZED (SELECT a.i + b.j AS k FROM range(" + to_string(left) + ") a(i), range(" +
	                  to_string(right) + ") b(j)) ";
	const vector<string> queries {"SELECT k FROM q LIMIT 1",
	                              "SELECT k FROM q LIMIT 1 OFFSET " +
	                                  to_string(width * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS),
	                              "(SELECT k FROM q LIMIT 1) UNION ALL (SELECT k FROM q LIMIT 2)"};
	auto plan = PrepareFixedCTEPlan(con, body + queries[shape], 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	const auto expected = shape == 2 ? batches : (shape + 1) * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == (shape == 2 ? 3 : 1));
		REQUIRE(cte.exchange);
		REQUIRE(cte.exchange->GetConsumerSummary().buffered == (shape == 2 ? 2 : 1));
		REQUIRE(cte.exchange->AppendedChunkCount() == expected);
		CHECK(cte.working_table->Count() == 0);
		const auto copied = expected * width + (shape == 2 ? rows : 0);
		CHECK(plan.delivery_writes == double(copied * sizeof(int64_t)));
	}
}

TEST_CASE("CBO prices nested cross products using streamed and materialized batch boundaries",
          "[cbo][cbo_plan_selection][cbo_cte_nested_cross]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const idx_t batch = STANDARD_VECTOR_SIZE / 4;
	const idx_t fill = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	const idx_t repeats = 2 * fill + 3;
	auto cross = [](idx_t rows, idx_t copies) {
		return "SELECT i FROM range(" + to_string(rows) + ") t(i), range(" + to_string(copies) + ") u(j)";
	};
	auto check = [&](const string &product, idx_t offset, idx_t value, idx_t chunks, idx_t rows) {
		CAPTURE(product, offset, chunks, rows);
		const auto sql = "WITH q AS MATERIALIZED (SELECT l.i FROM " + product + ") SELECT i FROM q LIMIT 1 OFFSET " +
		                 to_string(offset);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(value));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	};
	const auto streamed = "(" + cross(batch, repeats) + ") l";
	const auto larger = batch + batch / 2;
	const auto packed = "range(" + to_string(repeats) + ") r(k), (" + cross(batch, 3) + ") l";
	const auto branches = "(" + cross(batch / 2, 3) + " UNION ALL " + cross(batch, repeats) + ") l, range(2) r(k)";
	const auto prior = 2 * (batch / 2) * 3;
	for (idx_t window : {0, 1}) {
		const auto start = window * fill;
		const auto end = start + fill;
		check(streamed + ", range(2) r(k)", start * batch, 0, end, end * batch);
		check(streamed + ", range(" + to_string(larger) + ") r(k)", start * larger, start, end, end * larger);
		check(packed, start * 3 * batch, 0, end, end * 3 * batch);
		check(branches, prior + start * batch, 0, 6 + end, prior + end * batch);
	}
	// Reversing the first product packs the right input into full vectors and one short tail.
	const auto reversed = "range(2) r(k), " + streamed;
	check(reversed, 0, 0, fill, fill * STANDARD_VECTOR_SIZE);
	check(reversed, fill * STANDARD_VECTOR_SIZE, 0, 2 * ((repeats + 3) / 4), 2 * repeats * batch);
}

TEST_CASE("CBO fills buffered CTE windows across unequal batches in one cross product pipeline",
          "[cbo][cbo_plan_selection][cbo_cte_uneven_batches]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto check = [&](const string &body, idx_t offset, idx_t value, idx_t chunks, idx_t rows) {
		CAPTURE(body, offset, value, chunks, rows);
		const auto sql = "WITH q AS MATERIALIZED (" + body + ") SELECT i FROM q LIMIT 1 OFFSET " + to_string(offset);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(value));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	};
	// Two 384-row chunks, 62 full 512-row chunks, then two 384-row chunks.
	const string body = "SELECT i FROM (SELECT i FROM range(512) t(i), range(67) u(j) "
	                    "LIMIT 16640 OFFSET 128) l, range(2) r(k)";
	check(body, 0, 128, 32, 16128);
	check(body, 16127, 511, 32, 16128);
	check(body, 16128, 0, 64, 32512);
	check(body, 32511, 511, 64, 32512);
	check(body, 32512, 0, 66, 33280);
	check(body, 33279, 383, 66, 33280);
	check(body + " LIMIT 30000 OFFSET 1", 0, 129, 32, 16127);
	check(body + " LIMIT 30000 OFFSET 768", 0, 0, 32, 16384);
	check("SELECT i FROM range(2304) t(i), range(37) r(k)", 65536, 0, 64, 37 * 2048 + 27 * 256);
}

TEST_CASE("CBO distinguishes cached small cross product batches from early stopping pipelines",
          "[cbo][cbo_plan_selection][cbo_cte_cache_batches]") {
	const bool cache = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=" + string(cache ? "true" : "false")));
	auto check = [&](const string &body, idx_t offset, idx_t value, idx_t chunks, idx_t rows) {
		CAPTURE(cache, body, offset);
		const auto sql = "WITH q AS MATERIALIZED (" + body + ") SELECT i FROM q LIMIT 1 OFFSET " + to_string(offset);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(value));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	};
	for (idx_t width : {63, 64, 65}) {
		const string product = "SELECT i FROM range(" + to_string(width) + ") t(i), range(61) r(k)";
		const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * width;
		const bool merged = cache && width <= CachingPhysicalOperator::CACHE_THRESHOLD;
		check(product, 0, 0, merged ? 2 : 32, merged ? width * 61 : window);
		check(product, window, 0, merged ? 2 : 61, width * 61);
		const auto limited = product + " LIMIT 3500 OFFSET 5";
		check(limited, 0, 5, 32, window - 5);
		check(limited, window - 5, 0, (3505 + width - 1) / width, 3500);
		check("SELECT i FROM range(7) t(i) UNION ALL " + product + " LIMIT 3500 OFFSET 12", 0, 5, 32, window - 5);
	}
	// 63-row chunks fill 2016 rows before the cache flushes. The outer product repeats each chunk 20 times.
	const string nested = "SELECT i FROM (SELECT i FROM range(63) t(i), range(61) r(k)) l, range(20) z(w)";
	const idx_t boundary = cache ? 20 * 2016 + 12 * 1827 : 32 * 63;
	check(nested, boundary - 1, 62, 32, boundary);
	check(nested, boundary, 0, cache ? 40 : 64, cache ? 20 * 63 * 61 : 64 * 63);
	check(nested + " LIMIT 70000", 0, 0, 32, 32 * 63);
}

TEST_CASE("CBO checks all cross product columns before caching projected CTE batches",
          "[cbo][cbo_plan_selection][cbo_cte_cache_types]") {
	const bool left = GENERATE(false, true);
	const string payload = GENERATE("struct_pack(v := i)", "[i]", "[i]::BIGINT[1]", "struct_pack(v := [i])",
	                                "map([i],[i])", "i::VARIANT", "struct_pack(v := i::VARIANT)");
	const bool cached = payload == "struct_pack(v := i)";
	CAPTURE(left, payload);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	const string typed = "(SELECT i," + payload + " AS payload FROM range(" + (left ? "63" : "61") + ") t(i))";
	const auto product = left ? typed + " a, range(61) b(j)" : "range(63) a(i), " + typed + " b";
	for (idx_t offset : {0, 2016}) {
		CAPTURE(offset);
		const string sql = "WITH q AS MATERIALIZED (SELECT a.i FROM " + product + ") SELECT i FROM q LIMIT 1 OFFSET " +
		                   to_string(offset);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
		REQUIRE(cte.exchange);
		const auto chunks = cached ? 2 : offset ? 61 : 32;
		const auto rows = cached || offset ? 63 * 61 : 32 * 63;
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	}
}

TEST_CASE("CBO prices cached tails only on cross product pipelines that drain their source",
          "[cbo][cbo_plan_selection][cbo_cte_mixed_cache]") {
	const string limit = GENERATE("none", "left", "right");
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	const string left = limit == "left" ? "(SELECT i FROM range(4096) t(i) LIMIT 2108) l" : "range(2108) l(i)";
	const string right = limit == "right" ? "(SELECT j FROM range(100) t(j) LIMIT 63) r" : "range(63) r(j)";
	const auto sql =
	    "WITH q AS MATERIALIZED (SELECT i FROM " + left + ", " + right + ") SELECT i FROM q LIMIT 1 OFFSET ";
	const idx_t full = 63 * 2048;
	const idx_t boundary = full + (limit == "left" ? 63 : 2016);
	for (auto offset : {boundary - 1, boundary}) {
		CAPTURE(limit, offset);
		auto plan =
		    PrepareFixedCTEPlan(con, sql + to_string(offset), 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(2048 + (offset - full) / 63));
		REQUIRE(cte.exchange);
		const idx_t chunks = offset < boundary ? 64 : limit == "left" ? 96 : 65;
		const idx_t rows = offset < boundary ? boundary : full + (limit == "left" ? 33 : 60) * 63;
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	}
}

TEST_CASE("CBO accounts for the packed build tail in a buffered cross product",
          "[cbo][cbo_plan_selection][cbo_cte_mixed_cache]") {
	const auto full = GENERATE(1, 2);
	const bool small = GENERATE(false, true);
	const bool limited = GENERATE(false, true);
	const idx_t left = full == 1 ? 63 : 31;
	const idx_t tail = small ? 60 : 512;
	const idx_t right = full * STANDARD_VECTOR_SIZE + tail;
	const idx_t full_chunks = full * left;
	const auto window = 2 * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	const auto width =
	    small && !limited ? STANDARD_VECTOR_SIZE / MaxValue(left, tail) * MaxValue(left, tail) : MaxValue(left, tail);
	const auto tail_chunks = (left * tail + width - 1) / width;
	const auto boundary = full_chunks * STANDARD_VECTOR_SIZE + MinValue(left * tail, (window - full_chunks) * width);
	CAPTURE(full, small, limited, boundary);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	const string input = limited ? "(SELECT i FROM range(100) t(i) LIMIT " + to_string(left) + ") l"
	                             : "range(" + to_string(left) + ") l(i)";
	const auto sql = "WITH q AS MATERIALIZED (SELECT i FROM " + input + ", range(" + to_string(right) +
	                 ") r(j)) "
	                 "SELECT i FROM q LIMIT 1 OFFSET ";
	for (const auto offset : {boundary - 1, boundary}) {
		if (offset == left * right) {
			continue;
		}
		CAPTURE(offset);
		auto plan =
		    PrepareFixedCTEPlan(con, sql + to_string(offset), 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		const auto position = offset - full_chunks * STANDARD_VECTOR_SIZE;
		const auto expected = left < tail ? position / tail : position % left;
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(expected));
		REQUIRE(cte.exchange);
		const auto chunks = MinValue(full_chunks + tail_chunks,
		                             window + (offset == boundary ? PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS : 0));
		const auto rows = full_chunks * STANDARD_VECTOR_SIZE + MinValue(left * tail, (chunks - full_chunks) * width);
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	}
}

TEST_CASE("CBO prices repeating packed build batches across buffered windows",
          "[cbo][cbo_plan_selection][cbo_cte_mixed_cache]") {
	const bool sliced = GENERATE(false, true);
	const idx_t copies = GENERATE(1, 3);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=false"));
	const idx_t width = 19;
	const idx_t tail = GENERATE(7, 19, 20, STANDARD_VECTOR_SIZE / 4);
	const idx_t full_batches = tail == 7 ? 2 : 1;
	const idx_t right = full_batches * STANDARD_VECTOR_SIZE + tail;
	const idx_t skip = sliced ? width * right + width * (right - tail) + 17 : 0;
	auto product = "SELECT i FROM (SELECT i FROM range(19) l(i),range(4) r(j)) p,range(" + to_string(right) + ") b(k)";
	const idx_t trim = sliced && copies > 1 ? 13 : 0;
	if (sliced) {
		product += " LIMIT " + to_string(4 * width * right - skip - trim) + " OFFSET " + to_string(skip);
	}
	if (copies > 1) {
		product = "SELECT i FROM (" + product + ") q0,range(" + to_string(copies) + ") s(x)";
	}
	vector<pair<idx_t, idx_t>> chunks;
	idx_t skipped = skip;
	for (idx_t repeat = 0; repeat < 4; repeat++) {
		for (idx_t block = 0; block <= full_batches; block++) {
			const auto build = block == full_batches ? tail : idx_t(STANDARD_VECTOR_SIZE);
			const auto batch = MaxValue(width, build);
			// The executor repeats the larger side. On ties the probe column stays flat.
			for (idx_t row = 0; row < MinValue(width, build); row++) {
				const auto removed = MinValue(skipped, batch);
				skipped -= removed;
				if (batch > removed) {
					const auto clipped =
					    repeat == 3 && block == full_batches && row + 1 == MinValue(width, build) ? trim : 0;
					const auto probe = batch - removed - clipped;
					for (idx_t copy = 0; copy < MinValue<idx_t>(copies, probe); copy++) {
						const auto first = removed + (probe < copies ? copy : 0);
						chunks.emplace_back(MaxValue<idx_t>(probe, copies), width < build ? row : first);
					}
				}
			}
		}
	}
	REQUIRE(skipped == 0);
	idx_t rows = 0;
	for (idx_t start = 0; start < chunks.size(); start += PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS) {
		CAPTURE(sliced, copies, tail, start, rows);
		const auto sql = "WITH q AS MATERIALIZED (" + product + ") SELECT i FROM q LIMIT 1 OFFSET " + to_string(rows);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(chunks[start].second));
		REQUIRE(cte.exchange);
		const auto end = MinValue<idx_t>(chunks.size(), start + PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS);
		for (idx_t i = start; i < end; i++) {
			rows += chunks[i].first;
		}
		CHECK(cte.exchange->AppendedChunkCount() == end);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	}
	CHECK(rows == copies * (4 * width * right - skip - trim));
}

TEST_CASE("CBO retains packed build tails inside repeating cross product batches",
          "[cbo][cbo_plan_selection][cbo_cte_mixed_cache][cbo_cte_packed_cycle]") {
	const bool sliced = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=false"));
	const idx_t full = STANDARD_VECTOR_SIZE;
	const idx_t inner = full + 3;
	const idx_t outer = full + 5;
	const idx_t window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	// Two probe chunks of two rows each produce two full chunks followed by two three-row chunks.
	string product = "SELECT i FROM (SELECT i FROM (SELECT i FROM range(2) l(i),range(2) r(j)) p,range(" +
	                 to_string(inner) + ") b(k)) q0,range(" + to_string(outer) + ") s(x)";
	const auto prefix = 2 * outer;
	const auto skip = sliced ? (prefix + 3) * full + 1 : 0;
	const auto offset = sliced ? 0 : (prefix / window) * window * full;
	if (sliced) {
		product += " LIMIT " + to_string(window * full) + " OFFSET " + to_string(skip);
	}
	// Each three-row probe emits three full chunks and three chunks of five rows.
	const auto chunks = offset / full + window;
	const auto rows = (chunks - 6) * full + 6 * 5 - idx_t(sliced);
	for (auto boundary : {rows - 1, rows}) {
		const auto sql =
		    "WITH q AS MATERIALIZED (" + product + ") SELECT i FROM q LIMIT 1 OFFSET " + to_string(boundary);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		REQUIRE(cte.exchange);
		CAPTURE(sliced, chunks, rows, boundary, plan.delivery_writes);
		const auto extra = boundary == rows ? window : 0;
		const auto delivered = sliced && extra ? window * full : rows + extra * full;
		CHECK(cte.exchange->AppendedChunkCount() == chunks + (sliced && extra ? 6 : extra));
		CHECK(plan.delivery_writes == double(delivered * sizeof(int64_t)));
	}
}

TEST_CASE("CBO keeps the early stop policy local to each streamed UNION ALL branch",
          "[cbo][cbo_plan_selection][cbo_cte_mixed_cache]") {
	const bool first = GENERATE(false, true);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET debug_enable_caching_operators=true"));
	const string limited = "(SELECT i FROM range(100) t(i) LIMIT 63)";
	const string plain = "SELECT i FROM range(63) t(i)";
	const auto branches = first ? limited + " UNION ALL " + plain : plain + " UNION ALL " + limited;
	for (idx_t branch : {0, 1}) {
		const auto offset = branch * 63 * 61;
		CAPTURE(first, branch);
		const auto sql = "WITH q AS MATERIALIZED (SELECT i FROM (" + branches +
		                 ") l, range(61) r(j)) SELECT i FROM q LIMIT 1 OFFSET " + to_string(offset);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
		REQUIRE(cte.exchange);
		const bool early = first == (branch == 0);
		const idx_t chunks = branch * (first ? 61 : 2) + (early ? 32 : 2);
		const auto rows = offset + 63 * (early ? 32 : 61);
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(rows * sizeof(int64_t)));
	}
}

TEST_CASE("CBO buffered CTEs retain small batches through limits and uniform union inputs",
          "[cbo][cbo_plan_selection][cbo_cte_batch_sources]") {
	const auto shape = GENERATE(0, 1, 2, 3, 4, 5);
	CAPTURE(shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const idx_t width = STANDARD_VECTOR_SIZE / 4;
	const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * width;
	auto source = [&](idx_t rows) {
		return "SELECT i AS k FROM range(" + to_string(rows) + ") t(i)";
	};
	auto cross = [&](idx_t batches) {
		return source(width) + ",range(" + to_string(batches) + ") u(j)";
	};
	const vector<string> producers {cross(2 * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 3) + " LIMIT " +
	                                    to_string(2 * window + 1) + " OFFSET " + to_string(width),
	                                cross(PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + 1) + " UNION ALL " + cross(3),
	                                source(width) + " UNION ALL " + source(width),
	                                source(width) + " UNION ALL " + source(width / 2),
	                                source(width) + " UNION ALL " + source(width),
	                                source(width) + " UNION ALL " + source(width) + " LIMIT " + to_string(width + 1) +
	                                    " OFFSET 1"};
	const string sql = "WITH q AS MATERIALIZED (" + producers[shape] + ") SELECT k FROM q LIMIT 1" +
	                   (shape == 4 ? " OFFSET " + to_string(width) : "");
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	CHECK(plan.producer_batch == (shape == 3 ? STANDARD_VECTOR_SIZE : width));
	const auto copied = shape < 2 ? window : shape == 4 ? 2 * width : shape == 5 ? width - 1 : width;
	const auto chunks = shape < 2 ? PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS : shape == 4 ? 2 : 1;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(shape == 5 ? 1 : 0));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->GetConsumerSummary().buffered == 1);
		CHECK(cte.exchange->AppendedChunkCount() == chunks);
		CHECK(plan.delivery_writes == double(copied * sizeof(int64_t)));
	}
}

TEST_CASE("CBO buffered CTEs account for the first chunk sliced by OFFSET",
          "[cbo][cbo_plan_selection][cbo_cte_sliced_batch]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const idx_t batch = STANDARD_VECTOR_SIZE;
	const idx_t window = batch * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	const idx_t skip = batch + 17;
	const auto limit = to_string(2 * window + batch);
	const auto source = "SELECT i FROM range(" + to_string(3 * window) + ") t(i)";
	const string head = "SELECT i FROM range(19) t(i)";
	const auto sliced = source + " LIMIT " + limit + " OFFSET " + to_string(skip);
	const vector<string> producers {
	    sliced, head + " UNION ALL " + source + " LIMIT " + limit + " OFFSET " + to_string(skip + 19),
	    head + " UNION ALL (" + sliced + ")",
	    "SELECT i FROM (" + source + " LIMIT " + to_string(3 * window - 9) + " OFFSET 9) t LIMIT " + limit +
	        " OFFSET " + to_string(skip - 9)};
	const auto shape = GENERATE(0, 1, 2, 3);
	const idx_t prior = shape == 2 ? 19 : 0;
	for (auto prefix : {window - 17, window - 16, 2 * window - 17, 2 * window - 16}) {
		CAPTURE(shape, prefix);
		const auto sql = "WITH q AS MATERIALIZED (" + producers[shape] + ") SELECT i FROM q LIMIT 1 OFFSET " +
		                 to_string(prior + prefix - 1);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(skip + prefix - 1));
		REQUIRE(cte.exchange);
		const auto copied = prefix <= window - 17       ? window - 17
		                    : prefix <= 2 * window - 17 ? 2 * window - 17
		                                                : 2 * window + batch;
		CHECK(cte.exchange->AppendedChunkCount() == (prior ? 1 : 0) + (copied + 17 + batch - 1) / batch);
		CHECK(plan.delivery_writes == double((prior + copied) * sizeof(int64_t)));
	}
}

TEST_CASE("CBO serial CTE prefixes use the batch size of the selected UNION ALL branch",
          "[cbo][cbo_plan_selection][cbo_cte_union_chain]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const idx_t batch = STANDARD_VECTOR_SIZE / 4;
	const idx_t window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * batch;
	const idx_t first = STANDARD_VECTOR_SIZE + 7;
	const string producer = "WITH q AS MATERIALIZED (SELECT i FROM range(" + to_string(first) +
	                        ") t(i) UNION ALL SELECT i FROM range(" + to_string(batch) +
	                        ") t(i), range(67) u(j) UNION ALL SELECT i FROM range(19) t(i)) "
	                        "SELECT i FROM q LIMIT 1 OFFSET ";
	for (auto offset : {first, first + window}) {
		auto plan =
		    PrepareFixedCTEPlan(con, producer + to_string(offset), 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->AppendedChunkCount() == 2 + (offset - first + window) / batch);
		CHECK(plan.delivery_writes == double((offset + window) * sizeof(int64_t)));
	}
}

TEST_CASE("CBO serial CTE prefixes restart at each UNION ALL branch",
          "[cbo][cbo_plan_selection][cbo_cte_union_chain]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const idx_t capacity = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const idx_t first = 5 * STANDARD_VECTOR_SIZE + 17;
	const idx_t second = 3 * STANDARD_VECTOR_SIZE + 7;
	const idx_t third = 2 * capacity + 37;
	const idx_t last = 2 * STANDARD_VECTOR_SIZE + 9;
	string producer = "WITH q AS MATERIALIZED (";
	idx_t total = 0;
	for (auto length : {first, second, third, last}) {
		if (total) {
			producer += " UNION ALL ";
		}
		producer += "SELECT i FROM range(" + to_string(total) + "," + to_string(total + length) + ") t(i)";
		total += length;
	}
	const auto start = first + second;
	for (auto prefix : {start, start + 1, start + capacity, start + capacity + 1, start + third, total}) {
		const auto sql = producer + ") SELECT i FROM q LIMIT 1 OFFSET " + to_string(prefix - 1);
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		const auto copied_third = MinValue(third, ((prefix - start + capacity - 1) / capacity) * capacity);
		const auto copied_last = prefix == total ? last : 0;
		const auto copied = start + copied_third + copied_last;
		auto batches = [](idx_t rows) {
			return (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
		};
		const auto chunks = batches(first) + batches(second) + batches(copied_third) + batches(copied_last);
		for (idx_t run = 0; run < 2; run++) {
			CAPTURE(prefix, copied, run);
			auto result = plan.prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 1);
			CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(prefix - 1));
			REQUIRE(cte.exchange);
			CHECK(cte.exchange->AppendedChunkCount() == chunks);
			CHECK(cte.working_table->Count() == 0);
			CHECK(plan.delivery_writes == double(copied * sizeof(int64_t)));
		}
	}
}

TEST_CASE("CBO serial CTE prefixes cross UNION ALL producer pipelines",
          "[cbo][cbo_plan_selection][cbo_cte_union_refill]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const bool hybrid = GENERATE(false, true);
	const idx_t capacity = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const idx_t first = GENERATE(5, 33) * STANDARD_VECTOR_SIZE + 17;
	const idx_t second = 2 * capacity + STANDARD_VECTOR_SIZE + 3;
	const string producer = "WITH q AS MATERIALIZED (SELECT i FROM range(" + to_string(first) +
	                        ") t(i) UNION ALL SELECT i FROM range(" + to_string(first) + "," +
	                        to_string(first + second) + ") u(i)) (SELECT i FROM q LIMIT 1 OFFSET ";
	for (auto prefix : vector<idx_t> {first, first + 1, first + capacity, first + capacity + 1, first + second}) {
		const auto sql = producer + to_string(prefix - 1) + ")" + (hybrid ? " UNION ALL SELECT i FROM q" : "");
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		const auto materialized = hybrid ? first + second : 0;
		auto &cte = plan.root->Cast<PhysicalCTE>();
		const auto copied = MinValue(second, ((prefix - first + capacity - 1) / capacity) * capacity);
		const auto chunks = (first + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE +
		                    (copied + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
		for (idx_t run = 0; run < 2; run++) {
			CAPTURE(first, prefix, copied, hybrid, run);
			auto result = plan.prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == 1 + materialized);
			CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(prefix - 1));
			REQUIRE(cte.exchange);
			REQUIRE(cte.exchange->GetConsumerSummary().buffered == 1);
			CHECK(cte.exchange->AppendedChunkCount() == chunks);
			CHECK(cte.working_table->Count() == materialized);
			CHECK(plan.delivery_writes == double((first + copied + materialized) * sizeof(int64_t)));
		}
	}
}

TEST_CASE("CBO serial CTE prefixes track exchange appends across refills and offsets",
          "[cbo][cbo_plan_selection][cbo_cte_prefix]") {
	const bool hybrid = GENERATE(false, true);
	const idx_t capacity = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const auto rows = CTELifecycleSource::ROWS;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	for (auto prefix : vector<idx_t> {capacity / 2 + 1, capacity - 1, capacity, capacity + 1, 2 * capacity,
	                                  2 * capacity + 1, 3 * capacity + 1, rows + 1}) {
		for (auto offset : vector<idx_t> {0, prefix - 1}) {
			CAPTURE(hybrid, prefix, offset);
			string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) (SELECT i FROM q LIMIT " +
			             to_string(prefix - offset) + " OFFSET " + to_string(offset) + ")";
			if (hybrid) {
				sql += " UNION ALL SELECT i FROM q";
			}
			auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
			auto &cte = plan.root->Cast<PhysicalCTE>();
			CHECK(plan.delivery.buffered == 1);
			CHECK(plan.delivery.materialized == idx_t(hybrid));
			for (idx_t run = 0; run < 2; run++) {
				auto result = plan.prepared->Execute();
				REQUIRE_NO_FAIL(*result);
				const auto returned = MinValue(prefix, rows) - offset;
				REQUIRE(result->Collection().Count() == returned + (hybrid ? rows : 0));
				if (returned) {
					CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(offset));
					CHECK(result->Collection().GetValue(0, returned - 1) == Value::BIGINT(offset + returned - 1));
				}
				REQUIRE(cte.exchange);
				auto summary = cte.exchange->GetConsumerSummary();
				REQUIRE(summary.buffered == 1);
				REQUIRE(summary.materialized == idx_t(hybrid));
				const auto chunks = cte.exchange->AppendedChunkCount();
				const auto copied = MinValue(rows, chunks * STANDARD_VECTOR_SIZE);
				CAPTURE(run, chunks, copied, control->emitted.load());
				CHECK(copied == MinValue(rows, ((prefix + capacity - 1) / capacity) * capacity));
				CHECK(control->emitted == (hybrid ? rows : MinValue<idx_t>(rows, copied + STANDARD_VECTOR_SIZE)));
				CHECK(cte.working_table->Count() == (hybrid ? rows : 0));
				CHECK(plan.delivery_writes == double((copied + (hybrid ? rows : 0)) * sizeof(int64_t)));
			}
		}
	}
}

TEST_CASE("CBO cross product build memory follows the retained column collection",
          "[cbo][cbo_plan_selection][cbo_cross_blocks]") {
	const auto shape = GENERATE(0, 1, 2, 3, 4, 5);
	CAPTURE(shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto vector_bytes = STANDARD_VECTOR_SIZE * sizeof(int64_t) + ValidityMask::STANDARD_MASK_SIZE;
	const auto capacity = (buffers.GetBlockSize() / vector_bytes) * STANDARD_VECTOR_SIZE;
	const vector<idx_t> sizes {0, 1, capacity, capacity + 1, 8192, 2};
	const auto rows = sizes[shape];
	const string payload = shape == 4 ? "i,repeat('x',64) s" : shape == 5 ? "repeat('y',300000) s" : "i";
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE rhs AS SELECT " + payload + " FROM range(" + to_string(rows) + ") t(i)"));
	auto column_memory = [&] {
		return buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
	};
	const auto baseline = column_memory();
	auto plan = PrepareFixedSharingPlan(con, "SELECT l.i,r.* FROM range(1) l(i) CROSS JOIN rhs r", 200000,
	                                    PhysicalOperatorType::CROSS_PRODUCT);
	auto &cross = *plan.root;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == rows);
		if (rows) {
			CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
			if (shape == 5) {
				CHECK(result->Collection().GetValue(1, 0) == Value(string(300000, 'y')));
			} else {
				CHECK(result->Collection().GetValue(1, rows - 1) == Value::BIGINT(rows - 1));
			}
			if (shape == 4) {
				CHECK(result->Collection().GetValue(2, 0) == Value(string(64, 'x')));
			}
		}
		result.reset();
		const auto held = column_memory() - baseline;
		CHECK(plan.cost.GetRequiredPeakMemory() == double(held));
		if (shape <= 3) {
			CHECK(held == (rows ? (rows > capacity ? 2 : 1) : 0) * buffers.GetBlockAllocSize());
		}
	}
	cross.sink_state.reset();
	CHECK(column_memory() == baseline);
}

TEST_CASE("CBO keeps a buffered probe live across an independent CTE build",
          "[cbo][cbo_plan_selection][cbo_cte_siblings]") {
	const auto threads = GENERATE(1, 2);
	const bool chained = GENERATE(false, true);
	CAPTURE(threads, chained);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	const string sql = "WITH a AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()), "
	                   "b AS MATERIALIZED (SELECT j FROM range(8192) t(j))";
	const string tail =
	    chained ? ", c AS MATERIALIZED (SELECT j FROM b) SELECT l.i,r.j FROM " : " SELECT l.i,r.j FROM ";
	auto plan = PrepareFixedCTEPlan(con,
	                                sql + tail + "(SELECT i FROM a LIMIT 1) l CROSS JOIN (SELECT j FROM " +
	                                    (chained ? "c" : "b") + " LIMIT 1 OFFSET 2048) r",
	                                200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &outer = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
		CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(2048));
		REQUIRE(outer.exchange);
		const auto actual = outer.exchange->GetConsumerSummary();
		CHECK(actual.buffered == 1);
		CHECK(actual.materialized == 0);
		CHECK(plan.delivery.buffered == actual.buffered);
		CHECK(plan.delivery.materialized == actual.materialized);
		REQUIRE(outer.working_table);
		CHECK(outer.working_table->Count() == 0);
		const auto capacity = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + idx_t(threads > 1);
		CHECK(plan.delivery_writes == double(capacity * STANDARD_VECTOR_SIZE * sizeof(int64_t)));
		CHECK(control->active == 0);
	}
}

TEST_CASE("CBO accounts for dependent CTE exchanges separately", "[cbo][cbo_plan_selection][cbo_cte_phases]") {
	const auto threads = GENERATE(1, 2);
	const bool reverse = GENERATE(false, true);
	const bool relay = GENERATE(false, true);
	CAPTURE(threads, reverse, relay);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	auto memory = [&] {
		return buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
	};
	const auto baseline = memory();
	const string source = relay ? "bridge AS MATERIALIZED (SELECT i FROM a), b AS MATERIALIZED (SELECT i FROM bridge)"
	                            : "b AS MATERIALIZED (SELECT i FROM a)";
	const string sql =
	    "WITH a AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()), " + source + " SELECT l.i,r.i,s.i FROM ";
	const string left = "(SELECT i FROM a LIMIT 1) l";
	const string right = "(SELECT i FROM b LIMIT 1 OFFSET 65536) r";
	const string tail = " CROSS JOIN (SELECT i FROM b LIMIT 1 OFFSET 131072) s";
	auto plan =
	    PrepareFixedCTEPlan(con, sql + (reverse ? right : left) + " CROSS JOIN " + (reverse ? left : right) + tail,
	                        200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &outer = plan.root->Cast<PhysicalCTE>();
	auto &next = outer.children[1].get().Cast<PhysicalCTE>();
	auto &inner = relay ? next.children[1].get().Cast<PhysicalCTE>() : next;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
		CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(65536));
		CHECK(result->Collection().GetValue(2, 0) == Value::BIGINT(131072));
		result.reset();
		REQUIRE(outer.exchange);
		const auto summary = outer.exchange->GetConsumerSummary();
		CAPTURE(run, summary.direct, summary.buffered, summary.materialized, bool(inner.exchange), memory(), baseline);
		CHECK(summary.buffered == plan.delivery.buffered);
		CHECK(summary.materialized == plan.delivery.materialized);
		CHECK(summary.direct == plan.delivery.direct);
		REQUIRE(outer.working_table);
		REQUIRE(inner.working_table);
		CHECK(outer.working_table->Count() == CTELifecycleSource::ROWS);
		REQUIRE(inner.exchange);
		const auto readers = inner.exchange->GetConsumerSummary();
		CAPTURE(readers.buffered, readers.materialized);
		CHECK(summary.buffered == idx_t(reverse));
		// The other exchange's long prefix must not extend the outer reader's first window.
		const auto copied =
		    reverse ? (PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + idx_t(threads > 1)) * STANDARD_VECTOR_SIZE : 0;
		CHECK(plan.delivery_writes == double((CTELifecycleSource::ROWS + copied) * sizeof(int64_t)));
		CHECK(readers.buffered == 2 - idx_t(reverse));
		const auto appended = inner.exchange->AppendedChunkCount();
		const auto total = (CTELifecycleSource::ROWS + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
		const auto needed = 131072 / STANDARD_VECTOR_SIZE + 1;
		CHECK(appended >= needed);
		CHECK(appended <= total);
		if (threads == 1) {
			// A buffered source yields between windows even when the downstream spool stops throttling.
			const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
			const auto prefix = MinValue<idx_t>(total, ((needed + window - 1) / window) * window);
			CHECK(appended == (relay || reverse ? prefix : total));
		}
		CHECK(inner.working_table->Count() == (reverse ? CTELifecycleSource::ROWS : 0));
		const auto reserved =
		    outer.working_table->AllocationSize() / buffers.GetBlockSize() * buffers.GetBlockAllocSize();
		if (relay) {
			REQUIRE(next.exchange);
			CHECK(next.exchange->GetConsumerSummary().buffered == 1);
			REQUIRE(next.working_table);
			CHECK(next.working_table->Count() == 0);
		}
		CHECK(memory() == baseline + (1 + idx_t(reverse)) * reserved + 2 * buffers.GetBlockAllocSize());
		REQUIRE(plan.cost.deferred_memory);
		// A relay reserves its fallback table even when execution uses only its buffered reader.
		const auto retained = (2 + idx_t(relay)) * reserved;
		CHECK(plan.cost.deferred_memory->retained_bytes == double(retained));
		const auto chunks = (1 + idx_t(reverse) + idx_t(relay)) * PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS +
		                    (threads == 1 ? 0 : 2 + idx_t(relay));
		CHECK(plan.cost.deferred_memory->conditional_peak_bytes ==
		      double(retained + chunks * STANDARD_VECTOR_SIZE * sizeof(int64_t)));
		CHECK(plan.cost.GetRequiredPeakMemory() == double(2 * buffers.GetBlockAllocSize()));
		CHECK(control->active == 0);
	}
	plan.prepared.reset();
	CHECK(memory() == baseline);
}

TEST_CASE("CBO separates independent builds from CTE reader dependencies",
          "[cbo][cbo_plan_selection][cbo_cte_independent]") {
	const auto threads = GENERATE(1, 2);
	const auto shape = GENERATE(0, 1, 2);
	CAPTURE(threads, shape);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	const string source = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) ";
	const string reader = "(SELECT i FROM q LIMIT 1)";
	const string build = "range(1) t(j)";
	const vector<string> bodies {"SELECT i,j FROM " + reader + " a CROSS JOIN " + build,
	                             "SELECT i,j FROM " + build + " CROSS JOIN " + reader + " a",
	                             "SELECT a.i,b.i FROM " + reader + " a CROSS JOIN (" + reader + " b CROSS JOIN " +
	                                 build + ")"};
	auto plan = PrepareFixedCTEPlan(con, source + bodies[shape], 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	const auto rows = CTELifecycleSource::ROWS;
	const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(0));
		CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(0));
		REQUIRE(cte.exchange);
		const auto actual = cte.exchange->GetConsumerSummary();
		CHECK(actual.buffered == 1);
		CHECK(actual.materialized == idx_t(shape == 2));
		CHECK(plan.delivery.buffered == actual.buffered);
		CHECK(plan.delivery.materialized == actual.materialized);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == (shape == 2 ? rows : 0));
		const auto capacity = window + idx_t(threads > 1);
		REQUIRE(plan.cost.deferred_memory);
		const auto &memory = *plan.cost.deferred_memory;
		CHECK(memory.conditional_peak_bytes ==
		      memory.retained_bytes + double(capacity * STANDARD_VECTOR_SIZE * sizeof(int64_t)));
		CHECK(plan.delivery_writes ==
		      double((capacity * STANDARD_VECTOR_SIZE + (shape == 2 ? rows : 0)) * sizeof(int64_t)));
		CHECK(control->active == 0);
	}
}

TEST_CASE("CBO tracks independent and gated CTE readers through nested cross products",
          "[cbo][cbo_plan_selection][cbo_cte_gated]") {
	const bool nested_build = GENERATE(false, true);
	const auto threads = GENERATE(1, 2);
	CAPTURE(nested_build, threads);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) "
	                   "SELECT a.i,b.i,c.i FROM (SELECT i FROM q LIMIT 1 OFFSET 131072) a CROSS JOIN ";
	const string siblings = "(SELECT i FROM q LIMIT 1 OFFSET 65536) b CROSS JOIN (SELECT i FROM q LIMIT 1) c";
	auto plan = PrepareFixedCTEPlan(con, sql + (nested_build ? "(" + siblings + ")" : siblings), 200000, false, false,
	                                CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	const auto rows = CTELifecycleSource::ROWS;
	const idx_t buffered = nested_build ? 1 : 2;
	const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(131072));
		CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(65536));
		CHECK(result->Collection().GetValue(2, 0) == Value::BIGINT(0));
		REQUIRE(cte.exchange);
		const auto summary = cte.exchange->GetConsumerSummary();
		CHECK(summary.buffered == buffered);
		CHECK(summary.materialized == 3 - buffered);
		CHECK(summary.buffered == plan.delivery.buffered);
		CHECK(summary.materialized == plan.delivery.materialized);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == rows);
		const auto blocks = cte.working_table->AllocationSize() / buffers.GetBlockSize();
		const auto reserved = blocks * buffers.GetBlockAllocSize();
		const auto retained = reserved * (nested_build ? 1 : 2);
		CAPTURE(run, reserved, baseline, control->columns_at_eof.load());
		if (threads == 1 && !run) {
			// The innermost build can finish before EOF when it is the only exchange reader.
			const auto build = nested_build ? buffers.GetBlockAllocSize() : 0;
			CHECK(control->columns_at_eof == baseline + retained + build);
		}
		REQUIRE(plan.cost.deferred_memory);
		CHECK(plan.cost.deferred_memory->retained_bytes == double(retained));
		CHECK(plan.cost.GetRequiredPeakMemory() == double(2 * buffers.GetBlockAllocSize()));
		const auto capacity = window + (threads == 1 ? 0 : buffered);
		CHECK(plan.cost.deferred_memory->conditional_peak_bytes ==
		      double(retained + capacity * STANDARD_VECTOR_SIZE * sizeof(int64_t)));
		const auto copied = nested_build ? (window + (threads == 1 ? 0 : 1)) * STANDARD_VECTOR_SIZE : 2 * rows;
		CHECK(plan.delivery_writes == double((rows + copied) * sizeof(int64_t)));
		CHECK(control->active == 0);
		if (run == 1) {
			result.reset();
			auto column_memory = [&] {
				return buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
			};
			auto &body = cte.children[1].get();
			auto &outer = body.type == PhysicalOperatorType::PROJECTION ? body.children[0].get() : body;
			REQUIRE(outer.type == PhysicalOperatorType::CROSS_PRODUCT);
			auto &inner = outer.children[nested_build ? 1 : 0].get();
			REQUIRE(inner.type == PhysicalOperatorType::CROSS_PRODUCT);
			const auto held = column_memory();
			inner.sink_state.reset();
			CHECK(column_memory() + buffers.GetBlockAllocSize() == held);
			outer.sink_state.reset();
			CHECK(column_memory() == baseline + reserved);
		}
	}
	plan.prepared.reset();
	CHECK(buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size == baseline);
}

TEST_CASE("CBO prices only the available build reader of a serial buffered CTE cross product",
          "[cbo][cbo_plan_selection][cbo_cte_parallel_delivery]") {
	const bool late_build = GENERATE(false, true);
	CAPTURE(late_build);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const auto left = late_build ? 0 : window;
	const auto right = late_build ? window : 0;
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) "
	                   "SELECT a.i,b.i FROM (SELECT i FROM q LIMIT 1 OFFSET " +
	                   to_string(left) + ") a, (SELECT i FROM q LIMIT 1 OFFSET " + to_string(right) + ") b";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto result = plan.prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 1);
	CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(left));
	CHECK(result->Collection().GetValue(1, 0) == Value::BIGINT(right));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(cte.exchange);
	const auto summary = cte.exchange->GetConsumerSummary();
	CHECK(summary.buffered == 1);
	CHECK(summary.materialized == 1);
	CHECK(summary.buffered == plan.delivery.buffered);
	CHECK(summary.materialized == plan.delivery.materialized);
	CHECK(control->emitted == CTELifecycleSource::ROWS);
	const auto copied = cte.exchange->AppendedChunkCount() * STANDARD_VECTOR_SIZE;
	CHECK(copied == window + right);
	CHECK(plan.delivery_writes == double((copied + CTELifecycleSource::ROWS) * sizeof(int64_t)));
}

TEST_CASE("CBO prices CTE delivery through join sinks and probe pipelines",
          "[cbo][cbo_plan_selection][cbo_cte_join_sink]") {
	const auto threads = GENERATE(1, 2);
	const bool equality = GENERATE(false, true);
	const bool build = GENERATE(false, true);
	const bool reduce = GENERATE(false, true);
	CAPTURE(threads, equality, build, reduce);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	const string source = "WITH q AS MATERIALIZED (SELECT i FROM range(512) t(i)) SELECT ";
	const auto sql = source + (reduce ? "count(*)" : "i") +
	                 (build ? " FROM range(32) t(k) JOIN q" : " FROM q JOIN range(32) t(k)") +
	                 (equality ? " ON k=i" : " ON k<>i");
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(SelectedPhysicalCount(cte, equality ? PhysicalOperatorType::HASH_JOIN
	                                            : PhysicalOperatorType::NESTED_LOOP_JOIN) == 1);
	const bool direct = equality && (build || reduce);
	const idx_t matches = equality ? 32 : 32 * 511;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == (reduce ? 1 : matches));
		if (reduce) {
			CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(matches));
		}
		REQUIRE(cte.exchange);
		const auto actual = cte.exchange->GetConsumerSummary();
		CHECK(actual.direct == idx_t(direct));
		CHECK(actual.buffered == idx_t(!direct));
		CHECK(plan.delivery.direct == actual.direct);
		CHECK(plan.delivery.buffered == actual.buffered);
		CHECK(plan.delivery.materialized == actual.materialized);
		CHECK(plan.delivery_writes == double(direct ? 0 : 512 * sizeof(int64_t)));
		REQUIRE(plan.cost.deferred_memory);
		CHECK(plan.cost.deferred_memory->retained_bytes > 0);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == 0);
	}
}

TEST_CASE("CBO charges a shared working table when the hash probe must materialize",
          "[cbo][cbo_plan_selection][cbo_cte_join_sink]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM range(512) t(i)) SELECT a.i FROM q a JOIN q b USING (i)";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(SelectedPhysicalCount(cte, PhysicalOperatorType::HASH_JOIN) == 1);
	auto result = plan.prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 512);
	REQUIRE(cte.exchange);
	const auto actual = cte.exchange->GetConsumerSummary();
	REQUIRE(actual.materialized == 2);
	CHECK(plan.delivery.materialized == actual.materialized);
	CHECK(plan.delivery_writes == double(512 * sizeof(int64_t)));
	REQUIRE(cte.working_table);
	CHECK(cte.working_table->Count() == 512);
}

TEST_CASE("CBO prices available CTE readers on both sides of a comparison join",
          "[cbo][cbo_plan_selection][cbo_cte_join_readers]") {
	const bool equality = GENERATE(false, true);
	const auto threads = GENERATE(1, 2);
	const bool late = GENERATE(false, true);
	CAPTURE(equality, threads, late);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	const auto right = late ? window : 0;
	const auto left = equality ? right : window - right;
	const idx_t count = equality ? 4096 : 1;
	auto branch = [&](idx_t offset) {
		return "(SELECT i FROM q LIMIT " + to_string(count) + " OFFSET " + to_string(offset) + ")";
	};
	const auto sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) SELECT a.i,b.i FROM " +
	                 branch(left) + " a JOIN " + branch(right) + " b ON a.i" + (equality ? "=" : "<>") + "b.i";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(SelectedPhysicalCount(cte, equality ? PhysicalOperatorType::HASH_JOIN
	                                            : PhysicalOperatorType::NESTED_LOOP_JOIN) == 1);
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == count);
		vector<bool> seen(count, false);
		for (idx_t i = 0; i < count; i++) {
			auto a = result->Collection().GetValue(0, i).GetValue<int64_t>();
			auto b = result->Collection().GetValue(1, i).GetValue<int64_t>();
			REQUIRE(a >= int64_t(left));
			const auto pos = idx_t(a) - left;
			REQUIRE(pos < count);
			REQUIRE_FALSE(seen[pos]);
			seen[pos] = true;
			REQUIRE(b == int64_t(right + pos));
		}
		REQUIRE(cte.exchange);
		const auto actual = cte.exchange->GetConsumerSummary();
		CHECK(actual.materialized == 1);
		CHECK(actual.buffered == 1);
		CHECK(plan.delivery.materialized == actual.materialized);
		CHECK(plan.delivery.buffered == actual.buffered);
		CHECK(control->emitted == CTELifecycleSource::ROWS);
		if (threads == 1) {
			const auto copied = cte.exchange->AppendedChunkCount() * STANDARD_VECTOR_SIZE;
			CHECK(copied == window + right);
			CHECK(plan.delivery_writes == double((copied + CTELifecycleSource::ROWS) * sizeof(int64_t)));
		}
	}
}

TEST_CASE("CBO prices parallel CTE fanout with streaming limits",
          "[cbo][cbo_plan_selection][cbo_cte_parallel_delivery]") {
	const auto rows = GENERATE(idx_t(8192), idx_t(368640));
	const bool direct = GENERATE(false, true);
	CAPTURE(rows, direct);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET preserve_insertion_order=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE src AS SELECT i FROM range(" + to_string(rows) + ") t(i)"));
	string sql = "WITH q AS MATERIALIZED (SELECT i FROM src) ";
	sql += direct ? "SELECT a.n,b.i FROM (SELECT sum(i) n FROM q) a, (SELECT i FROM q LIMIT 1) b"
	              : "(SELECT i FROM q LIMIT 1) UNION ALL (SELECT i FROM q LIMIT 2)";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == (direct ? 1 : 3));
		if (direct) {
			CHECK(result->Collection().GetValue(0, 0) == Value::HUGEINT(rows * (rows - 1) / 2));
		}
		for (idx_t row = 0; row < result->Collection().Count(); row++) {
			const auto value = result->Collection().GetValue(direct ? 1 : 0, row).GetValue<int64_t>();
			CHECK(value >= 0);
			CHECK(value < int64_t(rows));
		}
		REQUIRE(cte.exchange);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == 0);
		const auto summary = cte.exchange->GetConsumerSummary();
		CHECK(summary.direct == (direct ? 1 : 0));
		CHECK(summary.buffered == (direct ? 1 : 2));
		CHECK(summary.direct == plan.delivery.direct);
		CHECK(summary.buffered == plan.delivery.buffered);
	}
	const bool spool = rows > PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE;
	CHECK(plan.delivery_writes == double(rows * sizeof(int64_t) * (spool ? 2 : 1)));
}

TEST_CASE("CBO parallel buffered CTE replays spilled chunks for a dependent reader",
          "[cbo][cbo_plan_selection][cbo_cte_parallel_delivery]") {
	const bool direct = GENERATE(false, true);
	CAPTURE(direct);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET preserve_insertion_order=false; SET memory_limit='12MB'; "
	                          "SET max_temp_directory_size='64MB'; SET temp_directory=" +
	                          Value(TestCreatePath("cbo_parallel_cte_spill")).ToSQLString()));
	auto control = CTELifecycleSource::Register(con);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	string sql = "WITH q AS MATERIALIZED (SELECT i,s FROM cbo_cte_lifecycle_source()) ";
	sql += direct ? "SELECT a.i,a.s,b.n FROM (SELECT i,s FROM q LIMIT 1 OFFSET 1) a, (SELECT sum(i) n FROM q) b"
	              : "SELECT a.i,a.s,b.i,b.s FROM (SELECT i,s FROM q LIMIT 1 OFFSET 1) a, "
	                "(SELECT i,s FROM q LIMIT 1 OFFSET 199999) b";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	CHECK(plan.delivery.buffered == 1);
	CHECK(plan.delivery.direct == idx_t(direct));
	CHECK(plan.delivery.materialized == idx_t(!direct));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		control->swap_at_eof = 0;
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == 1);
		for (idx_t col = 0; col < (direct ? 2 : 4); col += 2) {
			const auto i = result->Collection().GetValue(col, 0).GetValue<int64_t>();
			REQUIRE(i >= 0);
			REQUIRE(i < int64_t(CTELifecycleSource::ROWS));
			const auto value = result->Collection().GetValue(col + 1, 0);
			if (i % 17 == 0) {
				CHECK(value.IsNull());
			} else {
				CHECK(value == Value(string(64, char('a' + i % 26))));
			}
		}
		REQUIRE(cte.exchange);
		const auto summary = cte.exchange->GetConsumerSummary();
		CHECK(summary.buffered == plan.delivery.buffered);
		CHECK(summary.direct == plan.delivery.direct);
		CHECK(summary.materialized == plan.delivery.materialized);
		if (direct) {
			const auto rows = CTELifecycleSource::ROWS;
			CHECK(result->Collection().GetValue(2, 0) == Value::HUGEINT(rows * (rows - 1) / 2));
		}
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == (direct ? 0 : CTELifecycleSource::ROWS));
		CHECK(control->swap_at_eof > 0);
		CHECK(control->active == 0);
	}
	plan.prepared.reset();
	CHECK(buffers.GetUsedSwap() == 0);
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO prices a concurrent CTE producer ahead of a single streaming reader",
          "[cbo][cbo_plan_selection][cbo_cte_parallel_delivery]") {
	const auto shape = GENERATE(0, 1, 2);
	const bool table = shape != 0;
	const bool ordered = shape != 2;
	const idx_t rows = table ? 368640 : CTELifecycleSource::ROWS;
	const auto window = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2"));
	auto control = CTELifecycleSource::Register(con);
	if (table) {
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE src AS SELECT i FROM range(" + to_string(rows) + ") t(i)"));
	}
	if (!ordered) {
		REQUIRE_NO_FAIL(con.Query("SET preserve_insertion_order=false"));
	}
	const string source = table ? "src" : "cbo_cte_lifecycle_source()";
	const string body = "WITH q AS MATERIALIZED (SELECT i FROM " + source + ") SELECT i FROM q LIMIT 1 OFFSET ";
	for (auto offset : vector<idx_t> {0, window * STANDARD_VECTOR_SIZE, rows - 1, rows}) {
		CAPTURE(shape, offset);
		auto plan =
		    PrepareFixedCTEPlan(con, body + to_string(offset), 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		const auto needed = offset / STANDARD_VECTOR_SIZE + 1;
		const auto ahead = window * (shape == 1 ? 2 : 1);
		CHECK(plan.delivery.buffered == 1);
		CHECK(plan.delivery_writes ==
		      double(MinValue(rows, (needed + ahead) * STANDARD_VECTOR_SIZE) * sizeof(int64_t)));
		for (idx_t run = 0; run < 2; run++) {
			auto result = plan.prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			REQUIRE(result->Collection().Count() == idx_t(offset < rows));
			if (offset < rows) {
				const auto value = result->Collection().GetValue(0, 0).GetValue<int64_t>();
				CHECK(value >= 0);
				CHECK(value < int64_t(rows));
				if (ordered) {
					CHECK(value == int64_t(offset));
				}
			}
			REQUIRE(cte.exchange);
			CHECK(cte.exchange->SupportsBatchIndex() == (shape == 1));
			CHECK(cte.exchange->GetConsumerSummary().buffered == 1);
			CHECK(cte.working_table->Count() == 0);
			const auto chunks = cte.exchange->AppendedChunkCount();
			CHECK(chunks >= MinValue(needed, (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE));
			CHECK(chunks <= needed + window);
			CHECK(control->active == 0);
		}
	}
}

TEST_CASE("CBO prices a sole exhaustive CTE reader through the buffered exchange",
          "[cbo][cbo_plan_selection][cbo_cte_full_reader]") {
	const auto threads = GENERATE(1, 2);
	const bool filtered = GENERATE(false, true);
	CAPTURE(threads, filtered);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) SELECT i FROM q";
	auto plan = PrepareFixedCTEPlan(con, sql + (filtered ? " WHERE i<5" : ""), 200000, false, false,
	                                CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == (filtered ? 5 : CTELifecycleSource::ROWS));
		REQUIRE(cte.exchange);
		const auto summary = cte.exchange->GetConsumerSummary();
		CHECK(summary.buffered == 1);
		CHECK(plan.delivery.buffered == summary.buffered);
		CHECK(plan.delivery.materialized == summary.materialized);
		CHECK(plan.delivery_writes == double(CTELifecycleSource::ROWS * sizeof(int64_t)));
		REQUIRE(plan.cost.deferred_memory);
		const auto &memory = *plan.cost.deferred_memory;
		const auto pool = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + idx_t(threads > 1);
		CHECK(memory.conditional_peak_bytes ==
		      memory.retained_bytes + double(pool * STANDARD_VECTOR_SIZE * sizeof(int64_t)));
		CHECK(cte.working_table->Count() == 0);
		CHECK(control->active == 0);
	}
}

TEST_CASE("CBO keeps the working table estimate for uncertain buffered CTE prefixes",
          "[cbo][cbo_plan_selection][cbo_cte_buffered_fallback]") {
	const auto threads = GENERATE(1, 2);
	CAPTURE(threads);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) "
	                   "SELECT i FROM q WHERE i>=5 LIMIT 1";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	CHECK(plan.delivery.ExchangeConsumerCount() == 0);
	CHECK(plan.delivery_writes == double(CTELifecycleSource::ROWS * sizeof(int64_t)));
	auto result = plan.prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 1);
	CHECK(result->Collection().GetValue(0, 0) == Value::BIGINT(5));
	CHECK(control->active == 0);
}

TEST_CASE("CBO retains exchange cost for an order-dependent CTE aggregate",
          "[cbo][cbo_plan_selection][cbo_cte_direct]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	const string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) SELECT first(i) FROM q";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	CHECK(plan.delivery.direct == 0);
	auto result = plan.prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	CHECK(CHECK_COLUMN(result, 0, {Value::BIGINT(0)}));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(cte.exchange);
	CHECK(cte.exchange->GetConsumerSummary().direct == 0);
	CHECK(control->emitted == CTELifecycleSource::ROWS);
}

TEST_CASE("CBO prices all adaptive readers of a multi-input UNION ALL",
          "[cbo][cbo_plan_selection][cbo_cte_union_readers]") {
	const auto count = GENERATE(idx_t(3), idx_t(5));
	const auto exhaustive = GENERATE(false, true);
	const auto threads = GENERATE(1, 2);
	CAPTURE(count, exhaustive, threads);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	auto column_bytes = [&]() {
		return buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
	};
	const auto baseline = column_bytes();
	string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) ";
	const auto buffered = count - idx_t(exhaustive);
	for (idx_t i = 0; i < count; i++) {
		if (i) {
			sql += " UNION ALL ";
		}
		sql += i < buffered ? "(SELECT i FROM q LIMIT 1 OFFSET " + to_string(i * STANDARD_VECTOR_SIZE) + ")"
		                    : "SELECT i FROM q";
	}
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	const auto rows = CTELifecycleSource::ROWS;
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(result->Collection().Count() == buffered + (exhaustive ? rows : 0));
		for (idx_t i = 0; i < buffered; i++) {
			CHECK(result->Collection().GetValue(0, i) == Value::BIGINT(i * STANDARD_VECTOR_SIZE));
		}
		if (exhaustive) {
			CHECK(result->Collection().GetValue(0, buffered) == Value::BIGINT(0));
			CHECK(result->Collection().GetValue(0, buffered + rows - 1) == Value::BIGINT(rows - 1));
		}
		REQUIRE(cte.exchange);
		const auto actual = cte.exchange->GetConsumerSummary();
		CHECK(actual.buffered == buffered);
		CHECK(actual.materialized == idx_t(exhaustive));
		CHECK(actual.buffered == plan.delivery.buffered);
		CHECK(actual.materialized == plan.delivery.materialized);
		CHECK(control->active == 0);
		REQUIRE(plan.cost.deferred_memory);
		const auto &memory = *plan.cost.deferred_memory;
		if (threads == 1 && run == 0) {
			CHECK(memory.retained_bytes == double(control->columns_at_eof.load() - baseline));
		}
		const auto pool = PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS + (threads == 1 ? 0 : buffered);
		CHECK(memory.conditional_peak_bytes ==
		      memory.retained_bytes + double(pool * STANDARD_VECTOR_SIZE * sizeof(int64_t)));
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == (exhaustive ? rows : 0));
	}
	plan.prepared.reset();
	CHECK(column_bytes() == baseline);
	// One pool and one shared spool, plus a working table for an exhaustive reader.
	CHECK(plan.delivery_writes == double((2 + idx_t(exhaustive)) * rows * sizeof(int64_t)));
}

TEST_CASE("CBO CTE distinguishes early producer stop from buffered and hybrid delivery",
          "[cbo][cbo_plan_selection][cbo_cte_stop]") {
	const auto shape = GENERATE(0, 1, 2);
	const idx_t consumers = shape == 0 ? 1 : 2;
	const bool exhaustive = shape == 2;
	const bool adaptive = GENERATE(false, true);
	const idx_t limit = GENERATE(idx_t(3), idx_t(STANDARD_VECTOR_SIZE + 1));
	CAPTURE(consumers, exhaustive, adaptive, limit);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	string sql = "WITH q AS MATERIALIZED (SELECT i FROM cbo_cte_lifecycle_source()) ";
	const idx_t prefix = consumers == 2 ? (exhaustive ? limit : 1) : 0;
	if (prefix) {
		sql += "(SELECT i FROM q LIMIT " + to_string(prefix) + ") UNION ALL ";
	}
	sql += exhaustive ? "SELECT i FROM q" : "(SELECT i FROM q LIMIT " + to_string(limit) + ")";
	const auto policy = adaptive ? CTEExecutionPolicy::ADAPTIVE : CTEExecutionPolicy::MATERIALIZE;
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, policy);
	const auto rows = CTELifecycleSource::ROWS;
	const auto pool =
	    adaptive ? (shape == 1 ? rows : PIPELINE_BROADCAST_HIGH_WATERMARK_CHUNKS * STANDARD_VECTOR_SIZE) : 0;
	const auto spool = adaptive && shape == 1 ? rows : 0;
	const auto table = !adaptive || exhaustive ? rows : 0;
	CHECK(plan.delivery_writes == double((pool + spool + table) * sizeof(int64_t)));
	auto &cte = plan.root->Cast<PhysicalCTE>();
	for (idx_t run = 0; run < 2; run++) {
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		const idx_t rows = exhaustive ? CTELifecycleSource::ROWS : limit;
		REQUIRE(result->Collection().Count() == rows + prefix);
		auto values = result->Collection().GetRows();
		for (idx_t row = 0; row < prefix; row++) {
			REQUIRE(values.GetValue(0, row) == Value::BIGINT(row));
		}
		for (idx_t row = 0; row < rows; row++) {
			REQUIRE(values.GetValue(0, row + prefix) == Value::BIGINT(row));
		}
		REQUIRE(cte.working_table);
		const bool streaming = adaptive && !exhaustive;
		CHECK(cte.working_table->Count() == (streaming ? 0 : CTELifecycleSource::ROWS));
		CHECK(control->active == 0);
		CHECK(control->initialized == run + 1);
		// Two buffered consumers can spool the entire input without ever filling the CTE table.
		CHECK((control->emitted < CTELifecycleSource::ROWS) == (adaptive && consumers == 1));
		if (adaptive) {
			REQUIRE(cte.exchange);
			const auto summary = cte.exchange->GetConsumerSummary();
			CHECK(summary.unresolved == 0);
			CHECK(summary.materialized == (exhaustive ? 1 : 0));
			CHECK(summary.buffered == (exhaustive ? 1 : consumers));
			CHECK(summary.buffered == plan.delivery.buffered);
			CHECK(summary.materialized == plan.delivery.materialized);
			CHECK(summary.direct == 0);
			// The exchange accounts for whole chunks read, even if LIMIT returns only a prefix.
			const auto read_rows = ((limit + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE) * STANDARD_VECTOR_SIZE;
			for (idx_t idx = 0; idx < consumers; idx++) {
				const auto mode = cte.exchange->GetConsumerMode(idx);
				const auto expected = idx == 0 && prefix && !exhaustive ? STANDARD_VECTOR_SIZE : read_rows;
				const auto progress = cte.exchange->ScanProgress(idx, 0);
				REQUIRE(progress.IsValid());
				CHECK(progress.total == double(control->emitted.load()));
				CHECK(progress.done ==
				      (mode == PipelineBroadcastExchangeConsumerMode::BUFFERED ? double(expected) : 0));
			}
			CHECK(cte.GetExecutionMode() ==
			      (streaming ? CTEExecutionMode::STREAMING_FANOUT : CTEExecutionMode::HYBRID_FANOUT));
		} else {
			CHECK(cte.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
		}
	}
}

TEST_CASE("CBO recursive steps rescan later batches of one materialized producer",
          "[cbo][cbo_plan_selection][cbo_recursive_delivery]") {
	const auto threads = GENERATE(1, 2);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads) +
	                          "; SET max_execution_time=10000; SET debug_enable_cbo=true; SET debug_cbo_budget=300000; "
	                          "SET disabled_optimizers='join_order,build_side_probe_side'"));
	auto control = CTELifecycleSource::Register(con);
	const auto stride = STANDARD_VECTOR_SIZE;
	control->rows = 4 * stride + 1;
	const string sql = "WITH RECURSIVE s AS MATERIALIZED (SELECT i,i-" + to_string(stride) +
	                   " AS prev FROM cbo_cte_lifecycle_source()), "
	                   "walk(x) AS (SELECT i FROM s WHERE i=0 UNION ALL "
	                   "SELECT i FROM s JOIN walk ON prev=x) SELECT x FROM walk ORDER BY x";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	auto &root = InstallFixedQuery(con, *prepared, sql, 300000);
	REQUIRE(root.type == PhysicalOperatorType::CTE);
	auto &cte = root.Cast<PhysicalCTE>();
	REQUIRE_FALSE(cte.exchange);
	REQUIRE(cte.cte_scans.size() == 2);
	// The invariant build side can be cached between iterations. The probe must read s.
	REQUIRE(SelectedPhysicalCount(root, PhysicalOperatorType::HASH_JOIN) == 1);
	vector<reference<const PhysicalOperator>> pending {root};
	while (!pending.empty()) {
		auto &op = pending.back().get();
		pending.pop_back();
		if (op.type == PhysicalOperatorType::HASH_JOIN) {
			REQUIRE(SelectedPhysicalCount(op.children[0], PhysicalOperatorType::CTE_SCAN) == 1);
			REQUIRE(SelectedPhysicalCount(op.children[1], PhysicalOperatorType::RECURSIVE_CTE_SCAN) == 1);
		}
		for (auto &child : op.children) {
			pending.push_back(child.get());
		}
	}
	auto result = prepared->Execute();
	REQUIRE_NO_FAIL(*result);
	REQUIRE(result->Collection().Count() == 5);
	for (idx_t row = 0; row < 5; row++) {
		CHECK(result->Collection().GetValue(0, row) == Value::BIGINT(int64_t(row * stride)));
	}
	CHECK(control->initialized == 1);
	CHECK(control->emitted == 4 * stride + 1);
	CHECK(control->active == 0);
	REQUIRE(cte.working_table);
	CHECK(cte.working_table->Count() == 4 * stride + 1);
}

TEST_CASE("CBO fixed direct grouped readers restart after a producer interrupt",
          "[cbo][cbo_plan_selection][cbo_cte_grouped_readers][cbo_cte_grouped_interrupt]") {
	const auto threads = GENERATE(1, 2);
	const auto external = GENERATE(false, true);
	CAPTURE(threads, external);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	const string sql = "WITH q AS MATERIALIZED (SELECT i%257 x,i%509 y FROM cbo_cte_lifecycle_source()) "
	                   "SELECT a.n,b.n FROM (SELECT count(x) n FROM (SELECT x FROM q GROUP BY x) dx) a,"
	                   "(SELECT count(y) n FROM (SELECT y FROM q GROUP BY y) dy) b";
	auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::ADAPTIVE);
	auto &cte = plan.root->Cast<PhysicalCTE>();
	REQUIRE(cte.direct_grouped_consumers == 2);
	if (external) {
		InterruptWaitingCTE(con, plan, *control);
	} else {
		control->fault = CTELifecycleSource::Fault::INTERRUPT;
		auto failed = plan.prepared->Execute();
		REQUIRE(failed->HasError());
		REQUIRE(failed->GetErrorObject().Type() == ExceptionType::INTERRUPT);
	}
	CHECK(control->emitted == 3 * STANDARD_VECTOR_SIZE);
	CHECK(control->active == 0);
	control->fault = CTELifecycleSource::Fault::NONE;
	// A full replay would hide groups retained from the interrupted batches.
	control->rows = 17;
	{
		auto result = plan.prepared->Execute();
		REQUIRE_NO_FAIL(*result);
		REQUIRE(CHECK_COLUMN(*result, 0, {Value::BIGINT(17)}));
		REQUIRE(CHECK_COLUMN(*result, 1, {Value::BIGINT(17)}));
		REQUIRE(cte.exchange);
		CHECK(cte.exchange->GetConsumerSummary().direct == 2);
		REQUIRE(cte.working_table);
		CHECK(cte.working_table->Count() == 0);
	}
	CHECK(control->emitted == 17);
	CHECK(control->initialized == 2);
	CHECK(control->active == 0);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO fixed CTE modes release an interrupted or failed producer and execute again",
          "[cbo][cbo_plan_selection][cbo_a54_cte_lifecycle]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	const auto threads = GENERATE(1, 2);
	const auto quota = GENERATE(0, 200000);
	const auto fault = GENERATE(CTELifecycleSource::Fault::INTERRUPT, CTELifecycleSource::Fault::CONVERSION);
	CAPTURE(mode, threads, quota, fault);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	auto expected = CTELifecycleExpected(con, mode);
	REQUIRE_NO_FAIL(*expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	auto plan = PrepareFixedCTEPlan(con, CTELifecycleQuery(mode), quota);
	CHECK(control->initialized == 0);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		CAPTURE(repeat);
		control->fault = fault;
		{
			auto failed = plan.prepared->Execute();
			REQUIRE(failed->HasError());
			CHECK(
			    failed->GetErrorObject().Type() ==
			    (fault == CTELifecycleSource::Fault::INTERRUPT ? ExceptionType::INTERRUPT : ExceptionType::CONVERSION));
		}
		CHECK(control->emitted == 3 * STANDARD_VECTOR_SIZE);
		CHECK(control->active == 0);
		if (mode != CTEExecutionMode::STREAMING_FANOUT) {
			CHECK(control->memory_at_fault > baseline);
		}
		control->fault = CTELifecycleSource::Fault::NONE;
		{
			auto recovered = plan.prepared->Execute();
			CheckCTELifecycleResult(*recovered, *expected, *plan.root, mode);
		}
		CHECK(control->emitted == CTELifecycleSource::ROWS);
		CHECK(control->active == 0);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 4);
	CHECK(control->initialized == 4);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO fixed CTE modes close during producer execution and reuse the same graph",
          "[cbo][cbo_plan_selection][cbo_a54_cte_lifecycle]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	const auto quota = GENERATE(0, 200000);
	CAPTURE(mode, quota);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto control = CTELifecycleSource::Register(con);
	auto expected = CTELifecycleExpected(con, mode);
	REQUIRE_NO_FAIL(*expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	auto plan = PrepareFixedCTEPlan(con, CTELifecycleQuery(mode), quota);
	CHECK(control->initialized == 0);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		CAPTURE(repeat);
		{
			auto pending = plan.prepared->Submit();
			REQUIRE_FALSE(pending->HasError());
			pending->Materialize();
			bool progressed = false;
			for (idx_t step = 0; step < 1000; step++) {
				auto state = pending->ExecuteTask();
				if (IsTerminal(state)) {
					break;
				}
				if (control->emitted > 0 && control->emitted < CTELifecycleSource::ROWS) {
					progressed = true;
					break;
				}
			}
			REQUIRE(progressed);
			REQUIRE(control->active == 1);
			CHECK(plan.root->Cast<PhysicalCTE>().GetExecutionMode() == mode);
			pending->Close();
			CHECK_FALSE(pending->IsOpen());
			pending->Close();
			CHECK(control->emitted > 0);
			CHECK(control->emitted < CTELifecycleSource::ROWS);
		}
		CHECK(control->active == 0);
		{
			auto recovered = plan.prepared->Execute();
			CheckCTELifecycleResult(*recovered, *expected, *plan.root, mode);
		}
		CHECK(control->emitted == CTELifecycleSource::ROWS);
		CHECK(control->active == 0);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 4);
	CHECK(control->initialized == 4);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO adaptive CTE search retains a streamable fixed graph under its native memory limit",
          "[cbo][cbo_plan_selection][cbo_a54_cte_admission]") {
	const auto quota = GENERATE(0, 200000);
	const auto pruning = GENERATE(false, true);
	CAPTURE(quota, pruning);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(
	    con.Query("SET threads=1; CREATE TABLE cs_cte_admission AS SELECT i::BIGINT k FROM range(1000000) t(i); "
	              "SET memory_limit='4MB'"));
	const string sql = "WITH q AS MATERIALIZED (SELECT k FROM cs_cte_admission) SELECT sum(k) s FROM q";
	auto expected = con.Query("SELECT 499999500000::HUGEINT s");
	REQUIRE_NO_FAIL(*expected);
	for (bool constrained : {false, true}) {
		CAPTURE(constrained);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		optional_ptr<PhysicalOperator> fixed;
		con.BeginTransaction();
		{
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, quota);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, pruning);
			SearchEnvironment environment;
			if (constrained) {
				environment.resources.memory_limit_bytes = 4000000;
			}
			auto selected = engine.Optimize(root, required, environment);
			REQUIRE(selected.best);
			CHECK(selected.best->cost.peak_memory_bytes > 4000000);
			CHECK(selected.best->cost.memory_check_deferred);
			CHECK(selected.best->cost.reclaimable_memory_bytes == 0);
			CHECK(selected.best->cost.spill_bytes == 0);
			if (constrained) {
				auto strict = environment;
				strict.resources.require_known_memory = true;
				CHECK_FALSE(engine.Optimize(root, required, strict).best);
				auto zero = environment;
				zero.resources.memory_limit_bytes = 0;
				CHECK_FALSE(engine.Optimize(root, required, zero).best);
			}
			auto artifact =
			    NativePlanSelection::ExtractPhysicalTree(memo, root, *selected.best, provider, budget, *planner.binder);
			auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
			owner.physical_plan = SealAndTranslate(*con.context, std::move(artifact));
			owner.names = planner.names;
			owner.types = planner.types;
			owner.properties = planner.properties;
			fixed = owner.physical_plan->Root();
			REQUIRE(fixed->type == PhysicalOperatorType::CTE);
		}
		con.Commit();
		auto &config = ClientConfig::GetConfig(*con.context);
		idx_t collections = 0;
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == fixed.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 3; repeat++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			CHECK(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->Collection().Count() == 1);
			CHECK(Value::NotDistinctFrom(result->Collection().GetValue(0, 0), expected->Collection().GetValue(0, 0)));
			auto &cte = fixed->Cast<PhysicalCTE>();
			CHECK(cte.GetExecutionMode() == CTEExecutionMode::STREAMING_FANOUT);
			CHECK(cte.working_table->Count() == 0);
		}
		config.get_result_collector = nullptr;
		CHECK(collections == 3);
	}
}

TEST_CASE("CBO fixed CTE modes recover from native resource rejection without rebuilding the graph",
          "[cbo][cbo_plan_selection][cbo_a54_cte_runtime_memory]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	const auto quota = GENERATE(0, 200000);
	CAPTURE(mode, quota);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET memory_limit='128MB'; SET temp_directory=''"));
	auto control = CTELifecycleSource::Register(con);
	auto expected = CTELifecycleExpected(con, mode);
	REQUIRE_NO_FAIL(*expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	auto plan = PrepareFixedCTEPlan(con, CTELifecycleQuery(mode), quota);
	CHECK(control->initialized == 0);
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='1MB'"));
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	{
		auto limited = plan.prepared->Execute();
		if (mode == CTEExecutionMode::STREAMING_FANOUT) {
			CheckCTELifecycleResult(*limited, *expected, *plan.root, mode);
			CHECK(control->emitted == CTELifecycleSource::ROWS);
		} else {
			REQUIRE(limited->HasError());
			CHECK(limited->GetErrorObject().Type() == ExceptionType::OUT_OF_MEMORY);
			CHECK(control->emitted > 0);
			CHECK(control->emitted < CTELifecycleSource::ROWS);
			CHECK(plan.root->Cast<PhysicalCTE>().GetExecutionMode() == mode);
		}
	}
	CHECK(control->active == 0);
	config.get_result_collector = nullptr;
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='128MB'"));
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto recovered = plan.prepared->Execute();
		CheckCTELifecycleResult(*recovered, *expected, *plan.root, mode);
		CHECK(control->emitted == CTELifecycleSource::ROWS);
		CHECK(control->active == 0);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 4);
	CHECK(control->initialized == 4);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO fixed CTE fanout reselects native modes when the memory budget changes",
          "[cbo][cbo_plan_selection][cbo_a54_cte_runtime_memory]") {
	const auto quota = GENERATE(0, 200000);
	CAPTURE(quota);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET memory_limit='512MB'; CREATE TABLE cs_cte_mode_probe(k BIGINT); "
	                          "INSERT INTO cs_cte_mode_probe VALUES(0),(1),(2),(3)"));
	auto control = CTELifecycleSource::Register(con);
	string columns;
	for (idx_t col = 0; col < 64; col++) {
		if (col) {
			columns += ',';
		}
		columns += "i AS k" + std::to_string(col);
	}
	const string branch = "SELECT count(*) n,sum(p.k) s FROM cs_cte_mode_probe p "
	                      "JOIN (SELECT k0 FROM q) c ON p.k=c.k0";
	const string sql = "WITH q AS MATERIALIZED (SELECT " + columns + " FROM cbo_cte_lifecycle_source()) " + branch +
	                   " UNION ALL " + branch;
	auto expected = con.Query("SELECT * FROM (VALUES (4::BIGINT,6::HUGEINT),(4,6)) t(n,s)");
	REQUIRE_NO_FAIL(*expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	auto plan = PrepareFixedCTEPlan(con, sql, quota);
	CHECK(control->initialized == 0);
	REQUIRE(SelectedPhysicalCount(*plan.root, PhysicalOperatorType::HASH_JOIN) == 2);
	REQUIRE(plan.root->children[0].get().GetTypes().size() == 64);
	REQUIRE(plan.root->children[0].get().estimated_cardinality == CTELifecycleSource::ROWS);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	for (idx_t stage = 0; stage < 3; stage++) {
		CAPTURE(stage);
		const bool high = stage == 1;
		REQUIRE_NO_FAIL(con.Query(high ? "SET memory_limit='512MB'" : "SET memory_limit='192MB'"));
		config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
			collections++;
			REQUIRE(&data.physical_plan->Root() == plan.root.get());
			return PhysicalResultCollector::GetResultCollector(context, data);
		};
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			CAPTURE(repeat);
			auto result = plan.prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			CHECK(result->GetTypes() == expected->GetTypes());
			REQUIRE(result->Collection().Count() == 2);
			for (idx_t row = 0; row < 2; row++) {
				for (idx_t col = 0; col < 2; col++) {
					CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
					                             expected->Collection().GetValue(col, row)));
				}
			}
			auto &cte = plan.root->Cast<PhysicalCTE>();
			CHECK(cte.pipeline_selection_state == CTEPipelineSelectionState::RESOLVED);
			CHECK(cte.GetExecutionMode() ==
			      (high ? CTEExecutionMode::MATERIALIZED : CTEExecutionMode::STREAMING_FANOUT));
			REQUIRE(cte.exchange);
			CHECK(cte.exchange->RegisteredConsumerCount() == 2);
			CHECK(cte.exchange->GetConsumerSummary().unresolved == 0);
			CHECK(cte.working_table->Count() == (high ? CTELifecycleSource::ROWS : 0));
			CHECK(control->emitted == CTELifecycleSource::ROWS);
			CHECK(control->active == 0);
		}
		config.get_result_collector = nullptr;
	}
	CHECK(collections == 6);
	CHECK(control->initialized == 6);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO CTE unknown source cardinality stays unknown through fixed execution and native ownership",
          "[cbo][cbo_plan_selection][cbo_a54_cte_unknown_statistics]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	const auto quota = GENERATE(0, 200000);
	const auto threads = GENERATE(1, 2);
	CAPTURE(mode, quota, threads);
	DuckDB db(nullptr);
	Connection con(db);
	auto control = CTELifecycleSource::Register(con, false);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='128MB'; SET max_temp_directory_size='0B'; "
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=" +
	                          std::to_string(quota)));
	auto expected = CTELifecycleExpected(con, mode);
	REQUIRE_NO_FAIL(*expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	auto sql = CTELifecycleQuery(mode);
	auto plan = PrepareFixedCTEPlan(con, sql, quota, true);
	CHECK(control->initialized == 0);
	CHECK(control->active == 0);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 3; repeat++) {
		auto result = plan.prepared->Execute();
		CheckCTELifecycleResult(*result, *expected, *plan.root, mode);
		CHECK(control->emitted == CTELifecycleSource::ROWS);
		CHECK(control->active == 0);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 3);
	CHECK(control->initialized == 3);
	{
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected->GetTypes());
		REQUIRE(result->Collection().Count() == expected->Collection().Count());
		for (idx_t row = 0; row < expected->Collection().Count(); row++) {
			for (idx_t col = 0; col < expected->ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected->Collection().GetValue(col, row)));
			}
		}
	}
	CHECK(control->initialized == 4);
	CHECK(control->emitted == CTELifecycleSource::ROWS);
	CHECK(control->active == 0);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

TEST_CASE("CBO fixed CTE graphs release empty populations before and after a nonempty execution",
          "[cbo][cbo_plan_selection][cbo_a54_cte_empty_population]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	const auto quota = GENERATE(0, 200000);
	const auto threads = GENERATE(1, 2);
	const auto known = GENERATE(false, true);
	CAPTURE(mode, quota, threads, known);
	DuckDB db(nullptr);
	Connection con(db);
	auto control = CTELifecycleSource::Register(con, known);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	REQUIRE_NO_FAIL(con.Query("SET memory_limit='128MB'; SET max_temp_directory_size='0B'; "
	                          "SET debug_enable_cbo=true; SET debug_cbo_budget=" +
	                          std::to_string(quota)));
	const auto nonempty_rows = STANDARD_VECTOR_SIZE + idx_t(3);
	auto empty_expected = CTELifecycleExpected(con, mode, 0);
	auto nonempty_expected = CTELifecycleExpected(con, mode, nonempty_rows);
	REQUIRE_NO_FAIL(*empty_expected);
	REQUIRE_NO_FAIL(*nonempty_expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	const auto sql = CTELifecycleQuery(mode);
	auto plan = PrepareFixedCTEPlan(con, sql, quota, !known, true);
	CHECK(control->initialized == 0);
	CHECK(control->active == 0);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		CHECK(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (auto rows : {idx_t(0), nonempty_rows, idx_t(0)}) {
		CAPTURE(rows);
		control->rows = rows;
		auto &expected = rows ? *nonempty_expected : *empty_expected;
		for (idx_t repeat = 0; repeat < 2; repeat++) {
			auto result = plan.prepared->Execute();
			CheckCTELifecycleResult(*result, expected, *plan.root, mode, rows);
			CHECK(control->emitted == rows);
			CHECK(control->active == 0);
		}
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 6);
	CHECK(control->initialized == 6);
	{
		auto &expected = *empty_expected;
		auto result = con.Query(sql);
		REQUIRE_NO_FAIL(*result);
		CHECK(result->GetTypes() == expected.GetTypes());
		REQUIRE(result->Collection().Count() == expected.Collection().Count());
		for (idx_t row = 0; row < expected.Collection().Count(); row++) {
			for (idx_t col = 0; col < expected.ColumnCount(); col++) {
				CHECK(Value::NotDistinctFrom(result->Collection().GetValue(col, row),
				                             expected.Collection().GetValue(col, row)));
			}
		}
	}
	CHECK(control->initialized == 7);
	CHECK(control->emitted == 0);
	CHECK(control->active == 0);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}

#ifndef DUCKDB_NO_THREADS
TEST_CASE("CBO fixed CTE modes recover after an external interrupt during a waiting producer",
          "[cbo][cbo_plan_selection][cbo_a54_cte_external_interrupt]") {
	const auto mode =
	    GENERATE(CTEExecutionMode::STREAMING_FANOUT, CTEExecutionMode::MATERIALIZED, CTEExecutionMode::HYBRID_FANOUT);
	const auto threads = GENERATE(1, 2);
	CAPTURE(mode, threads);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=" + std::to_string(threads)));
	auto control = CTELifecycleSource::Register(con);
	auto expected = CTELifecycleExpected(con, mode);
	REQUIRE_NO_FAIL(*expected);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto baseline = buffers.GetUsedMemory();
	auto plan = PrepareFixedCTEPlan(con, CTELifecycleQuery(mode), 0);
	CHECK(control->initialized == 0);
	auto &config = ClientConfig::GetConfig(*con.context);
	idx_t collections = 0;
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		collections++;
		REQUIRE(&data.physical_plan->Root() == plan.root.get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (idx_t repeat = 0; repeat < 2; repeat++) {
		CAPTURE(repeat);
		InterruptWaitingCTE(con, plan, *control);
		CHECK(control->emitted == 3 * STANDARD_VECTOR_SIZE);
		CHECK(control->active == 0);
		if (mode != CTEExecutionMode::STREAMING_FANOUT) {
			CHECK(control->memory_at_fault > baseline);
		}
		{
			auto recovered = plan.prepared->Execute();
			CheckCTELifecycleResult(*recovered, *expected, *plan.root, mode);
		}
		CHECK(control->emitted == CTELifecycleSource::ROWS);
		CHECK(control->active == 0);
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 4);
	CHECK(control->initialized == 4);
	plan.prepared.reset();
	CHECK(buffers.GetUsedMemory() == baseline);
}
#endif

TEST_CASE("CBO initial plans can build a CTE with required native batch indexes",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy]") {
	const auto known_memory = GENERATE(false, true);
	const auto boundary = GENERATE(0, 1, 2, 3, 4, 5, 6);
	CAPTURE(known_memory, boundary);
	DuckDB db(nullptr);
	Connection con(db);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto vector_bytes = STANDARD_VECTOR_SIZE * sizeof(int32_t) + ValidityMask::STANDARD_MASK_SIZE;
	const auto full_rows = buffers.GetBlockSize() / vector_bytes * STANDARD_VECTOR_SIZE;
	const auto payload_rows = buffers.GetBlockSize() / sizeof(int32_t);
	REQUIRE(full_rows + 2 <= payload_rows);
	const auto vectors = buffers.GetBlockSize() / vector_bytes;
	const vector<idx_t> counts {
	    3, full_rows, full_rows + 2, payload_rows + 1, full_rows, full_rows + 2, (vectors + 1) * STANDARD_VECTOR_SIZE};
	const auto rows = counts[boundary];
	const idx_t columns = boundary == 6 ? vectors + 1 : boundary >= 4 ? 2 : 1;
	const auto vector_count = columns * ((rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE);
	const auto blocks = (vector_count + vectors - 1) / vectors;
	CAPTURE(rows, columns, blocks);
	string expressions = "i::INTEGER k";
	for (idx_t col = 1; col < columns; col++) {
		expressions += ", (i+" + to_string(col) + ")::INTEGER k" + to_string(col);
	}
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cs_cte_fixed AS "
	                          "SELECT " +
	                          expressions + " FROM range(" + to_string(rows) + ") t(i)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT * FROM cs_cte_fixed) SELECT * FROM q";
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Memo memo;
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 0);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	required.native_source_batch_index = true;
	SearchEngine engine(memo, statistics, budget, provider);
	SearchEnvironment environment;
	environment.resources.require_known_memory = known_memory;
	const auto storage_bytes = blocks * buffers.GetBlockAllocSize();
	environment.resources.memory_limit_bytes = storage_bytes;
	const auto result = engine.Optimize(root, required, environment);
	REQUIRE(result.best);
	CHECK(budget.GetConsumedWork() == 0);
	REQUIRE(result.best->input.operation == CostOperation::CTE);
	CHECK(result.best->input.cte_policy == CTEExecutionPolicy::MATERIALIZE);
	REQUIRE(result.best->input.cte_materialization_rows.IsValid());
	CHECK(result.best->input.cte_materialization_rows.GetIndex() == rows);
	REQUIRE(result.best->properties.native_source_batch_index);
	CHECK(*result.best->properties.native_source_batch_index);
	CHECK_FALSE(result.best->cost.deferred_memory);
	CHECK_FALSE(result.best->cost.memory_check_deferred);
	CHECK(result.best->cost.GetRequiredPeakMemory() == storage_bytes);
	auto constrained = environment;
	constrained.resources.require_known_memory = true;
	constrained.resources.memory_limit_bytes = storage_bytes - 1;
	CHECK_FALSE(engine.Optimize(root, required, constrained).best);
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	REQUIRE(owner.physical_plan->Root().type == PhysicalOperatorType::CTE);
	auto &fixed = owner.physical_plan->Root().Cast<PhysicalCTE>();
	CHECK(fixed.AllSourcesSupportBatchIndex());
	CHECK_FALSE(fixed.exchange);
	con.Commit();
	auto returned = prepared->Execute();
	REQUIRE_NO_FAIL(*returned);
	REQUIRE(returned->Collection().Count() == rows);
	REQUIRE(returned->GetTypes().size() == columns);
	for (idx_t col = 0; col < columns; col++) {
		CHECK(returned->Collection().GetValue(col, rows - 1) == Value::INTEGER(NumericCast<int32_t>(rows - 1 + col)));
	}
	CHECK(fixed.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
	REQUIRE(fixed.working_table);
	CHECK(fixed.working_table->Count() == rows);
	CHECK(fixed.working_table->AllocationSize() == blocks * buffers.GetBlockSize());
}

TEST_CASE("CBO considers both native CTE execution policies with an ordinary memory request",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy]") {
	DuckDB db(nullptr);
	Connection con(db);
	const bool mixed = GENERATE(false, true);
	auto &buffers = BufferManager::GetBufferManager(*con.context);
	const auto width = sizeof(int32_t) + sizeof(int64_t);
	const auto chunk_bytes = STANDARD_VECTOR_SIZE * width + 2 * ValidityMask::STANDARD_MASK_SIZE;
	const auto rows = mixed ? buffers.GetBlockSize() / chunk_bytes * STANDARD_VECTOR_SIZE + 2 : idx_t(3);
	const auto blocks = mixed ? idx_t(2) : idx_t(1);
	CAPTURE(mixed, rows);
	const string columns = mixed ? "i::INTEGER k, i::BIGINT v" : "i::INTEGER k";
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cs_cte_strategies AS SELECT " + columns + " FROM range(1," +
	                          to_string(rows + 1) + ") t(i)"));
	const string sql = "WITH q AS MATERIALIZED (SELECT * FROM cs_cte_strategies) SELECT " +
	                   string(mixed ? "sum(k) + sum(v)" : "sum(k)") + " FROM q";
	auto adaptive_statement = con.Prepare(sql);
	auto materialized_statement = con.Prepare(sql);
	REQUIRE_FALSE(adaptive_statement->HasError());
	REQUIRE_FALSE(materialized_statement->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 200000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	const auto seeds = provider.GetSeedCandidates(root, required, {}, budget);
	REQUIRE(seeds.size() == 2);
	CHECK(seeds[0].cost.cte_policy == CTEExecutionPolicy::ADAPTIVE);
	CHECK(seeds[1].cost.cte_policy == CTEExecutionPolicy::MATERIALIZE);
	CHECK(seeds[0].physical_operator != seeds[1].physical_operator);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.outcome == SearchOutcome::COMPLETED);
	REQUIRE(result.best);
	shared_ptr<const CostContext> adaptive;
	shared_ptr<const CostContext> materialized;
	for (const auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
		if (!candidate->IsExecutable() || !candidate->cost.feasible ||
		    candidate->input.operation != CostOperation::CTE) {
			continue;
		}
		auto &mode = candidate->input.cte_policy == CTEExecutionPolicy::ADAPTIVE ? adaptive : materialized;
		mode = candidate;
	}
	REQUIRE(adaptive);
	REQUIRE(materialized);
	CHECK(adaptive->physical_expression != materialized->physical_expression);
	CHECK(adaptive->children[1]->context != materialized->children[1]->context);
	REQUIRE(adaptive->cost.deferred_memory);
	const auto block_bytes = blocks * buffers.GetBlockAllocSize();
	CHECK(adaptive->cost.deferred_memory->conditional_peak_bytes == block_bytes);
	CHECK_FALSE(materialized->cost.deferred_memory);
	REQUIRE(materialized->input.cte_materialization_rows.IsValid());
	REQUIRE(materialized->input.cte_materialization_rows.GetIndex() == rows);
	auto estimated_input = materialized->input;
	estimated_input.cte_materialization_rows = optional_idx();
	const auto &resources = materialized->key->environment.resources;
	const auto estimated = NativeCostModel().Estimate(
	    estimated_input, resources, {materialized->children[0]->cost, materialized->children[1]->cost});
	REQUIRE(estimated.feasible);
	CHECK(estimated.memory_is_estimate);
	CHECK(estimated.GetRequiredPeakMemory() == materialized->cost.GetRequiredPeakMemory());
	vector<optional_ptr<PhysicalCTE>> fixed_roots;
	for (const auto &candidate : {adaptive, materialized}) {
		const auto logical_bytes = rows * (mixed ? width : sizeof(int32_t));
		CHECK(candidate->input.cte_delivery.direct == (candidate == adaptive ? 1 : 0));
		CHECK(candidate->cost.write_bytes == (candidate == adaptive ? 0 : logical_bytes));
		auto parameters = provider.GetParameters(*candidate).GetProgram<NativeCTEParameters>();
		REQUIRE(parameters);
		CHECK(parameters->execution_policy == candidate->input.cte_policy);
		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *candidate, provider, budget, *planner.binder);
		auto fixed = SealAndTranslate(*con.context, std::move(selected));
		REQUIRE(fixed->Root().type == PhysicalOperatorType::CTE);
		auto &cte = fixed->Root().Cast<PhysicalCTE>();
		CHECK(bool(cte.exchange) == (candidate == adaptive));
		fixed_roots.emplace_back(cte);
		auto &prepared = candidate == adaptive ? *adaptive_statement : *materialized_statement;
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared.GetName()));
		owner.physical_plan = std::move(fixed);
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
	}
	con.Commit();
	idx_t collections = 0;
	auto &config = ClientConfig::GetConfig(*con.context);
	config.get_result_collector = [&](ClientContext &context, PreparedStatementData &data) {
		REQUIRE(collections < fixed_roots.size());
		REQUIRE(&data.physical_plan->Root() == fixed_roots[collections++].get());
		return PhysicalResultCollector::GetResultCollector(context, data);
	};
	for (auto prepared :
	     {reference<PreparedStatement>(*adaptive_statement), reference<PreparedStatement>(*materialized_statement)}) {
		auto returned = prepared.get().Execute();
		REQUIRE_NO_FAIL(*returned);
		CHECK(CHECK_COLUMN(returned, 0, {Value::HUGEINT(rows * (rows + 1) / (mixed ? 1 : 2))}));
	}
	config.get_result_collector = nullptr;
	CHECK(collections == 2);
	auto &direct = *fixed_roots[0];
	REQUIRE(direct.exchange);
	CHECK(direct.exchange->GetConsumerSummary().direct == 1);
	REQUIRE(direct.working_table);
	CHECK(direct.working_table->Count() == 0);
	auto &fixed_materialized = *fixed_roots[1];
	CHECK(fixed_materialized.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
	REQUIRE(fixed_materialized.working_table);
	CHECK(fixed_materialized.working_table->Count() == rows);
	CHECK(fixed_materialized.working_table->AllocationSize() == blocks * buffers.GetBlockSize());
}

TEST_CASE("CBO fixed ordered CTE reports the blocks retained across source batches",
          "[cbo][cbo_plan_selection][cbo_cte_fixed_policy][batch_memory]") {
	const auto threads = GENERATE(1, 2);
	CAPTURE(threads);
	const auto path = TestCreatePath("cbo_cte_batched_storage.duckdb");
	TestDeleteFile(path);
	{
		DuckDB db(nullptr);
		Connection con(db);
		const auto rows = 3 * STANDARD_VECTOR_SIZE;
		REQUIRE_NO_FAIL(con.Query("SET threads=" + to_string(threads) + "; ATTACH '" +
		                          StringUtil::Replace(path, "'", "''") + "' AS cte_batches (ROW_GROUP_SIZE " +
		                          to_string(STANDARD_VECTOR_SIZE) + "); CREATE TABLE cte_batches.numbers AS " +
		                          "SELECT i::INTEGER k FROM range(" + to_string(rows) +
		                          ") t(i); CHECKPOINT cte_batches"));
		const string sql = "WITH q AS MATERIALIZED (SELECT k FROM cte_batches.numbers) SELECT k FROM q";
		auto plan = PrepareFixedCTEPlan(con, sql, 200000, false, false, CTEExecutionPolicy::MATERIALIZE);
		auto &cte = plan.root->Cast<PhysicalCTE>();
		REQUIRE_FALSE(cte.exchange);
		REQUIRE(cte.use_batch_index == (threads > 1));
		auto &buffers = BufferManager::GetBufferManager(*con.context);
		auto column_memory = [&] {
			return buffers.GetMemoryUsageInfo()[idx_t(MemoryTag::COLUMN_DATA)].size;
		};
		const auto baseline = column_memory();
		{
			auto result = plan.prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			vector<Value> expected;
			expected.reserve(rows);
			for (idx_t row = 0; row < rows; row++) {
				expected.emplace_back(Value::INTEGER(int32_t(row)));
			}
			CHECK(CHECK_COLUMN(result, 0, expected));
		}
		REQUIRE(cte.GetExecutionMode() == CTEExecutionMode::MATERIALIZED);
		REQUIRE(cte.working_table->Count() == rows);
		REQUIRE(cte.working_table->GetSegments().size() == (threads > 1 ? 3 : 1));
		const auto held = column_memory() - baseline;
		REQUIRE(held > 0);
		REQUIRE(held % buffers.GetBlockAllocSize() == 0);
		const auto blocks = held / buffers.GetBlockAllocSize();
		CHECK(blocks <= idx_t(threads));
		CHECK(cte.working_table->AllocationSize() == blocks * buffers.GetBlockSize());
	}
	TestDeleteFile(path);
}

static double SerialSinkSetup(Connection &con) {
	auto &buffer_manager = BufferManager::GetBufferManager(*con.context);
	return double(RadixHTMemoryConfig(sizeof(idx_t), true, false, 1, buffer_manager.GetOperatorMemoryLimit(),
	                                  buffer_manager.GetBlockAllocSize())
	                  .SinkCapacity());
}

TEST_CASE("CBO aggregate work follows shared native argument projections",
          "[cbo][cbo_plan_selection][cbo_aggregate_projection_work]") {
	const auto shape = GENERATE(0, 1, 2, 3);
	const idx_t rows = GENERATE(idx_t(3), 2 * idx_t(STANDARD_VECTOR_SIZE) + 1);
	const auto batches = (rows + STANDARD_VECTOR_SIZE - 1) / STANDARD_VECTOR_SIZE;
	const bool grouped = shape == 1;
	const bool inline_filter = shape == 2;
	CAPTURE(shape, rows);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=0; CREATE TABLE cs_aggregate_work AS "
	                          "SELECT k::INTEGER k, (CASE WHEN k%2=0 THEN k END)::INTEGER j FROM range(1, " +
	                          to_string(rows + 1) + ") t(k)"));
	con.BeginTransaction();
	double expression_work[2];
	for (auto shared : {false, true}) {
		CAPTURE(shared);
		string sql;
		if (grouped) {
			sql = shared ? "SELECT k%2, sum(k) FILTER (WHERE k>1), max(k) FILTER (WHERE k>1) "
			               "FROM cs_aggregate_work GROUP BY 1"
			             : "SELECT k%2, sum(k) FILTER (WHERE k>1), max(k) FILTER (WHERE k<3) "
			               "FROM cs_aggregate_work GROUP BY 1";
		} else if (inline_filter) {
			sql = shared ? "SELECT sum(k) FILTER (WHERE k>1), max(k) FILTER (WHERE k>1), sum(1) FROM cs_aggregate_work"
			             : "SELECT sum(k) FILTER (WHERE k>1), max(k) FILTER (WHERE k<3), sum(1) FROM cs_aggregate_work";
		} else if (shape == 3) {
			sql = shared ? "SELECT sum(coalesce(j,k+1)), max(coalesce(j,k+1)) FROM cs_aggregate_work"
			             : "SELECT sum(coalesce(j,k+1)), max(coalesce(j,k+2)) FROM cs_aggregate_work";
		} else {
			sql = shared ? "SELECT sum(k+1), max(k+1) FROM cs_aggregate_work"
			             : "SELECT sum(k+1), max(k+2) FROM cs_aggregate_work";
		}
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto aggregate = result.best;
		const auto expected =
		    grouped ? NativePhysicalImplementation::HASH_AGGREGATE : NativePhysicalImplementation::UNGROUPED_AGGREGATE;
		while (provider.GetParameters(*aggregate).implementation != expected) {
			REQUIRE(aggregate->children.size() == 1);
			aggregate = aggregate->children[0];
		}
		REQUIRE(aggregate->input.inputs[0].local_rows == rows);
		expression_work[shared] = aggregate->input.extra_cpu_work;
		if (grouped) {
			// A computed grouping key, one or two projected filters, and the hash key visits.
			const auto key_and_argument = 2 * rows + 3 * batches;
			const auto projected_filter = 2 * rows + 2 * batches;
			CHECK(expression_work[shared] ==
			      SerialSinkSetup(con) + key_and_argument + (shared ? 1 : 2) * projected_filter);
		} else if (inline_filter) {
			// Project the column and constant once per batch. Inline comparisons still process rows.
			CHECK(expression_work[shared] == (shared ? 3 : 6) * rows + 2 * batches);
		} else if (shape == 3) {
			// Only the first COALESCE input receives the whole batch.
			CHECK(expression_work[shared] == (shared ? 1 : 2) * (4 * rows + batches));
		} else {
			CHECK(expression_work[shared] == (shared ? 1 : 2) * (rows + 2 * batches));
		}
		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto fixed = SealAndTranslate(*con.context, std::move(selected));
		const auto expected_root =
		    grouped ? PhysicalOperatorType::HASH_GROUP_BY : PhysicalOperatorType::UNGROUPED_AGGREGATE;
		optional_ptr<const PhysicalOperator> physical = fixed->Root();
		while (physical->type != expected_root) {
			REQUIRE(physical->children.size() == 1);
			physical = physical->children[0].get();
		}
		REQUIRE(physical->children.size() == 1);
		auto &projection = physical->children[0].get();
		REQUIRE(projection.type == PhysicalOperatorType::PROJECTION);
		const auto projected_columns = inline_filter ? 2 : (grouped ? 2 : 0) + (shared ? 1 : 2);
		REQUIRE(projection.GetTypes().size() == idx_t(projected_columns));
	}
	CHECK(expression_work[1] < expression_work[0]);
	con.Rollback();
}

TEST_CASE("CBO scalar aggregate work distinguishes native state dispatch paths",
          "[cbo][cbo_plan_selection][cbo_ungrouped_state_work]") {
	const bool with_distinct = GENERATE(false, true);
	CAPTURE(with_distinct);
	static atomic<idx_t> initialized {0};
	static aggregate_initialize_t initialize;
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; CREATE TABLE cs_state_work(k INTEGER); "
	                          "INSERT INTO cs_state_work VALUES (1), (NULL), (3)"));
	const string sql =
	    with_distinct ? "SELECT count(k), count(DISTINCT k) FROM cs_state_work" : "SELECT count(k) FROM cs_state_work";
	double cpu_work[2];
	for (const bool clustered : {false, true}) {
		CAPTURE(clustered);
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		Memo memo;
		Parser parser(*con.context);
		parser.ParseQuery(sql);
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &aggregate_node = *planner.plan->children[0];
		REQUIRE(aggregate_node.type == LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY);
		const auto functions_count = with_distinct ? idx_t(2) : idx_t(1);
		REQUIRE(aggregate_node.expressions.size() == functions_count);
		initialize = aggregate_node.expressions[0]->Cast<BoundAggregateExpression>().Function().GetStateInitCallback();
		for (auto &expression : aggregate_node.expressions) {
			auto &aggregate = expression->Cast<BoundAggregateExpression>();
			REQUIRE(aggregate.Function().GetStateInitCallback() == initialize);
			REQUIRE(aggregate.Function().HasStateClusterUpdateCallback());
			aggregate.FunctionMutable().SetStateInitCallback(
			    [](AggregateStateInput &input, data_ptr_t *states, idx_t count) {
				    initialized += count;
				    initialize(input, states, count);
			    });
			aggregate.FunctionMutable().SetStatisticsCallback(nullptr);
			if (!clustered) {
				aggregate.FunctionMutable().SetStateClusterUpdateCallback(nullptr);
			}
		}
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 10000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		auto result = engine.Optimize(root, required);
		REQUIRE(result.best);
		auto selected_aggregate = result.best;
		while (provider.GetParameters(*selected_aggregate).implementation !=
		       NativePhysicalImplementation::UNGROUPED_AGGREGATE) {
			REQUIRE(selected_aggregate->children.size() == 1);
			selected_aggregate = selected_aggregate->children[0];
		}
		REQUIRE(selected_aggregate->input.inputs[0].local_rows == 3);
		auto &recipe = provider.GetParameters(*selected_aggregate);
		REQUIRE(recipe.AggregateProgram().expressions);
		auto functions = recipe.AggregateProgram().expressions->Copy();
		REQUIRE(functions[0]->Cast<BoundAggregateExpression>().Function().HasStateClusterUpdateCallback() == clustered);
		REQUIRE(selected_aggregate->input.aggregate_state_work);
		auto &state_work = *selected_aggregate->input.aggregate_state_work;
		if (!with_distinct) {
			CHECK(state_work.update_rows == 3);
		}
		CHECK(state_work.state_pointer_writes == (clustered ? 0 : state_work.update_rows));
		CHECK(state_work.combine_states == functions_count);
		CHECK(state_work.finalize_states == functions_count);
		cpu_work[clustered] = selected_aggregate->cost.cpu_work;

		auto selected =
		    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
		owner.names = planner.names;
		owner.types = planner.types;
		owner.properties = planner.properties;
		con.Commit();
		initialized = 0;
		auto returned = prepared->Execute();
		REQUIRE_NO_FAIL(*returned);
		REQUIRE(returned->Collection().Count() == 1);
		for (idx_t i = 0; i < functions_count; i++) {
			CHECK(returned->Collection().GetValue(i, 0) == Value::BIGINT(2));
		}
		CHECK(initialized == (with_distinct ? 6 : 2));
		CHECK(state_work.initialize_states == initialized.load());
	}
	if (!with_distinct) {
		CHECK(cpu_work[0] - cpu_work[1] == 3);
	}
}

TEST_CASE("CBO grouped aggregate state work follows native grouping sets",
          "[cbo][cbo_plan_selection][cbo_grouped_state_work]") {
	const bool force_export = GENERATE(false, true);
	const bool total_first = GENERATE(false, true);
	CAPTURE(force_export, total_first);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=0; CREATE TABLE cs_group_state AS "
	                          "SELECT i::INTEGER AS k, repeat(chr(65 + i::INTEGER), 32) AS payload "
	                          "FROM range(1, 4) AS t(i)"));
	REQUIRE_NO_FAIL(con.Query(force_export ? "SET debug_force_external=true" : "SET debug_force_external=false"));
	const string sql = string("SELECT k, count(*), min(payload) FROM cs_group_state GROUP BY GROUPING SETS ") +
	                   (total_first ? "((), (k))" : "((k), ())");
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Memo memo;
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 10000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto aggregate = result.best;
	while (provider.GetParameters(*aggregate).implementation != NativePhysicalImplementation::HASH_AGGREGATE) {
		REQUIRE(aggregate->children.size() == 1);
		aggregate = aggregate->children[0];
	}
	REQUIRE(aggregate->children.size() == 1);
	REQUIRE(aggregate->input.inputs[0].local_rows == 3);
	const auto output_rows = aggregate->input.output.local_rows;
	const auto imported_rows = force_export ? output_rows : 0;
	REQUIRE(aggregate->input.aggregate_state_work);
	CHECK(aggregate->input.aggregate_state_work->update_rows == 12);
	CHECK(aggregate->input.aggregate_state_work->initialize_states == 2 * output_rows);
	CHECK(aggregate->input.aggregate_state_work->import_states == 2 * imported_rows);
	CHECK(aggregate->input.aggregate_state_work->merge_key_work == imported_rows);
	CHECK(aggregate->input.aggregate_state_work->combine_states == 0);
	CHECK(aggregate->input.aggregate_state_work->finalize_states == 2 * output_rows);
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	con.Commit();
	auto returned = prepared->Execute();
	REQUIRE_NO_FAIL(*returned);
	REQUIRE(returned->Collection().Count() == 4);
	const auto extra_state_work = aggregate->cost.cpu_work - aggregate->children[0]->cost.cpu_work -
	                              aggregate->input.extra_cpu_work - aggregate->input.inputs[0].local_rows - output_rows;
	CHECK(extra_state_work == 12 + 4 * output_rows + 3 * imported_rows);
	const auto first_groups = total_first ? 1 : output_rows - 1;
	const auto remaining_work = (output_rows - first_groups) * (force_export ? 5 : 2);
	CHECK(aggregate->cost.total - aggregate->cost.startup == Approx(output_rows + remaining_work));
}

TEST_CASE("CBO hash aggregate costs selected scan key overlap", "[cbo][cbo_plan_selection][cbo_hash_merge_overlap]") {
	enum class Layout : uint8_t { CLUSTERED, INTERLEAVED, VECTOR_SCHEDULE, UPDATED_KEY };
	const auto layout = GENERATE(Layout::CLUSTERED, Layout::INTERLEAVED, Layout::VECTOR_SCHEDULE, Layout::UPDATED_KEY);
	const auto force_export = GENERATE(false, true);
	CAPTURE(idx_t(layout), force_export);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=2; SET perfect_ht_threshold=0; SET memory_limit='112MB'"));
	REQUIRE_NO_FAIL(con.Query(force_export ? "SET debug_force_external=true" : "SET debug_force_external=false"));
	if (layout == Layout::VECTOR_SCHEDULE) {
		REQUIRE_NO_FAIL(con.Query("PRAGMA verify_parallelism"));
	}
	const string key = layout == Layout::INTERLEAVED ? "i % 4096" : "i // 160";
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE cs_merge AS SELECT i AS unused, " + key +
	                          " AS k, repeat('x', 32) AS payload FROM range(655360) t(i)"));
	if (layout == Layout::UPDATED_KEY) {
		REQUIRE_NO_FAIL(con.Query("UPDATE cs_merge SET k = 1 - k WHERE unused IN (0, 160)"));
	}
	const string sql = "SELECT a, count(*), min(payload) FROM (SELECT k AS a, payload FROM cs_merge) s GROUP BY a";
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
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto aggregate = result.best;
	while (provider.GetParameters(*aggregate).implementation != NativePhysicalImplementation::HASH_AGGREGATE) {
		REQUIRE(aggregate->children.size() == 1);
		aggregate = aggregate->children[0];
	}
	REQUIRE(aggregate->input.aggregate_state_work);
	const auto &state = *aggregate->input.aggregate_state_work;
	const auto groups = aggregate->input.output.local_rows;
	REQUIRE(groups > 0);
	const bool scan_ranges = layout == Layout::INTERLEAVED || layout == Layout::CLUSTERED;
	const auto copies = layout == Layout::INTERLEAVED || (force_export && !scan_ranges) ? 2 : 1;
	CHECK(state.merge_key_work == (scan_ranges || force_export ? groups * copies : 0));
	CHECK(state.combine_states == 2 * groups * (copies - 1));
	CHECK(state.initialize_states == 2 * groups * copies);
	CHECK(state.import_states == (force_export ? 2 * groups * copies : 0));
	if (scan_ranges || force_export) {
		const auto merge_work = state.merge_key_work + state.combine_states + state.import_states;
		const auto first_output = MinValue(groups / 2, double(STANDARD_VECTOR_SIZE));
		CHECK(aggregate->cost.total - aggregate->cost.startup ==
		      Approx(3 * groups - 2 * first_output + merge_work / 2));
	}

	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	con.Commit();
	auto returned = prepared->Execute();
	REQUIRE_NO_FAIL(*returned);
	REQUIRE(returned->Collection().Count() == 4096);
	for (idx_t row = 0; row < returned->Collection().Count(); row++) {
		REQUIRE(returned->Collection().GetValue(1, row) == Value::BIGINT(160));
		REQUIRE(returned->Collection().GetValue(2, row) == Value(string(32, 'x')));
	}
}

TEST_CASE("CBO hash table memory uses each grouping set's own cardinality",
          "[cbo][cbo_plan_selection][cbo_grouped_state_work]") {
	const auto nullable = GENERATE(false, true);
	CAPTURE(nullable);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=0; "
	                          "CREATE TABLE cs_sets AS SELECT (i % 131072)::INTEGER AS k, "
	                          "(i % 65536)::INTEGER AS v FROM range(524288) r(i)"));
	if (nullable) {
		REQUIRE_NO_FAIL(con.Query("INSERT INTO cs_sets VALUES (NULL, 0)"));
	}
	con.BeginTransaction();
	struct Estimate {
		double groups;
		double memory;
		double cpu;
		double merge_key_work;
	};
	auto estimate = [&](const string &sets, double memory_limit = std::numeric_limits<double>::max()) {
		Parser parser(*con.context);
		parser.ParseQuery("SELECT count(*) FROM cs_sets GROUP BY GROUPING SETS (" + sets + ")");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		Memo memo;
		auto root = memo.InsertLogicalPlan(std::move(planner.plan));
		SearchBudget budget(*con.context, 100000);
		NativeStatisticsProvider statistics(*con.context, memo, budget);
		PhysicalSearchSession provider(*con.context, memo, statistics);
		RequiredProperties required;
		required.columns = provider.GetOutputColumns(root, budget);
		SearchEngine engine(memo, statistics, budget, provider);
		SearchEnvironment environment;
		environment.resources.memory_limit_bytes = memory_limit;
		auto result = engine.Optimize(root, required, environment);
		REQUIRE(result.best);
		auto aggregate = result.best;
		while (provider.GetParameters(*aggregate).implementation != NativePhysicalImplementation::HASH_AGGREGATE) {
			REQUIRE(aggregate->children.size() == 1);
			aggregate = aggregate->children[0];
		}
		REQUIRE(aggregate->input.aggregate_memory_bytes);
		REQUIRE(aggregate->input.aggregate_state_work);
		return Estimate {aggregate->input.output.local_rows, *aggregate->input.aggregate_memory_bytes,
		                 aggregate->input.extra_cpu_work, aggregate->input.aggregate_state_work->merge_key_work};
	};
	const auto k = estimate("(k)");
	const auto v = estimate("(v)");
	REQUIRE(k.groups > v.groups);
	REQUIRE(k.memory > v.memory);
	CHECK(k.merge_key_work == 0);
	const auto under_pressure = estimate("(k)", k.memory * 0.9);
	CHECK(under_pressure.merge_key_work >= k.groups);
	const auto duplicates = estimate("(k), (k)");
	CHECK(duplicates.groups == 2 * k.groups);
	CHECK(duplicates.memory == 2 * k.memory);
	const auto input_rows = 524288 + idx_t(nullable);
	CHECK(duplicates.cpu == k.cpu + SerialSinkSetup(con) + input_rows);
	const auto mixed = estimate("(v), (k)");
	CHECK(mixed.groups == v.groups + k.groups);
	CHECK(mixed.memory == v.memory + k.memory);
	const auto with_total = estimate("(k), ()");
	CHECK(with_total.groups == k.groups + 1);
	CHECK(with_total.cpu == k.cpu + SerialSinkSetup(con) + std::ceil(double(input_rows) / STANDARD_VECTOR_SIZE));
	con.Commit();
}

TEST_CASE("CBO prices clustered permutations for regular and DISTINCT hash inputs",
          "[cbo][cbo_plan_selection][cbo_cluster_permutation]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=0; "
	                          "CREATE TABLE perm AS SELECT i, i%3 j, 0 g FROM range(2048) t(i); ANALYZE perm"));
	struct Query {
		string sql;
		idx_t regular_batches;
		bool large_replay;
	};
	const Query queries[] = {
	    {"SELECT count(i), count(DISTINCT j) FROM perm GROUP BY g", 1, false},
	    {"SELECT count(DISTINCT i), count(DISTINCT j) FROM perm GROUP BY g", 0, true},
	    {"SELECT count(i), count(DISTINCT i) FROM perm GROUP BY g", 1, true},
	    {"SELECT count(j), count(DISTINCT i) FROM perm GROUP BY i", 0, false},
	    {"SELECT count(i), count(DISTINCT j) FROM perm GROUP BY GROUPING SETS ((g), ())", 2, false}};
	for (auto &query : queries) {
		auto &sql = query.sql;
		CAPTURE(sql);
		double work[2];
		double permutation = 0;
		for (bool clustered : {false, true}) {
			con.BeginTransaction();
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			auto &node = planner.plan->children[0]->Cast<LogicalAggregate>();
			for (auto &expression : node.expressions) {
				auto &bound = expression->Cast<BoundAggregateExpression>();
				REQUIRE(bound.Function().HasStateClusterUpdateCallback());
				if (!clustered) {
					bound.FunctionMutable().SetStateClusterUpdateCallback(nullptr);
				}
			}
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, 10000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);
			auto aggregate = result.best;
			while (aggregate->input.operation != CostOperation::HASH_AGGREGATE) {
				REQUIRE(aggregate->children.size() == 1);
				aggregate = aggregate->children[0];
			}
			const auto &input = aggregate->input;
			work[clustered] = input.extra_cpu_work;
			REQUIRE(input.inputs[0].local_rows == 2048);
			REQUIRE_FALSE(input.distinct_inputs.empty());
			permutation = query.regular_batches * input.inputs[0].local_rows;
			if (query.large_replay) {
				REQUIRE(input.distinct_inputs.front().local_rows > 1024);
				permutation += input.distinct_inputs.front().local_rows;
			}
			con.Commit();
		}
		CHECK(work[1] - work[0] == Approx(permutation));
	}
}

TEST_CASE("CBO aggregate FILTER costs separate full input from state updates and DISTINCT replay",
          "[cbo][cbo_plan_selection][cbo_aggregate_filter_work]") {
	const bool grouped = GENERATE(false, true);
	const auto filter = GENERATE("false", "NULL::BOOLEAN", "k=2", "random()<2");
	CAPTURE(grouped, filter);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=0; CREATE TABLE cs_filter_state(k INTEGER); "
	                          "INSERT INTO cs_filter_state VALUES (1),(2),(3),(4); ANALYZE cs_filter_state"));
	const string sql = string(grouped ? "SELECT k, " : "SELECT ") + "count(k) FILTER (WHERE " + filter +
	                   "), count(DISTINCT k) FILTER (WHERE " + filter + "), count(*) FROM cs_filter_state" +
	                   (grouped ? " GROUP BY GROUPING SETS ((k), ()) ORDER BY k NULLS LAST" : "");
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
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	auto aggregate = result.best;
	const auto operation = grouped ? CostOperation::HASH_AGGREGATE : CostOperation::UNGROUPED_AGGREGATE;
	while (aggregate->input.operation != operation) {
		REQUIRE(aggregate->children.size() == 1);
		aggregate = aggregate->children[0];
	}
	const auto &input = aggregate->input;
	const idx_t grouping_sets = grouped ? 2 : 1;
	REQUIRE(input.inputs[0].local_rows == 4);
	REQUIRE(input.aggregate_state_work);
	REQUIRE(input.distinct_inputs.size() == grouping_sets);
	double replay_rows = 0;
	for (const auto &replay : input.distinct_inputs) {
		replay_rows += replay.local_rows;
	}
	const auto ordinary_filtered_rows = (input.aggregate_state_work->update_rows - replay_rows) / grouping_sets - 4;
	if (string(filter) == "k=2") {
		CHECK(ordinary_filtered_rows > 0);
		CHECK(ordinary_filtered_rows < 4);
		CHECK(replay_rows <= ordinary_filtered_rows * grouping_sets);
	} else if (string(filter) == "random()<2") {
		CHECK(ordinary_filtered_rows == 4);
	} else {
		CHECK(ordinary_filtered_rows == 0);
		CHECK(replay_rows == 0);
	}
	auto selected =
	    NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *planner.binder);
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	owner.physical_plan = SealAndTranslate(*con.context, std::move(selected));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	con.Commit();
	auto actual = prepared->Execute();
	REQUIRE_NO_FAIL(*actual);
	REQUIRE(actual->Collection().Count() == expected->Collection().Count());
	REQUIRE(actual->GetTypes() == expected->GetTypes());
	for (idx_t row = 0; row < actual->Collection().Count(); row++) {
		for (idx_t column = 0; column < actual->ColumnCount(); column++) {
			CHECK(Value::NotDistinctFrom(actual->Collection().GetValue(column, row),
			                             expected->Collection().GetValue(column, row)));
		}
	}
}

TEST_CASE("CBO perfect hash prices only batches large enough to sample", "[cbo][cbo_plan_selection][cbo_sample_work]") {
	const auto small = GENERATE(false, true);
	struct SampleCase {
		idx_t first;
		idx_t second;
		idx_t samples;
	};
	const SampleCase cases[] = {{127, 0, 0},
	                            {128, 0, 1},
	                            {STANDARD_VECTOR_SIZE + 127, 0, 1},
	                            {STANDARD_VECTOR_SIZE + 128, 0, 2},
	                            {127, 127, 0},
	                            {128, 126, 1},
	                            {128, 128, 2}};
	for (const auto &test : cases) {
		const auto rows = test.first + test.second;
		CAPTURE(test.first, test.second);
		DuckDB db(nullptr);
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=32"));
		auto create = [&](const string &name, idx_t count) {
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE " + name + " AS SELECT (i%" + to_string(small ? 3 : 32) +
			                          ")::TINYINT k FROM range(" + to_string(count) + ") t(i)"));
		};
		create("samples", test.first);
		string source = "samples";
		if (test.second) {
			create("more_samples", test.second);
			source = "(FROM samples UNION ALL FROM more_samples)";
		}
		const string sql = "SELECT k, count(*), sum(k) FROM " + source + " GROUP BY k";
		double work[2];
		for (bool enabled : {false, true}) {
			con.BeginTransaction();
			Parser parser(*con.context);
			parser.ParseQuery(sql);
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
				REQUIRE(planner.plan->children.size() == 1);
				auto aggregate = std::move(planner.plan->children[0]);
				planner.plan = std::move(aggregate);
			}

			for (auto &expression : planner.plan->expressions) {
				auto &bound = expression->Cast<BoundAggregateExpression>();
				REQUIRE(bound.Function().HasStateClusterUpdateCallback());
				if (!enabled) {
					bound.FunctionMutable().SetStateClusterUpdateCallback(nullptr);
				}
			}
			Memo memo;
			auto root = memo.InsertLogicalPlan(std::move(planner.plan));
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics);
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, false);
			auto result = engine.Optimize(root, required);
			REQUIRE(result.best);

			const auto operation = CostOperation::PERFECT_HASH_AGGREGATE;
			shared_ptr<const CostContext> aggregate;
			for (const auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
				if (candidate->input.operation == operation && candidate->IsExecutable() && candidate->cost.feasible) {
					aggregate = candidate;
					break;
				}
			}
			REQUIRE(aggregate);
			const auto &input = aggregate->input;

			REQUIRE(input.inputs[0].local_rows == rows);
			work[enabled] = input.extra_cpu_work;
			con.Commit();
		}
		const auto expected = small && test.first >= STANDARD_VECTOR_SIZE
		                          ? STANDARD_VECTOR_SIZE + (test.samples - 1) * 128
		                          : 128 * test.samples;
		CHECK(work[1] - work[0] == Approx(expected));
	}
}

TEST_CASE("CBO grouped aggregate startup prices the first finalized output vector",
          "[cbo][cbo_plan_selection][cbo_grouped_state_work]") {
	enum class Layout : uint8_t { HASH, PERFECT_HASH, TOTAL_FIRST, TOTAL_LAST };
	const auto layout = GENERATE(Layout::HASH, Layout::PERFECT_HASH, Layout::TOTAL_FIRST, Layout::TOTAL_LAST);
	const bool perfect = layout == Layout::PERFECT_HASH;
	const bool total_first = layout == Layout::TOTAL_FIRST;
	const bool has_total = total_first || layout == Layout::TOTAL_LAST;
	const string grouping = total_first ? "GROUPING SETS ((), (k))" : (has_total ? "GROUPING SETS ((k), ())" : "k");
	CAPTURE(perfect, grouping);
	DuckDB db(nullptr);
	Connection con(db);
	const idx_t fixture_rows = 2 * STANDARD_VECTOR_SIZE;
	REQUIRE_NO_FAIL(con.Query("SET threads=1; SET perfect_ht_threshold=32; CREATE TABLE cs_group_startup AS "
	                          "SELECT i::INTEGER AS k FROM range(" +
	                          to_string(fixture_rows) + ") t(i)"));
	const string sql = "SELECT k, count(*), sum(k) FROM cs_group_startup GROUP BY " + grouping;
	auto prepared = con.Prepare(sql);
	REQUIRE_FALSE(prepared->HasError());
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery(sql);
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	while (planner.plan->type != LogicalOperatorType::LOGICAL_AGGREGATE_AND_GROUP_BY) {
		REQUIRE(planner.plan->children.size() == 1);
		auto aggregate = std::move(planner.plan->children[0]);
		planner.plan = std::move(aggregate);
	}
	Memo memo;
	auto root = memo.InsertLogicalPlan(std::move(planner.plan));
	SearchBudget budget(*con.context, 100000);
	NativeStatisticsProvider statistics(*con.context, memo, budget);
	PhysicalSearchSession provider(*con.context, memo, statistics);
	RequiredProperties required;
	required.columns = provider.GetOutputColumns(root, budget);
	SearchEngine engine(memo, statistics, budget, provider, false);
	auto result = engine.Optimize(root, required);
	REQUIRE(result.best);
	const auto operation = perfect ? CostOperation::PERFECT_HASH_AGGREGATE : CostOperation::HASH_AGGREGATE;
	shared_ptr<const CostContext> aggregate;
	for (const auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
		if (candidate->input.operation == operation && candidate->IsExecutable() && candidate->cost.feasible) {
			aggregate = candidate;
			break;
		}
	}
	REQUIRE(aggregate);
	const auto &input = aggregate->input;
	REQUIRE(input.aggregate_state_work);
	const auto output_rows = input.output.local_rows;
	REQUIRE(output_rows > STANDARD_VECTOR_SIZE);
	REQUIRE(input.aggregate_state_work->finalize_states == output_rows * 2);
	REQUIRE(input.aggregate_state_work->startup_finalize_states);
	const auto startup_rows = total_first ? 1 : STANDARD_VECTOR_SIZE;
	CHECK(*input.aggregate_state_work->startup_finalize_states == 2 * startup_rows);
	const auto remaining_finalize_work = (output_rows - double(startup_rows)) * 2;
	CHECK(aggregate->cost.total - aggregate->cost.startup == Approx(output_rows + remaining_finalize_work));
	auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
	auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *aggregate, provider, budget, *planner.binder);
	REQUIRE(tree->op);
	REQUIRE(tree->op->CostModel());
	CHECK(tree->op->Sources() == cbo::SourceBehavior::SINGLE);
	CHECK_FALSE(tree->op->PreservesOrder());
	auto sealed = NativePlanSelection::Seal(*con.context, {std::move(tree)});
	if (perfect) {
		REQUIRE_NO_FAIL(con.Query("SET perfect_ht_threshold=0"));
	}
	owner.physical_plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
	CHECK(owner.physical_plan->Root().type ==
	      (perfect ? PhysicalOperatorType::PERFECT_HASH_GROUP_BY : PhysicalOperatorType::HASH_GROUP_BY));
	owner.names = planner.names;
	owner.types = planner.types;
	owner.properties = planner.properties;
	con.Commit();
	auto returned = prepared->Execute();
	REQUIRE_NO_FAIL(*returned);
	REQUIRE(returned->Collection().Count() == fixture_rows + idx_t(has_total));
	CHECK(returned->Collection().GetValue(0, 0).IsNull() == total_first);
}

namespace {
struct TestPublicationCatalog {
	idx_t current = 1;
	idx_t bound = 0;
	idx_t executed = 0;
	idx_t revoked = 0;
	weak_ptr<idx_t> lease;
};

struct TestFusionState : public OperatorState {
	TestFusionState(ExecutionContext &context, optional_ptr<Expression> filter) : rows(STANDARD_VECTOR_SIZE) {
		if (filter) {
			executor = make_uniq<ExpressionExecutor>(context.client, *filter);
		}
	}
	unique_ptr<ExpressionExecutor> executor;
	SelectionVector rows;
};

class TestFusionOperator final : public PhysicalOperator {
public:
	TestFusionOperator(PhysicalPlan &plan, vector<LogicalType> types, unique_ptr<Expression> predicate_p,
	                   vector<column_t> columns_p, shared_ptr<TestPublicationCatalog> catalog_p,
	                   shared_ptr<idx_t> lease_p)
	    : PhysicalOperator(plan, PhysicalOperatorType::EXTENSION, std::move(types), 0),
	      predicate(std::move(predicate_p)), columns(std::move(columns_p)), catalog(std::move(catalog_p)),
	      lease(std::move(lease_p)) {
	}

	string GetName() const override {
		return predicate ? "TEST_FUSED_FILTER_PROJECT" : "TEST_PROJECT";
	}

	unique_ptr<OperatorState> GetOperatorState(ExecutionContext &context) const override {
		return make_uniq<TestFusionState>(context, predicate.get());
	}

	OperatorResultType Execute(ExecutionContext &, DataChunk &input, DataChunk &chunk, GlobalOperatorState &,
	                           OperatorState &state) const override {
		auto &local = state.Cast<TestFusionState>();
		const auto count = local.executor ? local.executor->SelectExpression(input, local.rows) : input.size();
		catalog->executed = *lease;
		if (count) {
			chunk.ReferenceColumns(input, columns);
			if (count != input.size()) {
				chunk.Slice(local.rows, count);
			}
		}
		return OperatorResultType::NEED_MORE_INPUT;
	}

private:
	unique_ptr<Expression> predicate;
	vector<column_t> columns;
	shared_ptr<TestPublicationCatalog> catalog;
	shared_ptr<idx_t> lease;
};

class TestFusionCost final : public cbo::LocalCostModel {
public:
	explicit TestFusionCost(double price_p, double reservation_p = 0) : price(price_p), reservation(reservation_p) {
	}
	cbo::LocalCost Estimate(const cbo::LocalCostInput &request) const override {
		cbo::LocalCost quote;
		quote.cpu_work = request.inputs.at(0).local_rows * price;
		quote.state_bytes = reservation;
		return quote;
	}

private:
	double price;
	double reservation;
};

cbo::PhysicalPublication SnapshotFusion(shared_ptr<TestPublicationCatalog> catalog, double first, double second,
                                        bool standalone = false) {
	cbo::PhysicalPublication rule;
	rule.Define<cbo::PublishedUnary>();
	rule.provider = "test";
	rule.name = standalone ? "project" : "filter_project";
	rule.family = PhysicalOperatorId(standalone ? 1101 : 1100);
	rule.generation = catalog->current;
	rule.abi = 1;
	rule.pattern = {LogicalProjection::TYPE};
	if (!standalone) {
		rule.pattern.push_back(LogicalFilter::TYPE);
	}
	rule.supports = [](const vector<reference<const LogicalOperator>> &operators) {
		if (operators.size() > 1) {
			const auto &filter = operators.at(1).get().Cast<LogicalFilter>();
			if (!filter.projection_map.empty() || filter.expressions.size() != 1 || filter.project_none) {
				return false;
			}
		}
		for (auto &expression : operators[0].get().expressions) {
			if (expression->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
				return false;
			}
		}
		return true;
	};
	for (idx_t id = 1; id <= catalog->current; id++) {
		const auto price = id == 1 ? first : (id == 2 ? second : 0.0);
		cbo::PublishedVersion entry;
		entry.version = id;
		entry.evidence = rule.generation * 100 + id;
		entry.abi = rule.abi;
		if (price >= 0) {
			entry.model = make_shared_ptr<TestFusionCost>(price);
		}
		entry.bind = [catalog, id](ClientContext &, LogicalOperator &op,
		                           vector<unique_ptr<LogicalOperator>> &covered) -> cbo::PublishedFactory {
			if (catalog->revoked == id) {
				return {};
			}
			auto lease = make_shared_ptr<idx_t>(id);
			catalog->lease = lease;
			catalog->bound = id;
			vector<column_t> columns;
			for (auto &expr : op.expressions) {
				columns.push_back(expr->Cast<BoundReferenceExpression>().Index());
			}
			shared_ptr<Expression> predicate;
			if (!covered.empty()) {
				predicate = shared_ptr<Expression>(std::move(covered.at(0)->expressions.at(0)));
			}
			return [types = op.types, columns, predicate, catalog,
			        lease](PhysicalPlanGenerator &generator,
			               const cbo::ExecutionMapping::Inputs &inputs) -> PhysicalOperator & {
				auto &result = generator.Make<TestFusionOperator>(types, predicate ? predicate->Copy() : nullptr,
				                                                  columns, catalog, lease);
				result.children.emplace_back(inputs.at(0));
				return result;
			};
		};
		rule.versions.push_back(std::move(entry));
	}
	return rule;
}
} // namespace

TEST_CASE("CBO published versions compete on the physical frontier and bind exactly once", "[cbo][cbo_publication]") {
	enum class Case : uint8_t {
		DISABLED,
		NO_QUOTE,
		EXPENSIVE,
		FIRST,
		SECOND,
		REVOKED,
		VOLATILE,
		MEMORY,
		STANDALONE,
		THIRD,
		NON_REPRESENTATIVE,
		MERGED_MEMBER
	};
	const auto scenario = GENERATE(Case::DISABLED, Case::NO_QUOTE, Case::EXPENSIVE, Case::FIRST, Case::SECOND,
	                               Case::REVOKED, Case::VOLATILE, Case::MEMORY, Case::STANDALONE, Case::THIRD,
	                               Case::NON_REPRESENTATIVE, Case::MERGED_MEMBER);
	CAPTURE(scenario);
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE published_input(k INTEGER,v INTEGER); INSERT INTO published_input VALUES "
	                          "(1,20),(NULL,40),(-1,70),(3,NULL),(6,90)"));
	const bool alternate_path = scenario == Case::NON_REPRESENTATIVE || scenario == Case::MERGED_MEMBER;
	const bool standalone = scenario == Case::STANDALONE;
	const string sql = standalone                   ? "SELECT v, k, v AS repeated FROM published_input"
	                   : scenario == Case::VOLATILE ? "SELECT random(), k FROM published_input WHERE k > 0"
	                                                : "SELECT v, k, v AS repeated FROM published_input WHERE k > 0";
	auto expected = con.Query(sql);
	REQUIRE_NO_FAIL(*expected);
	auto catalog = make_shared_ptr<TestPublicationCatalog>();
	const idx_t generation = scenario == Case::THIRD ? 3 : 2;
	catalog->current = generation;
	const idx_t winner = scenario == Case::THIRD ? 3
	                     : (scenario == Case::FIRST || standalone || alternate_path)
	                         ? 1
	                         : (scenario == Case::SECOND || scenario == Case::REVOKED ? 2 : 0);
	{
		auto prepared = con.Prepare(sql);
		REQUIRE_FALSE(prepared->HasError());
		con.BeginTransaction();
		auto &owner = *ClientData::Get(*con.context).prepared_statements.at(Identifier(prepared->GetName()));
		auto seal = [&]() {
			auto path_checks = make_shared_ptr<idx_t>(0);
			NativeRuleRegistry registry;
			RegisterNativeImplementationRules(registry);
			const auto expensive = scenario == Case::NO_QUOTE ? -1.0 : 1e9;
			if (scenario != Case::DISABLED) {
				auto snapshot =
				    SnapshotFusion(catalog, winner == 1 ? 0.01 : expensive,
				                   winner == 2 || scenario == Case::VOLATILE ? 0.01 : expensive, standalone);
				if (scenario == Case::MEMORY) {
					for (auto &entry : snapshot.versions) {
						entry.model = make_shared_ptr<TestFusionCost>(0.01, 1e12);
					}
				}
				if (alternate_path) {
					auto supports = snapshot.supports;
					snapshot.supports = [supports, path_checks](const vector<reference<const LogicalOperator>> &path) {
						++*path_checks;
						const auto &filter = path.at(1).get().Cast<LogicalFilter>();
						REQUIRE(supports(path));
						const bool alternate =
						    filter.expressions.at(0)->GetExpressionType() == ExpressionType::CONJUNCTION_OR;
						CHECK(alternate == (*path_checks % 2 == 0));
						return alternate;
					};
				}
				registry.RegisterPublication(std::move(snapshot));
			}
			registry.Freeze();
			Memo memo;
			shared_ptr<Binder> binder;
			auto root = BindSelectedQuery(con, memo, sql, binder);
			GroupExpressionId alternate;
			if (alternate_path) {
				auto group = memo.GetChildGroups(memo.GetRepresentativeExpressionId(root)).at(0);
				auto original = memo.GetRepresentativeExpressionId(group);
				auto filter = memo.CopyRepresentativePlan(group);
				REQUIRE(filter->type == LogicalFilter::TYPE);
				auto &layout = filter->Cast<LogicalFilter>().projection_map;
				for (idx_t i = 0; i < layout.size(); ++i) {
					REQUIRE(layout[i] == ProjectionIndex(i));
				}
				layout.clear();
				filter->ResolveOperatorTypes();
				auto &predicate = filter->expressions.at(0);
				predicate =
				    make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_OR, std::move(predicate),
				                                          make_uniq<BoundConstantExpression>(Value::BOOLEAN(false)));
				auto snapshot = NativeOperatorSnapshot::CaptureOperator(std::move(filter)).snapshot;
				const auto children = memo.GetChildGroups(original);
				if (scenario == Case::MERGED_MEMBER) {
					alternate = memo.InsertGroupExpression(std::move(snapshot), children).expression;
					auto other = memo.GetExpressionGroup(alternate);
					REQUIRE(other != group);
					memo.MergeGroups(group, other);
					REQUIRE(memo.GetExpressionGroup(alternate) != group);
				} else {
					alternate = memo.InsertEquivalentExpression(group, std::move(snapshot), children).expression;
				}
				REQUIRE(alternate != original);
				REQUIRE(memo.GetRepresentativeExpressionId(group) == original);
			}
			SearchBudget budget(*con.context, 100000);
			NativeStatisticsProvider statistics(*con.context, memo, budget);
			PhysicalSearchSession provider(*con.context, memo, statistics, registry);
			if (alternate.IsValid()) {
				auto expression = memo.GetRepresentativeExpressionId(root);
				CollectedTemplates cursor;
				bool done = false;
				for (idx_t i = 0; i < 256 && !done; i++) {
					SearchBudget::WorkScope scope(budget, 1, SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
					done = AppendTemplatesForTest(provider, expression, budget, cursor);
					REQUIRE(scope.IsSearchStopped() == !done);
				}
				REQUIRE(done);
				REQUIRE(*path_checks == 2);
				vector<idx_t> versions;
				for (auto &entry : cursor.expressions) {
					if (auto published = entry.physical.op->TryCast<cbo::PublishedOperator>()) {
						CHECK(published->path.at(1) == alternate);
						versions.push_back(published->version.version);
					}
				}
				CHECK(versions == vector<idx_t> {1, 2});
			}
			RequiredProperties required;
			required.columns = provider.GetOutputColumns(root, budget);
			SearchEngine engine(memo, statistics, budget, provider, false);
			SearchEnvironment environment;
			environment.resources.memory_limit_bytes = 1e9;
			auto paused = engine.OptimizeStages(root, required, {{SearchStageId(0), nullopt, 1}}, environment);
			REQUIRE(paused.outcome == SearchOutcome::STAGE_LIMIT_WITH_PLAN);
			catalog->current++;
			auto result = engine.Optimize(root, required, environment);
			REQUIRE(result.outcome == SearchOutcome::COMPLETED);
			REQUIRE(result.best);
			idx_t published = 0;
			for (auto &candidate : engine.GetOptimizationContext(result.best->context).cost_contexts) {
				if (candidate->input.operation == CostOperation::PROVIDER) {
					published++;
					REQUIRE(candidate->children.size() == 1);
					if (scenario == Case::MEMORY) {
						CHECK_FALSE(candidate->cost.feasible);
					} else {
						CHECK(candidate->cost.child_cost == candidate->children[0]->cost.total);
					}
					CHECK(candidate->children[0]->input.operation == CostOperation::SCAN);
				}
			}
			CHECK(published == (winner || scenario == Case::EXPENSIVE || scenario == Case::MEMORY ? generation : 0));
			auto tree = NativePlanSelection::ExtractPhysicalTree(memo, root, *result.best, provider, budget, *binder);
			REQUIRE(tree->op);
			if (winner) {
				REQUIRE(tree->op->TryCast<cbo::PublishedOperator>());
				if (alternate.IsValid()) {
					CHECK(tree->op->TryCast<cbo::PublishedOperator>()->path.at(1) == alternate);
				}
				CHECK(tree->op->TryCast<cbo::PublishedOperator>()->snapshot->generation == generation);
				CHECK(tree->op->TryCast<cbo::PublishedOperator>()->version.version == winner);
				CHECK(tree->children.at(0)->children.empty());
				const auto &descriptor = memo.GetPhysicalExpression(result.best->physical_expression);
				REQUIRE_THROWS_WITH(memo.InsertPhysicalExpression(descriptor, {root}),
				                    Catch::Contains("Invalid unary coverage input"));
				auto wrong_version = *result.best;
				for (const auto &choice : engine.GetOptimizationContext(result.best->context).cost_contexts) {
					if (choice->input.operation == CostOperation::PROVIDER &&
					    choice->physical_expression != result.best->physical_expression) {
						wrong_version.physical_expression = choice->physical_expression;
					}
				}
				REQUIRE(wrong_version.physical_expression != result.best->physical_expression);
				REQUIRE_THROWS_WITH(
				    NativePlanSelection::ExtractPhysicalTree(memo, root, wrong_version, provider, budget, *binder),
				    Catch::Contains("Changed physical publication or coverage"));
			} else {
				CHECK_FALSE(tree->op->TryCast<cbo::PublishedOperator>());
			}
			if (scenario == Case::REVOKED) {
				catalog->revoked = winner;
			}
			return NativePlanSelection::Seal(*con.context, {std::move(tree)});
		};
		if (scenario == Case::REVOKED) {
			REQUIRE_THROWS_WITH(seal(), Catch::Contains("publication version unavailable"));
			CHECK(catalog->bound == 0);
			con.Rollback();
			return;
		}
		auto sealed = seal();
		CHECK(catalog->bound == winner);
		catalog->current++;
		owner.physical_plan = CBOPlanTranslator::Translate(*con.context, std::move(sealed));
		owner.properties.always_require_rebind = false;
		CHECK(SelectedPhysicalCount(owner.physical_plan->Root(), PhysicalOperatorType::EXTENSION) ==
		      idx_t(winner != 0));
		con.Commit();
		for (idx_t iteration = 0; iteration < 2; iteration++) {
			auto result = prepared->Execute();
			REQUIRE_NO_FAIL(*result);
			CHECK(catalog->executed == winner);
			CHECK(catalog->lease.expired() == (winner == 0));
			REQUIRE(result->Collection().Count() == expected->Collection().Count());
			for (idx_t row = 0; row < expected->Collection().Count(); row++) {
				for (idx_t column = scenario == Case::VOLATILE ? 1 : 0; column < expected->ColumnCount(); column++) {
					CHECK(Value::NotDistinctFrom(result->Collection().GetValue(column, row),
					                             expected->Collection().GetValue(column, row)));
				}
			}
		}
	}
	CHECK(catalog->lease.expired());
}

TEST_CASE("CBO publication registry rejects incompatible or ambiguous snapshots", "[cbo][cbo_publication]") {
	auto catalog = make_shared_ptr<TestPublicationCatalog>();
	NativeRuleRegistry registry;
	RegisterNativeImplementationRules(registry);
	auto snapshot = SnapshotFusion(catalog, 1, 2);
	cbo::PhysicalPublication undefined;
	undefined.pattern = snapshot.pattern;
	REQUIRE_THROWS_WITH(registry.RegisterPublication(undefined), Catch::Contains("input contract"));
	auto incompatible = snapshot;
	incompatible.versions[0].abi++;
	REQUIRE_THROWS(registry.RegisterPublication(incompatible));
	auto duplicate = snapshot;
	duplicate.versions.push_back(snapshot.versions[0]);
	REQUIRE_THROWS(registry.RegisterPublication(duplicate));
	auto missing_evidence = snapshot;
	missing_evidence.versions[0].evidence = 0;
	REQUIRE_THROWS(registry.RegisterPublication(missing_evidence));
	auto missing_binding = snapshot;
	missing_binding.versions[0].bind = {};
	REQUIRE_THROWS(registry.RegisterPublication(missing_binding));
	registry.RegisterPublication(snapshot);
	REQUIRE_THROWS(registry.RegisterPublication(snapshot));
	registry.Freeze();
	catalog->current++;
	auto next = SnapshotFusion(catalog, 1, 2);
	REQUIRE_THROWS(registry.RegisterPublication(next));
	NativeRuleRegistry refreshed;
	refreshed.RegisterPublication(next);
	refreshed.Freeze();
	CHECK(registry.Implementations().back().publication->versions.size() == 1);
	CHECK(refreshed.Implementations().back().publication->versions.size() == 2);
}
