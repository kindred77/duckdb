#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"

#include "duckdb/function/partition_stats.hpp"
#include "duckdb/optimizer/partition_filter_statistics.hpp"
#include "duckdb/optimizer/partition_statistics_snapshot.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include "duckdb/planner/filter/table_filter_functions.hpp"
#include "duckdb/planner/operator/logical_get.hpp"

#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"

using namespace duckdb;

namespace {

struct FilterTestPartition : PartitionRowGroup {
	vector<BaseStatistics> statistics;
	vector<idx_t> requested;
	bool exact = true;
	bool available = true;
	bool pending_writes = false;

	unique_ptr<BaseStatistics> GetColumnStatistics(const StorageIndex &column) override {
		requested.push_back(column.GetPrimaryIndex());
		return available ? statistics[column.GetPrimaryIndex()].ToUnique() : nullptr;
	}
	bool MinMaxIsExact(const StorageIndex &) override {
		return exact;
	}
	bool HasPendingWrites() override {
		return pending_writes;
	}
};

unique_ptr<Expression> InputComparison(ExpressionType type, idx_t left, idx_t right) {
	return BoundComparisonExpression::Create(type, make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, left),
	                                         make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, right));
}

} // namespace

TEST_CASE("Partition column snapshots own ranges and preserve physical positions",
          "[optimizer][partition_statistics_snapshot]") {
	optional<vector<PartitionColumnStatistics>> result;
	{
		auto source = make_shared_ptr<FilterTestPartition>();
		source->statistics.push_back(BaseStatistics::FromConstant(Value::INTEGER(7)));
		source->exact = false;
		vector<PartitionStatistics> partitions(2);
		partitions[0].row_start = 900;
		partitions[0].count = 12;
		partitions[0].count_type = CountType::COUNT_APPROXIMATE;
		partitions[0].partition_row_group = source;
		partitions[1].row_start.SetInvalid();
		partitions[1].count = 4;
		partitions[1].count_type = CountType::COUNT_EXACT;
		idx_t steps = 0;
		result =
		    CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics>(partitions.data(), partitions.size()),
		                                     StorageIndex(0), LogicalType::INTEGER, 2, [&]() { steps++; });
		REQUIRE(result);
		REQUIRE(steps >= partitions.size());
		REQUIRE(source->requested == vector<idx_t> {0});
		NumericStats::SetMin(source->statistics[0], Value::INTEGER(-100));
	}
	REQUIRE(result->size() == 2);
	const auto &first = (*result)[0];
	REQUIRE(first.row_start.GetIndex() == 900);
	REQUIRE(first.count == 12);
	REQUIRE(first.count_type == CountType::COUNT_APPROXIMATE);
	REQUIRE_FALSE(first.min_max_exact);
	REQUIRE_FALSE(first.has_pending_writes);
	REQUIRE(first.statistics);
	REQUIRE(NumericStats::Min(*first.statistics) == Value::INTEGER(7));
	REQUIRE(NumericStats::Max(*first.statistics) == Value::INTEGER(7));
	const auto &unknown = (*result)[1];
	REQUIRE_FALSE(unknown.row_start.IsValid());
	REQUIRE(unknown.count == 4);
	REQUIRE(unknown.count_type == CountType::COUNT_EXACT);
	REQUIRE_FALSE(unknown.statistics);
	REQUIRE_FALSE(unknown.min_max_exact);
	REQUIRE(unknown.has_pending_writes);
}

TEST_CASE("Partition column snapshots reject excess work before accessing providers",
          "[optimizer][partition_statistics_snapshot]") {
	auto source = make_shared_ptr<FilterTestPartition>();
	source->statistics.push_back(BaseStatistics::FromConstant(Value::INTEGER(7)));
	vector<PartitionStatistics> partitions(2);
	for (auto &partition : partitions) {
		partition.count = 1;
		partition.count_type = CountType::COUNT_EXACT;
		partition.partition_row_group = source;
	}
	for (idx_t limit : {idx_t(0), idx_t(1)}) {
		auto result =
		    CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics>(partitions.data(), partitions.size()),
		                                     StorageIndex(0), LogicalType::INTEGER, limit);
		REQUIRE_FALSE(result);
		REQUIRE(source->requested.empty());
	}
	auto empty = CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics>(partitions.data(), 0),
	                                              StorageIndex(0), LogicalType::INTEGER, 0);
	REQUIRE(empty);
	REQUIRE(empty->empty());
}

