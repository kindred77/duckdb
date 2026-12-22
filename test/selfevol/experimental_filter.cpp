#include "duckdb/selfevol/integration/session.hpp"
#include "catch.hpp"
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "test_helpers.hpp"
#include <chrono>
#include <cstdio>

using namespace duckdb;
using namespace duckdb::selfevol;

TEST_CASE("Self evolution experimental SQL filter", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection native(db), experiment(db);
	auto &context = *experiment.context;
	REQUIRE_NO_FAIL(native.Query("SET threads=1"));
	REQUIRE_NO_FAIL(native.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(experiment.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(native.Query("CREATE TABLE events AS SELECT i AS id,(hash(i*6+1)%2)::INT "
	                             "a,(hash(i*6+2)%2)::INT b,(hash(i*6+3)%2)::INT "
	                             "c,(hash(i*6+4)%2)::INT d,(hash(i*6+5)%2)::INT "
	                             "e,(hash(i*6+6)%2)::INT f FROM range(2000000) t(i)"));
	REQUIRE_NO_FAIL(native.Query("CREATE TABLE mixed AS SELECT id,CASE WHEN id>=1000000 THEN "
	                             "NULLIF(a,1) ELSE a END a,b,c,d,e,f FROM events"));
	const string predicate = " WHERE a=b AND c>d AND e<=f";
	const string sql = "SELECT count(*) FROM events" + predicate;
	auto compare = [&](const string &query) {
		auto reference = native.Query(query);
		auto actual = experiment.Query(query);
		REQUIRE_FALSE(reference->HasError());
		REQUIRE_FALSE(actual->HasError());
		REQUIRE(reference->Equals(*actual));
	};
	auto plan = [&](Connection &con, const string &query) {
		auto result = con.Query("EXPLAIN " + query);
		REQUIRE_FALSE(result->HasError());
		return result->ToString();
	};
	auto catalog = KernelCatalog::Get(context);
	SelfEvolutionSession published(experiment, {SessionMode::PUBLISHED_FILTERS});
	REQUIRE(plan(experiment, sql).find("SelfEvol") == string::npos);
	FilterObservation::Enable(*native.context);
	for (int i = 0; i < 8; i++) {
		REQUIRE_NO_FAIL(native.Query(sql));
	}
	FilterObservation::Disable(*native.context);
	auto report = catalog->RunMaintenance(context);
	REQUIRE(report.selected);
	std::printf("M53_MAINT,%d,%llu,%.0f\n", int(report.status), static_cast<unsigned long long>(report.elapsed_ns),
	            report.savings_ns);
	std::fflush(stdout);
	if (report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE(plan(experiment, sql).find("SelfEvol") == string::npos);
		compare(sql);
		return;
	}
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	auto explain = plan(experiment, sql);
	std::printf("%s\n", explain.c_str());
	std::fflush(stdout);
	REQUIRE(explain.find("SelfEvol") != string::npos);
	REQUIRE(explain.find("LLVM v" + to_string(report.version)) != string::npos);
	REQUIRE(plan(native, sql).find("SelfEvol") == string::npos);
	REQUIRE(plan(experiment, "SELECT count(*) FROM events WHERE a=b AND c>d").find("SelfEvol") == string::npos);
	auto trace = [&](const string &query, const char *label) {
		FilterObservation::Enable(context);
		compare(query);
		FilterObservation::Disable(context);
		auto window = FilterObservation::Take(context);
		REQUIRE(window.profile.Entries().size() == 1);
		auto &entry = window.profile.Entries()[0];
		REQUIRE(entry.version == report.version);
		REQUIRE(entry.graph.Matches(report.selected->graph));
		auto work = entry.work;
		REQUIRE(work.rows == 2000000);
		REQUIRE(work.executions == 1);
		std::printf("M53_TRACE,%s,%llu,%llu,%llu,%llu,%llu\n", label, static_cast<unsigned long long>(entry.version),
		            static_cast<unsigned long long>(work.blocks), static_cast<unsigned long long>(work.eligible_blocks),
		            static_cast<unsigned long long>(work.rows), static_cast<unsigned long long>(work.hits));
		std::fflush(stdout);
		return work;
	};
	auto full = trace("SELECT f,id,a FROM events" + predicate + " ORDER BY id", "full");
	REQUIRE(full.eligible_blocks == full.blocks);
	auto mixed = trace("SELECT id,a FROM mixed" + predicate + " ORDER BY id", "mixed");
	REQUIRE(mixed.eligible_blocks > 0);
	REQUIRE(mixed.eligible_blocks < mixed.blocks);
	REQUIRE_NO_FAIL(experiment.Query("SET threads=4"));
	auto parallel = trace(sql, "parallel");
	REQUIRE(parallel.hits == full.hits);
	REQUIRE(parallel.eligible_blocks == parallel.blocks);
	REQUIRE_NO_FAIL(experiment.Query("SET threads=1"));
	// First query on fresh connections, then all six orders twice. The database and version are warm.
	{
		Connection baseline(db), observed(db), enabled(db);
		Connection *clients[] = {&baseline, &observed, &enabled};
		for (auto client : clients) {
			REQUIRE_NO_FAIL(client->Query("SET debug_enable_cbo=false"));
		}
		SelfEvolutionSession observation(observed, {SessionMode::OBSERVE, 64});
		SelfEvolutionSession execution(enabled, {SessionMode::PUBLISHED_FILTERS});
		for (int pass = 0; pass <= 12; pass++) {
			for (int arm = 0; arm < 3; arm++) {
				auto mode = ((pass / 2) + (pass % 2 ? 2 - arm : arm)) % 3;
				auto start = std::chrono::steady_clock::now();
				auto result = clients[mode]->Query(sql);
				auto elapsed = std::chrono::steady_clock::now() - start;
				REQUIRE_FALSE(result->HasError());
				auto chunk = result->Fetch();
				REQUIRE(chunk);
				REQUIRE(chunk->GetValue(0, 0).GetValue<int64_t>() == int64_t(full.hits));
				auto window = FilterObservation::Take(context);
				REQUIRE(window.patterns.Entries().size() == idx_t(mode == 1));
				std::printf("R9_SESSION,%d,%d,%d,%lld\n", pass, arm, mode,
				            static_cast<long long>(std::chrono::duration_cast<std::chrono::nanoseconds>(elapsed).count()));
			}
		}
		REQUIRE(plan(baseline, sql).find("SelfEvol") == string::npos);
		REQUIRE(plan(observed, sql).find("SelfEvol") == string::npos);
		REQUIRE(plan(enabled, sql).find("LLVM v" + to_string(report.version)) != string::npos);
	}
	// Wall time includes planning. Disable observation on both connections.
	for (int pass = 0; pass <= 12; pass++) {
		for (int i = 0; i < 2; i++) {
			bool fixed = (pass + i) % 2 != 0;
			auto &con = fixed ? experiment : native;
			auto start = std::chrono::steady_clock::now();
			auto result = con.Query(sql);
			auto ns =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
			REQUIRE_FALSE(result->HasError());
			auto chunk = result->Fetch();
			REQUIRE(chunk);
			REQUIRE(chunk->data[0].Values<int64_t>()[0].GetValue() == int64_t(full.hits));
			if (pass) {
				std::printf("M53_SAMPLE,%d,%d,%lld\n", pass, int(fixed), static_cast<long long>(ns));
			}
		}
	}
	std::fflush(stdout);
	published.Stop();
	REQUIRE(plan(experiment, sql).find("SelfEvol") == string::npos);
	SelfEvolutionSession republished(experiment, {SessionMode::PUBLISHED_FILTERS});
	// The host forces rebind for table reads, but can keep a VALUES plan.
	const string values = "SELECT count(*) FROM (VALUES (0,0,1,0,1,1),(0,1,0,0,0,0)) t(a,b,c,d,e,f)" + predicate;
	REQUIRE_NO_FAIL(experiment.Query("PREPARE table_read AS " + sql));
	REQUIRE_NO_FAIL(experiment.Query("PREPARE pinned AS " + values));
	auto check_prepared = [&](const string &name, idx_t version, idx_t expected) {
		FilterObservation::Enable(context);
		auto result = experiment.Query("EXECUTE " + name);
		REQUIRE_FALSE(result->HasError());
		auto chunk = result->Fetch();
		REQUIRE(chunk);
		REQUIRE(chunk->data[0].Values<int64_t>()[0].GetValue() == int64_t(expected));
		FilterObservation::Disable(context);
		auto retained = FilterObservation::Take(context);
		REQUIRE(retained.profile.Entries().size() == 1);
		REQUIRE(retained.profile.Entries()[0].version == version);
	};
	check_prepared("table_read", report.version, full.hits);
	check_prepared("pinned", report.version, 1);
	catalog->Retire(false);
	REQUIRE(plan(experiment, sql).find("SelfEvol") == string::npos);
	compare(sql);
	check_prepared("table_read", 0, full.hits);
	REQUIRE(catalog->LiveSlots() == 1);
	check_prepared("pinned", report.version, 1);
	catalog->Retire(true);
	auto failed = experiment.Query("EXECUTE pinned");
	REQUIRE(failed->HasError());
	REQUIRE(failed->GetError().find("Quarantined") != string::npos);
	REQUIRE_NO_FAIL(experiment.Query("DEALLOCATE pinned"));
	REQUIRE_NO_FAIL(experiment.Query("DEALLOCATE table_read"));
	republished.Stop();
	REQUIRE(catalog->LiveSlots() == 0);
}
