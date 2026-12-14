#include "catch.hpp"
#include "test_helpers.hpp"
#include "test_exception_matcher.hpp"

#include "duckdb/catalog/catalog_entry/duck_table_entry.hpp"
#include "duckdb/optimizer/partition_statistics_snapshot.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/storage/data_table.hpp"
#include "duckdb/storage/statistics/numeric_stats.hpp"
#include "duckdb/transaction/local_storage.hpp"

using namespace duckdb;

namespace {

LogicalGet &BoundedPartitionGet(LogicalOperator &op) {
	if (op.type == LogicalOperatorType::LOGICAL_GET) {
		return op.Cast<LogicalGet>();
	}
	REQUIRE(op.children.size() == 1);
	return BoundedPartitionGet(*op.children[0]);
}

optional<vector<PartitionStatistics>> UnknownBoundedPartitions(ClientContext &, GetPartitionStatsInput &, idx_t,
                                                               const std::function<void()> &) {
	return nullopt;
}

optional<vector<PartitionStatistics>> ExcessBoundedPartitions(ClientContext &, GetPartitionStatsInput &, idx_t limit,
                                                              const std::function<void()> &) {
	return vector<PartitionStatistics>(limit + 1);
}

vector<PartitionStatistics> ForbiddenLegacyPartitions(ClientContext &, GetPartitionStatsInput &) {
	throw InternalException("Unexpected legacy partition enumeration");
}

} // namespace

TEST_CASE("Bounded partition metadata capability survives binding", "[optimizer][bounded_partition_statistics]") {
	TableFunction function("bounded_metadata", {}, nullptr);
	function.get_partition_stats_bounded = UnknownBoundedPartitions;
	BoundTableFunction bound(function);
	REQUIRE(bound.get_partition_stats_bounded == UnknownBoundedPartitions);
}

TEST_CASE("Bounded partition metadata capability participates in source identity",
          "[optimizer][bounded_partition_statistics]") {
	TableFunction function("bounded_metadata", {}, nullptr);
	BoundTableFunction bound(function);
	auto different = bound;
	REQUIRE(different == bound);
	different.get_partition_stats_bounded = UnknownBoundedPartitions;
	REQUIRE_FALSE(different == bound);
}

TEST_CASE("Bounded native partition metadata retains complete owned ranges",
          "[optimizer][bounded_partition_statistics]") {
	optional<vector<PartitionColumnStatistics>> captured;
	{
		DuckDB db;
		Connection con(db);
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE bounded_source AS SELECT i AS unused, (i//5)::BIGINT k "
		                          "FROM range(300000) r(i)"));
		con.BeginTransaction();
		Parser parser(*con.context);
		parser.ParseQuery("SELECT k FROM bounded_source");
		Planner planner(*con.context);
		planner.CreatePlan(std::move(parser.statements[0]));
		auto &get = BoundedPartitionGet(*planner.plan);
		REQUIRE(get.function.get_partition_stats_bounded);
		GetPartitionStatsInput input(get.function, get.bind_data.get());
		idx_t steps = 0;
		auto declined = get.function.get_partition_stats_bounded(*con.context, input, 2, [&]() { steps++; });
		REQUIRE_FALSE(declined);
		REQUIRE(steps <= 1);
		captured = CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 3);
		REQUIRE(captured);
		con.Rollback();
	}
	REQUIRE(captured->size() == 3);
	REQUIRE((*captured)[0].row_start.GetIndex() == 0);
	REQUIRE((*captured)[1].row_start.GetIndex() == 122880);
	REQUIRE((*captured)[2].row_start.GetIndex() == 245760);
	REQUIRE((*captured)[0].statistics);
	REQUIRE((*captured)[2].statistics);
	REQUIRE(NumericStats::Min(*(*captured)[0].statistics) == Value::BIGINT(0));
	REQUIRE(NumericStats::Max(*(*captured)[2].statistics) == Value::BIGINT(59999));
}