TEST_CASE("Partition column snapshots preserve unknown metadata and cancellation",
          "[optimizer][partition_statistics_snapshot]") {
	auto source = make_shared_ptr<FilterTestPartition>();
	source->statistics.push_back(BaseStatistics::FromConstant(Value("wrong type")));
	vector<PartitionStatistics> partitions(2);
	for (auto &partition : partitions) {
		partition.count = 1;
		partition.count_type = CountType::COUNT_EXACT;
		partition.partition_row_group = source;
	}
	auto inputs = array_ptr<const PartitionStatistics>(partitions.data(), partitions.size());
	auto wrong = CapturePartitionColumnStatistics(inputs, StorageIndex(0), LogicalType::INTEGER, 2);
	REQUIRE(wrong);
	REQUIRE_FALSE((*wrong)[0].statistics);
	REQUIRE_FALSE((*wrong)[0].min_max_exact);
	source->available = false;
	auto missing = CapturePartitionColumnStatistics(inputs, StorageIndex(0), LogicalType::INTEGER, 2);
	REQUIRE(missing);
	REQUIRE_FALSE((*missing)[1].statistics);
	idx_t steps = 0;
	source->requested.clear();
	REQUIRE_THROWS_MATCHES(
	    CapturePartitionColumnStatistics(inputs, StorageIndex(0), LogicalType::INTEGER, 2,
	                                     [&]() {
		                                     if (++steps == 2) {
			                                     throw InterruptException();
		                                     }
	                                     }),
	    std::exception,
	    ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains(InterruptException::INTERRUPT_MESSAGE)));
	REQUIRE(source->requested.size() <= 1);
}

TEST_CASE("Partition column snapshots retain write and exactness qualifiers independently",
          "[optimizer][partition_statistics_snapshot]") {
	auto source = make_shared_ptr<FilterTestPartition>();
	source->statistics.push_back(BaseStatistics::FromConstant(Value::INTEGER(7)));
	source->pending_writes = true;
	PartitionStatistics partition;
	partition.row_start = 0;
	partition.count = 1;
	partition.count_type = CountType::COUNT_EXACT;
	partition.partition_row_group = source;
	auto result = CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics>(partition), StorageIndex(0),
	                                               LogicalType::INTEGER, 1);
	REQUIRE(result);
	REQUIRE((*result)[0].statistics);
	REQUIRE((*result)[0].min_max_exact);
	REQUIRE((*result)[0].has_pending_writes);
}

