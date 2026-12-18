#include "catch.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "test_helpers.hpp"
#include <chrono>
#include <cstdio>

using namespace duckdb;
using namespace duckdb::selfevol;

TEST_CASE("Self evolution physical filter observation", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	auto &context = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE observed AS SELECT (hash(i*6+1)%2)::INT a,(hash(i*6+2)%2)::INT b,(hash(i*6+3)%2)::INT "
	              "c,(hash(i*6+4)%2)::INT d,(hash(i*6+5)%2)::INT e,(hash(i*6+6)%2)::INT f FROM range(2000000) t(i)"));
	const string from = " FROM observed WHERE a<b AND c>=d AND e=f";
	auto run = [&](Connection &connection) {
		auto result = connection.Query("SELECT count(*)" + from);
		REQUIRE_FALSE(result->HasError());
		auto chunk = result->Fetch();
		REQUIRE(chunk);
		return chunk->data[0].Values<int64_t>()[0].GetValue();
	};
	auto expected = run(con);
	REQUIRE(expected > 0);
	REQUIRE(FilterObservation::Take(context).profile.Entries().empty());
	FilterObservation::Enable(context);
	FilterObservation::Enable(context);
	REQUIRE(run(peer) == expected);
	REQUIRE(FilterObservation::Take(context).profile.Entries().empty());
	REQUIRE(run(con) == expected);
	REQUIRE(run(con) == expected);
	DuckDB separate(nullptr);
	Connection isolated(separate);
	REQUIRE(FilterObservation::Take(*isolated.context).profile.Entries().empty());
	auto window = FilterObservation::Take(*peer.context);
	REQUIRE(window.profile.Entries().size() == 1);
	auto &entry = window.profile.Entries()[0];
	REQUIRE(entry.version == 0);
	auto &work = entry.work;
	REQUIRE(work.executions == 2);
	REQUIRE(work.rows == 4000000);
	REQUIRE(work.hits == 2 * idx_t(expected));
	REQUIRE(work.blocks > 0);
	REQUIRE(work.eligible_blocks == work.blocks);
	REQUIRE(work.eligible_rows == work.rows);
	REQUIRE(work.eligible_ns > 0);
	REQUIRE(FilterObservation::Take(context).profile.Entries().empty());
	auto print = [](const char *label, const FilterWork &w) {
		std::printf("M51_FILTER,%s,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n", label,
		            static_cast<unsigned long long>(w.executions), static_cast<unsigned long long>(w.rows),
		            static_cast<unsigned long long>(w.hits), static_cast<unsigned long long>(w.blocks),
		            static_cast<unsigned long long>(w.eligible_blocks),
		            static_cast<unsigned long long>(w.eligible_rows), static_cast<unsigned long long>(w.eligible_ns));
		std::fflush(stdout);
	};
	print("serial", work);
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE(run(con) == expected);
	auto parallel = FilterObservation::Take(context);
	REQUIRE(parallel.profile.Entries().size() == 1);
	auto &other = parallel.profile.Entries()[0];
	REQUIRE(entry.graph.Matches(other.graph));
	REQUIRE(other.work.executions == 1);
	REQUIRE(other.work.rows == 2000000);
	REQUIRE(other.work.hits == idx_t(expected));
	print("parallel", other.work);
	// Fail after the aggregate consumed its input, including finalized workers.
	auto failed = con.Query("SELECT CASE WHEN count(*)>0 THEN error('abort observation') ELSE 0 END" + from);
	REQUIRE(failed->HasError());
	REQUIRE(failed->GetError().find("abort observation") != string::npos);
	REQUIRE(FilterObservation::Take(context).profile.Entries().empty());
	REQUIRE_NO_FAIL(con.Query("SELECT count(*) FROM observed WHERE a<b"));
	auto unsupported = FilterObservation::Take(context);
	REQUIRE(unsupported.profile.Entries().empty());
	REQUIRE(unsupported.unsupported_rows == 2000000);
	REQUIRE(unsupported.unsupported_blocks > 0);
	REQUIRE_NO_FAIL(con.Query("SELECT count(*) FROM observed WHERE a=0 AND b=1"));
	auto pushed = FilterObservation::Take(context);
	REQUIRE(pushed.profile.Entries().empty());
	REQUIRE(pushed.unsupported_blocks == 0);
	REQUIRE_NO_FAIL(con.Query("PREPARE observe_stmt AS SELECT count(*)" + from));
	REQUIRE_NO_FAIL(con.Query("EXECUTE observe_stmt"));
	REQUIRE_NO_FAIL(con.Query("EXECUTE observe_stmt"));
	auto prepared = FilterObservation::Take(context);
	REQUIRE(prepared.profile.Entries().size() == 1);
	REQUIRE(prepared.profile.Entries()[0].work.executions == 2);
	REQUIRE(prepared.profile.Entries()[0].work.rows == 4000000);
	REQUIRE(entry.graph.Matches(prepared.profile.Entries()[0].graph));
	REQUIRE_NO_FAIL(con.Query("DEALLOCATE observe_stmt"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	FilterObservation::Disable(context);
	REQUIRE(run(con) == expected);
	REQUIRE(FilterObservation::Take(context).profile.Entries().empty());

	// Balance order and exclude setup, observation registration and window reads.
	for (int pass = 0; pass <= 12; pass++) {
		for (int arm = 0; arm < 2; arm++) {
			bool enabled = (pass + arm) % 2 == 1;
			if (enabled) {
				FilterObservation::Enable(context);
			}
			auto start = std::chrono::steady_clock::now();
			auto result = con.Query("SELECT count(*)" + from);
			auto elapsed =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_FALSE(result->HasError());
			auto chunk = result->Fetch();
			REQUIRE(chunk);
			REQUIRE(chunk->data[0].Values<int64_t>()[0].GetValue() == expected);
			if (enabled) {
				FilterObservation::Disable(context);
			}
			auto sample = FilterObservation::Take(context);
			REQUIRE(sample.profile.Entries().size() == idx_t(enabled));
			if (pass) {
				std::printf("M51_SAMPLE,%d,%d,%lld\n", pass, int(enabled), static_cast<long long>(elapsed));
			}
		}
	}
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE nullable_input AS SELECT NULLIF(a,1) AS a,b,c,d,e,f FROM observed"));
	FilterObservation::Enable(context);
	REQUIRE_NO_FAIL(con.Query("SELECT count(*) FROM nullable_input WHERE a<b AND c>=d AND e=f"));
	auto nullable = FilterObservation::Take(context);
	REQUIRE(nullable.profile.Entries().size() == 1);
	auto &null_work = nullable.profile.Entries()[0].work;
	REQUIRE(null_work.rows == 2000000);
	REQUIRE(null_work.eligible_blocks == 0);
	REQUIRE(null_work.eligible_ns == 0);
	print("nullable", null_work);
	FilterObservation::Disable(context);
}

TEST_CASE("Self evolution residual pattern discovery", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=4"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE patterns AS SELECT (i%100)::SMALLINT x, ((i+1)%100)::SMALLINT y, "
	                          "i::INT a, (i+1)::INT b, (i%10)::INT c FROM range(1000000) t(i)"));
	auto count = [&](const string &predicate) {
		auto result = con.Query("SELECT count(*) FROM patterns WHERE " + predicate);
		REQUIRE_FALSE(result->HasError());
		return result->Fetch()->data[0].Values<int64_t>()[0].GetValue();
	};
	const string small = "x=0 OR x=2 OR x=4";
	REQUIRE(count(small) == 30000);
	REQUIRE(FilterObservation::Take(ctx).patterns.Entries().empty());
	FilterObservation::EnableDiscovery(ctx, 7);
	REQUIRE(count(small) == 30000);
	REQUIRE(count("x=1 OR x=3 OR x=5") == 30000);
	REQUIRE(count("x=1 OR y=3 OR x=5") == 30000);
	REQUIRE(count("x=0 OR x=4") == 20000);
	REQUIRE(count("a<b AND c<b") == 1000000);
	auto window = FilterObservation::Take(*peer.context);
	REQUIRE(window.profile.Entries().empty());
	auto &entries = window.patterns.Entries();
	REQUIRE(entries.size() == 4);
	auto &first = entries[0];
	REQUIRE(first.pattern.rejection == FilterRejection::NONE);
	REQUIRE(entries[1].pattern.rejection == FilterRejection::OPERAND);
	REQUIRE_FALSE(first.pattern.opaque);
	REQUIRE(first.pattern.nodes[0].op == ExpressionType::CONJUNCTION_OR);
	REQUIRE(first.pattern.nodes[2].type == LogicalTypeId::SMALLINT);
	REQUIRE(first.stats.work.executions == 2);
	// The native table scan applies the optional IN filter before the residual.
	REQUIRE(first.stats.work.rows == 60000);
	REQUIRE(first.stats.work.hits == 60000);
	REQUIRE(first.stats.timed_blocks == 14);
	REQUIRE(first.stats.timed_rows > 0);
	REQUIRE(first.stats.timed_rows < first.stats.work.rows);
	REQUIRE(first.stats.sampled_ns > 0);
	REQUIRE(entries[1].stats.work.executions == 1);
	REQUIRE(entries[1].stats.work.rows == 1000000);
	REQUIRE(entries[2].pattern.nodes[0].children == 2);
	REQUIRE(entries[3].pattern.rejection == FilterRejection::NONE);
	REQUIRE(entries[3].stats.work.eligible_rows == 1000000);
	REQUIRE(entries[3].stats.timed_blocks == 7);
	auto failed = con.Query("SELECT error(count(*)::VARCHAR) FROM patterns WHERE " + small);
	REQUIRE(failed->HasError());
	REQUIRE(failed->GetError().find("30000") != string::npos);
	REQUIRE(FilterObservation::Take(ctx).patterns.Entries().empty());
	auto cancelled = con.Submit("SELECT * FROM patterns WHERE x<y");
	con.Interrupt();
	cancelled->Complete();
	REQUIRE(cancelled->HasError());
	REQUIRE(FilterObservation::Take(ctx).patterns.Entries().empty());
	REQUIRE(count("x<y AND a<b") == 990000);
	auto rejected = FilterObservation::Take(ctx);
	REQUIRE(rejected.patterns.Entries().size() == 1);
	REQUIRE(rejected.patterns.Entries()[0].pattern.rejection == FilterRejection::TYPE);
	FilterObservation::Disable(ctx);
	FilterObservation::EnableDiscovery(ctx, 0);
	REQUIRE(count("(x%2)<y") == 990000);
	auto opaque = FilterObservation::Take(ctx);
	REQUIRE(opaque.patterns.Entries().size() == 1);
	REQUIRE(opaque.patterns.Entries()[0].pattern.opaque);
	REQUIRE(opaque.patterns.Entries()[0].stats.timed_blocks == 0);
	REQUIRE(opaque.patterns.Entries()[0].stats.work.rows == 1000000);
	for (idx_t n = 2; n <= PatternProfile::CAPACITY + 2; n++) {
		string expr = n == PatternProfile::CAPACITY + 2 ? "x>y" : "x<y";
		for (idx_t i = 1; i < n; i++) {
			expr += " OR x=" + to_string(i);
		}
		REQUIRE_NO_FAIL(con.Query("SELECT count(*) FROM patterns WHERE a<1000 AND (" + expr + ")"));
	}
	auto full = FilterObservation::Take(ctx);
	REQUIRE(full.patterns.Entries().size() == PatternProfile::CAPACITY);
	REQUIRE(full.patterns.Overflow().work.rows == 1000);
	REQUIRE(full.patterns.Entries().back().pattern.truncated);
	FilterObservation::Disable(ctx);
}