TEST_CASE("Bounded native partition metadata shares one limit with local appends",
          "[optimizer][bounded_partition_statistics]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE bounded_source AS SELECT (i//5)::BIGINT k FROM range(300000) r(i)"));
	con.BeginTransaction();
	REQUIRE_NO_FAIL(con.Query("INSERT INTO bounded_source SELECT 60000+i FROM range(17) r(i)"));
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM bounded_source");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &get = BoundedPartitionGet(*planner.plan);
	REQUIRE(get.function.get_partition_stats_bounded);
	auto &table = get.GetTable()->Cast<DuckTableEntry>().GetStorage();
	auto storage = LocalStorage::Get(*con.context, table.GetAttached()).GetStorage(table);
	REQUIRE(storage);
	GetPartitionStatsInput input(get.function, get.bind_data.get());
	idx_t steps = 0;
	REQUIRE_FALSE(get.function.get_partition_stats_bounded(*con.context, input, 3, [&]() { steps++; }));
	CHECK(steps == 0);
	REQUIRE_THROWS_MATCHES(
	    get.function.get_partition_stats_bounded(*con.context, input, 4,
	                                             [&]() {
		                                             if (++steps == 2) {
			                                             throw InterruptException();
		                                             }
	                                             }),
	    std::exception,
	    ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains(InterruptException::INTERRUPT_MESSAGE)));
	REQUIRE(storage->flush_lock.TryGetExclusiveLock());
	auto descriptions = get.function.get_partition_stats_bounded(*con.context, input, 4, {});
	REQUIRE(descriptions);
	REQUIRE(descriptions->size() == 4);
	auto local_accessor = descriptions->back().partition_row_group;
	REQUIRE(local_accessor);
	descriptions.reset();
	REQUIRE_FALSE(storage->flush_lock.TryGetExclusiveLock());
	auto stats = local_accessor->GetColumnStatistics(StorageIndex(0));
	REQUIRE(stats);
	CHECK(NumericStats::Min(*stats) == Value::BIGINT(60000));
	local_accessor.reset();
	REQUIRE(storage->flush_lock.TryGetExclusiveLock());
	REQUIRE_FALSE(CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 3));
	auto captured = CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 4);
	REQUIRE(captured);
	REQUIRE(captured->size() == 4);
	idx_t count = 0;
	for (const auto &partition : *captured) {
		count += partition.count;
	}
	REQUIRE(count == 300017);
	const auto &local = captured->back();
	REQUIRE(local.count == 17);
	REQUIRE(local.statistics);
	REQUIRE(NumericStats::Min(*local.statistics) == Value::BIGINT(60000));
	REQUIRE(NumericStats::Max(*local.statistics) == Value::BIGINT(60016));
	REQUIRE_NO_FAIL(con.Query("ALTER TABLE bounded_source ADD COLUMN extra INTEGER DEFAULT 0"));
	con.Rollback();
	REQUIRE(NumericStats::Min(*local.statistics) == Value::BIGINT(60000));
}

TEST_CASE("Bounded native partition metadata handles zero limits and empty sources",
          "[optimizer][bounded_partition_statistics]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE bounded_source(k BIGINT)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM bounded_source");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &get = BoundedPartitionGet(*planner.plan);
	REQUIRE(get.function.get_partition_stats_bounded);
	auto empty = CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 0);
	REQUIRE(empty);
	REQUIRE(empty->empty());
	REQUIRE_NO_FAIL(con.Query("INSERT INTO bounded_source VALUES (42)"));
	REQUIRE_FALSE(CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 0));
	con.Rollback();
}

TEST_CASE("Bounded native partition metadata propagates cancellation and permits retry",
          "[optimizer][bounded_partition_statistics]") {
	DuckDB db;
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE bounded_source AS SELECT i::BIGINT k FROM range(300000) r(i)"));
	con.BeginTransaction();
	Parser parser(*con.context);
	parser.ParseQuery("SELECT k FROM bounded_source");
	Planner planner(*con.context);
	planner.CreatePlan(std::move(parser.statements[0]));
	auto &get = BoundedPartitionGet(*planner.plan);
	REQUIRE(get.function.get_partition_stats_bounded);
	GetPartitionStatsInput input(get.function, get.bind_data.get());
	idx_t steps = 0;
	REQUIRE_THROWS_MATCHES(
	    get.function.get_partition_stats_bounded(*con.context, input, 3,
	                                             [&]() {
		                                             if (++steps == 2) {
			                                             throw InterruptException();
		                                             }
	                                             }),
	    std::exception,
	    ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains(InterruptException::INTERRUPT_MESSAGE)));
	REQUIRE(get.function.get_partition_stats_bounded(*con.context, input, 3, {}));
	con.Rollback();
}

TEST_CASE("Bounded source estimates never fall back to legacy metadata enumeration",
          "[optimizer][bounded_partition_statistics]") {
	DuckDB db;
	Connection con(db);
	TableFunction function("bounded_metadata", {}, nullptr);
	function.get_partition_stats = ForbiddenLegacyPartitions;
	LogicalGet get(TableIndex(42), BoundTableFunction(function), nullptr, {LogicalType::BIGINT}, {"k"});
	get.SetColumnIds({ColumnIndex(0)});
	REQUIRE_FALSE(CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 1));
	get.function.get_partition_stats_bounded = UnknownBoundedPartitions;
	REQUIRE_FALSE(CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 1));
#ifndef DUCKDB_CRASH_ON_ASSERT
	get.function.get_partition_stats_bounded = ExcessBoundedPartitions;
	REQUIRE_THROWS_MATCHES(CaptureSourcePartitionColumnStatistics(*con.context, get, ProjectionIndex(0), 1),
	                       std::exception,
	                       ExceptionMatches(ExceptionType::INTERNAL, Catch::Contains("partition limit")));
#endif
}