TEST_CASE("Partition column snapshots retain native row positions after providers are destroyed",
          "[optimizer][partition_statistics_snapshot]") {
	optional<vector<PartitionColumnStatistics>> captured;
	{
		DuckDB db;
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE snapshot_source AS SELECT (i//5)::BIGINT k FROM range(300000) r(i)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k FROM snapshot_source");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &root = planner.plan;
		while (root->type != LogicalOperatorType::LOGICAL_GET) {
			REQUIRE(root->children.size() == 1);
			auto child = std::move(root->children[0]);
			root = std::move(child);
		}
		auto &get = root->Cast<LogicalGet>();
		REQUIRE(get.function.get_partition_stats);
		GetPartitionStatsInput input(get.function, get.bind_data.get());
		auto partitions = get.function.get_partition_stats(*con.context, input);
		REQUIRE(partitions.size() == 3);
		StorageIndex storage;
		REQUIRE(get.TryGetStorageIndex(ColumnIndex(0), storage));
		captured =
		    CapturePartitionColumnStatistics(array_ptr<const PartitionStatistics>(partitions.data(), partitions.size()),
		                                     storage, LogicalType::BIGINT, 3);
		REQUIRE(captured);
		con.Rollback();
	}
	REQUIRE(captured->size() == 3);
	REQUIRE((*captured)[0].row_start.GetIndex() == 0);
	REQUIRE((*captured)[1].row_start.GetIndex() == 122880);
	REQUIRE((*captured)[2].row_start.GetIndex() == 245760);
	REQUIRE((*captured)[0].count + (*captured)[1].count + (*captured)[2].count == 300000);
	REQUIRE((*captured)[0].statistics);
	REQUIRE((*captured)[2].statistics);
	REQUIRE(NumericStats::Min(*(*captured)[0].statistics) == Value::BIGINT(0));
	REQUIRE(NumericStats::Max(*(*captured)[0].statistics) == Value::BIGINT(24575));
	REQUIRE(NumericStats::Min(*(*captured)[2].statistics) == Value::BIGINT(49152));
	REQUIRE(NumericStats::Max(*(*captured)[2].statistics) == Value::BIGINT(59999));
}

TEST_CASE("Partition filter statistics bind used projected inputs", "[optimizer][partition_filter_statistics]") {
	DuckDB db;
	Connection con(db);
	TableFunction function("partition_filter_test", {}, nullptr);
	LogicalGet get(TableIndex(42), BoundTableFunction(function), nullptr,
	               {LogicalType::INTEGER, LogicalType::INTEGER, LogicalType::VARCHAR}, {"a", "b", "unused"});
	get.SetColumnIds({ColumnIndex(1), ColumnIndex(0), ColumnIndex(2)});
	FilterTestPartition partition;
	partition.statistics.push_back(BaseStatistics::FromConstant(Value::INTEGER(3)));
	partition.statistics.push_back(BaseStatistics::FromConstant(Value::INTEGER(1)));
	partition.statistics.push_back(BaseStatistics::FromConstant(Value("unused")));
	vector<ProjectionIndex> columns {ProjectionIndex(0), ProjectionIndex(1), ProjectionIndex(2)};
	auto predicate = InputComparison(ExpressionType::COMPARE_LESSTHAN, 0, 1);
	PartitionFilterStatistics binding(*predicate, get,
	                                  array_ptr<const ProjectionIndex>(columns.data(), columns.size()));
	using Policy = PartitionFilterStatistics::MinMaxPolicy;
	REQUIRE(binding.CheckRows(*con.context, partition, Policy::REQUIRE_EXACT) ==
	        FilterPropagateResult::FILTER_ALWAYS_TRUE);
	REQUIRE(partition.requested == vector<idx_t> {1, 0});

	partition.exact = false;
	partition.requested.clear();
	REQUIRE(binding.CheckRows(*con.context, partition, Policy::REQUIRE_EXACT) ==
	        FilterPropagateResult::NO_PRUNING_POSSIBLE);
	REQUIRE(partition.requested.empty());
	REQUIRE(binding.CheckRows(*con.context, partition, Policy::ALLOW_BOUNDS) ==
	        FilterPropagateResult::FILTER_ALWAYS_TRUE);
	REQUIRE(partition.requested == vector<idx_t> {1, 0});
	partition.available = false;
	REQUIRE(binding.CheckRows(*con.context, partition, Policy::ALLOW_BOUNDS) ==
	        FilterPropagateResult::NO_PRUNING_POSSIBLE);

	partition.available = true;
	auto reverse = InputComparison(ExpressionType::COMPARE_LESSTHAN, 1, 0);
	PartitionFilterStatistics reversed(*reverse, get, array_ptr<const ProjectionIndex>(columns.data(), columns.size()));
	REQUIRE(reversed.CheckRows(*con.context, partition, Policy::ALLOW_BOUNDS) ==
	        FilterPropagateResult::FILTER_ALWAYS_FALSE);
	columns[1] = columns[0];
	auto not_equal = InputComparison(ExpressionType::COMPARE_NOTEQUAL, 0, 1);
	PartitionFilterStatistics repeated(*not_equal, get,
	                                   array_ptr<const ProjectionIndex>(columns.data(), columns.size()));
	partition.requested.clear();
	REQUIRE(repeated.CheckRows(*con.context, partition, Policy::ALLOW_BOUNDS) ==
	        FilterPropagateResult::FILTER_ALWAYS_FALSE);
	REQUIRE(partition.requested == vector<idx_t> {1, 1});

	// A unary predicate uses the same binding and one statistics request.
	auto unary = BoundComparisonExpression::Create(ExpressionType::COMPARE_GREATERTHAN,
	                                               make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0ULL),
	                                               make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
	vector<ProjectionIndex> one_column {ProjectionIndex(0)};
	PartitionFilterStatistics one(*unary, get, array_ptr<const ProjectionIndex>(one_column.data(), one_column.size()));
	partition.requested.clear();
	REQUIRE(one.CheckRows(*con.context, partition, Policy::ALLOW_BOUNDS) == FilterPropagateResult::FILTER_ALWAYS_TRUE);
	REQUIRE(partition.requested == vector<idx_t> {1});
}

TEST_CASE("Optional filter statistics separate pruning evidence from row truth",
          "[optimizer][partition_filter_statistics]") {
	DuckDB db;
	Connection con(db);
	auto stats = BaseStatistics::FromConstant(Value::INTEGER(3));
	auto predicate = BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHAN,
	                                                   make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0ULL),
	                                                   make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
	auto hint = CreateOptionalFilterExpression(predicate->Copy(), LogicalType::INTEGER);
	REQUIRE(ExpressionFilter::CheckExpressionStatistics(*hint, stats) == FilterPropagateResult::FILTER_ALWAYS_FALSE);
	REQUIRE(ExpressionFilter::CheckRowStatistics(*con.context, *hint, stats) ==
	        FilterPropagateResult::FILTER_ALWAYS_TRUE);
	auto adaptive = CreateSelectivityOptionalFilterExpression(std::move(predicate), LogicalType::INTEGER, 0.9f, 6);
	REQUIRE(ExpressionFilter::CheckRowStatistics(*con.context, *adaptive, stats) ==
	        FilterPropagateResult::NO_PRUNING_POSSIBLE);
}