TEST_CASE("Self evolution discovery overhead", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	for (auto rows : {2048, 2000000}) {
		REQUIRE_NO_FAIL(con.Query("CREATE OR REPLACE TABLE inputs AS SELECT (i%10)::SMALLINT x FROM range(" +
		                          to_string(rows) + ") t(i)"));
		for (int pass = 0; pass <= 12; pass++) {
			for (int arm = 0; arm < 3; arm++) {
				auto mode = (pass + (pass % 2 ? 2 - arm : arm)) % 3;
				if (mode) {
					FilterObservation::EnableDiscovery(ctx, mode == 1 ? 0 : 64);
				}
				auto start = std::chrono::steady_clock::now();
				auto result = con.Query("SELECT count(*) FROM inputs WHERE x=0 OR x=2 OR x=4");
				auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start)
				              .count();
				REQUIRE_FALSE(result->HasError());
				REQUIRE(result->Fetch()->data[0].Values<int64_t>()[0].GetValue() == (rows == 2048 ? 615 : 600000));
				if (mode) {
					FilterObservation::Disable(ctx);
				}
				auto window = FilterObservation::Take(ctx);
				REQUIRE(window.patterns.Entries().size() == idx_t(mode != 0));
				if (mode) {
					auto &stats = window.patterns.Entries()[0].stats;
					REQUIRE(stats.work.rows == (rows == 2048 ? 615 : 600000));
					REQUIRE(stats.timed_blocks == (mode == 1 ? 0 : MinValue<idx_t>(stats.work.blocks, 64)));
				}
				if (pass) {
					std::printf("M53A,%d,%d,%d,%lld\n", rows, pass, mode, static_cast<long long>(ns));
				}
			}
		}
	}
}
