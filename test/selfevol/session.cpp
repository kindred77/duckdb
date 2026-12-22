#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb/selfevol/integration/session.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"

using namespace duckdb;
using namespace duckdb::selfevol;

TEST_CASE("Self evolution session modes", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE sample_rows AS SELECT i::INT a, (i%7)::INT b FROM range(4096) t(i)"));
	const string sql = "SELECT count(*) FROM sample_rows WHERE a>b";
	SelfEvolutionSession off(con);
	REQUIRE(off.Status().config.mode == SessionMode::OFF);
	REQUIRE_FALSE(off.Status().filter_attached);
	REQUIRE_THROWS(SelfEvolutionSession(con, {SessionMode::OFF, 1}));
	auto run = [&](Connection &client) {
		auto reference = peer.Query(sql);
		REQUIRE_FALSE(reference->HasError());
		auto result = client.Query(sql);
		REQUIRE_FALSE(result->HasError());
		REQUIRE(reference->Equals(*result));
	};
	auto empty = [&]() {
		auto window = FilterObservation::Take(ctx);
		return window.profile.Entries().empty() && window.patterns.Entries().empty() && !window.unsupported_blocks;
	};
	run(con);
	REQUIRE(empty());
	{
		SelfEvolutionSession observe(con, {SessionMode::OBSERVE, 2});
		REQUIRE(observe.Status().filter_attached);
		REQUIRE(observe.Status().projection_attached);
		REQUIRE_THROWS(SelfEvolutionSession(con, {SessionMode::OBSERVE}));
		run(peer);
		REQUIRE(empty());
		run(con);
		REQUIRE_FALSE(empty());
		REQUIRE_NO_FAIL(con.Query("SELECT sum(a::DOUBLE*b::DOUBLE) FROM sample_rows"));
		REQUIRE_FALSE(ProjectionObservation::Take(ctx).entries.empty());
		FilterObservation::Disable(ctx);
		FilterObservation::Enable(ctx);
		REQUIRE_FALSE(observe.Status().filter_attached);
	}
	run(con);
	REQUIRE_FALSE(empty());
	FilterObservation::Disable(ctx);
#ifdef SELFEVOL_TEST_LLVM
	REQUIRE(off.Status().published_filters_available);
	SelfEvolutionSession execute(con, {SessionMode::PUBLISHED_FILTERS});
	REQUIRE(execute.Status().filter_attached);
	REQUIRE_FALSE(execute.Status().projection_attached);
	run(con);
	execute.Stop();
	execute.Stop();
	REQUIRE(execute.Status().config.mode == SessionMode::OFF);
#else
	REQUIRE_FALSE(off.Status().published_filters_available);
	REQUIRE_THROWS(SelfEvolutionSession(con, {SessionMode::PUBLISHED_FILTERS}));
#endif
	run(con);
	REQUIRE(empty());
}