TEST_CASE("Optional filter recognition does not depend on binder identity",
          "[optimizer][partition_filter_statistics]") {
	for (bool adaptive : {false, true}) {
		INFO(adaptive);
		auto predicate =
		    ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN, Value::INTEGER(42));
		auto expression =
		    adaptive ? CreateSelectivityOptionalFilterExpression(predicate->expr->Copy(), LogicalType::INTEGER, 0.5f, 6)
		             : CreateOptionalFilterExpression(predicate->expr->Copy(), LogicalType::INTEGER);
		auto &function = expression->Cast<BoundFunctionExpression>();
		// The protected name and bind data identify the bound hint, independently of a module-local binder address.
		function.FunctionMutable().SetBindCallback(nullptr);
		REQUIRE(ExpressionFilter::IsRootOptionalExpression(*expression));
		REQUIRE(ExpressionFilter::IsPruningOnlyExpression(*expression) == !adaptive);
		auto child = ExpressionFilter::GetOptionalFilterChild(*expression);
		REQUIRE(child);
		REQUIRE(child->Equals(*predicate->expr));

		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0ULL));
		auto without_data = make_uniq<BoundFunctionExpression>(function.Function(), std::move(arguments), nullptr);
		REQUIRE_FALSE(ExpressionFilter::IsRootOptionalExpression(*without_data));
		REQUIRE_FALSE(ExpressionFilter::IsPruningOnlyExpression(*without_data));
		REQUIRE_FALSE(ExpressionFilter::GetOptionalFilterChild(*without_data));
	}
	auto empty_hint = CreateOptionalFilterExpression(nullptr, LogicalType::INTEGER);
	REQUIRE(ExpressionFilter::IsPruningOnlyExpression(*empty_hint));
	REQUIRE_FALSE(ExpressionFilter::GetOptionalFilterChild(*empty_hint));
}

TEST_CASE("Partition filter statistics validate value types independently of collation",
          "[optimizer][partition_filter_statistics]") {
	DuckDB db;
	Connection con(db);
	TableFunction function("partition_filter_test", {}, nullptr);
	LogicalGet get(TableIndex(42), BoundTableFunction(function), nullptr, {LogicalType::VARCHAR}, {"s"});
	get.SetColumnIds({ColumnIndex(0)});
	vector<ProjectionIndex> columns {ProjectionIndex(0)};
	auto predicate = ExpressionFilter::CreateNullCheckExpression(
	    make_uniq<BoundReferenceExpression>(LogicalType::VARCHAR_COLLATION("nocase"), 0ULL),
	    ExpressionType::OPERATOR_IS_NOT_NULL);
	PartitionFilterStatistics binding(*predicate, get,
	                                  array_ptr<const ProjectionIndex>(columns.data(), columns.size()));
	FilterTestPartition partition;
	partition.statistics.push_back(BaseStatistics::FromConstant(Value("A")));
	REQUIRE(binding.CheckRows(*con.context, partition, PartitionFilterStatistics::MinMaxPolicy::ALLOW_BOUNDS) ==
	        FilterPropagateResult::FILTER_ALWAYS_TRUE);
	// A provider returning statistics for a different value type cannot prove row truth.
	partition.statistics[0] = BaseStatistics::FromConstant(Value::INTEGER(1));
	REQUIRE(binding.CheckRows(*con.context, partition, PartitionFilterStatistics::MinMaxPolicy::ALLOW_BOUNDS) ==
	        FilterPropagateResult::NO_PRUNING_POSSIBLE);
#ifndef DUCKDB_CRASH_ON_ASSERT
	auto wrong_type = ExpressionFilter::CreateNullCheckExpression(
	    make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0ULL), ExpressionType::OPERATOR_IS_NOT_NULL);
	REQUIRE_THROWS_MATCHES(
	    PartitionFilterStatistics(*wrong_type, get, array_ptr<const ProjectionIndex>(columns.data(), columns.size())),
	    std::exception, ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("input type")));
#endif
}

TEST_CASE("Complete scan filter traversal includes mapped hints", "[optimizer][partition_filter_statistics]") {
	TableFilterSet filters;
	filters.PushMultiColumnFilter(
	    ExpressionFilter::CreateOptionalFilter(InputComparison(ExpressionType::COMPARE_LESSTHAN, 0, 1),
	                                           vector<ProjectionIndex> {ProjectionIndex(2), ProjectionIndex(0)}));
	REQUIRE(filters.HasFilters());
	REQUIRE(filters.ColumnFilterCount() == 0);
	idx_t column_entries = 0;
	for (const auto &entry : filters.ColumnFilters()) {
		(void)entry;
		column_entries++;
	}
	REQUIRE(column_entries == 0);
	idx_t all_entries = 0;
	filters.VisitFilters([&](const TableFilter &, array_ptr<const ProjectionIndex> inputs) {
		all_entries++;
		REQUIRE(inputs.size() == 2);
		REQUIRE(inputs[0] == ProjectionIndex(2));
		REQUIRE(inputs[1] == ProjectionIndex(0));
	});
	REQUIRE(all_entries == 1);
	const auto &constant_filters = filters;
	REQUIRE_FALSE(constant_filters.ColumnFilters().begin() != constant_filters.ColumnFilters().end());
	auto copy = filters.Copy();
	REQUIRE(copy->Equals(filters));
	filters.ClearFilters();
	REQUIRE_FALSE(filters.HasFilters());
	REQUIRE(copy->HasFilters());
#ifndef DUCKDB_CRASH_ON_ASSERT
	// This prerequisite still admits mapped pruning hints only.
	REQUIRE_THROWS_MATCHES(filters.PushMultiColumnFilter(make_uniq<ExpressionFilter>(
	                           InputComparison(ExpressionType::COMPARE_LESSTHAN, 0, 1),
	                           vector<ProjectionIndex> {ProjectionIndex(0), ProjectionIndex(1)})),
	                       std::exception, ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("optional")));
#endif
}

TEST_CASE("GET statistics do not use optional pruning evidence as row truth",
          "[optimizer][partition_filter_statistics]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE hint_input(a INTEGER)"));
	REQUIRE_NO_FAIL(con.Query("INSERT INTO hint_input VALUES (1), (2), (3)"));
	con.BeginTransaction();
	for (const string kind :
	     {"pruning_false", "adaptive_false", "pruning_true", "required_false", "mixed", "redundant_required"}) {
		INFO(kind);
		Parser parser(*con.context);
		parser.ParseQuery("SELECT a FROM hint_input");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		while (planner.plan->type != LogicalOperatorType::LOGICAL_GET) {
			REQUIRE(planner.plan->children.size() == 1);
			auto child = std::move(planner.plan->children[0]);
			planner.plan = std::move(child);
		}
		auto &get = planner.plan->Cast<LogicalGet>();
		REQUIRE(get.GetColumnIds().size() == 1);
		auto stats =
		    StatisticsPropagator::GetColumnStatistics(*con.context, get, get.GetColumnIndex(ProjectionIndex(0)));
		REQUIRE(stats);
		REQUIRE(NumericStats::Min(*stats) == Value::INTEGER(1));
		REQUIRE(NumericStats::Max(*stats) == Value::INTEGER(3));
		auto predicate = BoundComparisonExpression::Create(
		    kind == "pruning_true" ? ExpressionType::COMPARE_GREATERTHANOREQUALTO : ExpressionType::COMPARE_LESSTHAN,
		    make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0ULL),
		    make_uniq<BoundConstantExpression>(Value::INTEGER(0)));
		if (kind == "adaptive_false") {
			predicate = CreateSelectivityOptionalFilterExpression(std::move(predicate), LogicalType::INTEGER, 0.9f, 6);
		} else if (kind != "required_false") {
			predicate = CreateOptionalFilterExpression(std::move(predicate), LogicalType::INTEGER);
		}
		auto original = predicate->Copy();
		if (kind == "mixed" || kind == "redundant_required") {
			auto conjunction = make_uniq<BoundConjunctionExpression>(ExpressionType::CONJUNCTION_AND);
			conjunction->GetChildrenMutable().push_back(std::move(predicate));
			conjunction->GetChildrenMutable().push_back(BoundComparisonExpression::Create(
			    kind == "mixed" ? ExpressionType::COMPARE_LESSTHAN : ExpressionType::COMPARE_GREATERTHANOREQUALTO,
			    make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0ULL),
			    make_uniq<BoundConstantExpression>(Value::INTEGER(kind == "mixed" ? 3 : 0))));
			predicate = std::move(conjunction);
			if (kind == "mixed") {
				original = predicate->Copy();
			}
		}
		get.table_filters.PushFilter(ProjectionIndex(0), make_uniq<ExpressionFilter>(std::move(predicate)));
		Optimizer optimizer(*planner.binder, *con.context);
		StatisticsPropagator propagator(optimizer, planner.plan);
		propagator.PropagateStatistics(planner.plan);
		if (kind == "required_false") {
			REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_EMPTY_RESULT);
			continue;
		}
		REQUIRE(planner.plan->type == LogicalOperatorType::LOGICAL_GET);
		const auto &filters = planner.plan->Cast<LogicalGet>().table_filters;
		REQUIRE(filters.HasFilters() == (kind != "pruning_true"));
		if (filters.HasFilters()) {
			const auto &retained = filters.GetFilterByColumnIndex(ProjectionIndex(0)).Cast<ExpressionFilter>();
			REQUIRE(retained.expr->Equals(*original));
		}
	}
	con.Rollback();
}
