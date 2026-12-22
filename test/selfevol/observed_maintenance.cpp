#include "experiment_hooks.hpp"
#include "duckdb/selfevol/runtime/filter_experiment.hpp"
#include "duckdb/selfevol/runtime/projection_experiment.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include "duckdb/selfevol/runtime/aggregate_experiment.hpp"
#include "catch.hpp"
#include "duckdb/selfevol/evaluation/set_cost.hpp"
#include "yihudb_fixture.hpp"
#include "duckdb/common/types/date.hpp"
#include "duckdb/storage/buffer_manager.hpp"
#include "duckdb/selfevol/maintenance/automatic_maintenance.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/runtime/dictionary_selection.hpp"
#include "test_helpers.hpp"
#include <cstdio>
#ifdef SELFEVOL_JITLINK_BUDGET
#include "../../src/selfevol/compiler/llvm/jit_artifact.hpp"
#include "../../src/selfevol/compiler/llvm/projection_emitter.hpp"
#include "../../src/selfevol/compiler/llvm/region_emitter.hpp"
#include "../../src/selfevol/compiler/llvm/aggregate_emitter.hpp"
#include <fstream>
#include <cinttypes>
#include <unistd.h>
#endif
#include <future>
#include <thread>

using namespace duckdb;
using namespace duckdb::selfevol;

static void CheckBusinessCycle(MaintenanceFamily family, const string &training,
                               vector<std::pair<string, idx_t>> holdouts, bool cbo = false, bool mixed = false) {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	using Cycle = AutomaticMaintenance;
	using Clock = std::chrono::steady_clock;
	DuckDB db(nullptr);
	Connection origin(db), peer(db);
	SetupYihuDB(origin, root);

	const bool small = family == Cycle::Family::SMALL_DIRECT_JOIN;
	const bool direct = family == Cycle::Family::DIRECT_JOIN;
	REQUIRE_NO_FAIL(origin.Query(direct ? "SET threads=4" : "SET threads=1"));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	auto &ctx = *origin.context;
	const bool projection = family == Cycle::Family::PROJECTION || family == Cycle::Family::DOUBLE_BANDS;
	auto rank = family == Cycle::Family::RANK;
	const bool contains = family == Cycle::Family::CONTAINS_SCAN;
	auto catalog = KernelCatalog::Get(ctx, family);
	REQUIRE(catalog == KernelCatalog::Get(*peer.context, family));
	MaintenanceLimits limits;
	const auto peer_forecast = std::getenv("YIHUDB_PEER_FORECAST");
	const bool missing_peer =
	    family == Cycle::Family::INLINE_KEYS && peer_forecast && string(peer_forecast) == "missing";
	if (family == Cycle::Family::INLINE_KEYS && peer_forecast) {
		// Independent historical inline-key window, two executions over one million rows each.
		limits.peer_ns_per_row = missing_peer ? 0.0 : (115720.0 - 64406.0) * 1000 / 2000000;
	}
	const bool price_operators = std::getenv("YIHUDB_PRICE_OPERATORS") != nullptr;
	if (price_operators) {
		limits.operator_setup_work = STANDARD_VECTOR_SIZE;
	}
	if (cbo) {
		REQUIRE_NO_FAIL(origin.Query("SET debug_enable_cbo=true"));
		REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=true"));
		test_hooks::PrepareCBOInputs(*origin.context, true);
		test_hooks::PrepareCBOInputs(*peer.context, true);
		limits.filter_setup_work = STANDARD_VECTOR_SIZE;
	}
	limits.lifetime_ns = 120000000000ULL;
	limits.max_byte_seconds = 120ULL << 20;
	limits.max_worker_cpu_ns = 1000000000;
	if (projection) {
		// Use the large scan timing budget for the hundred-million row training input.
		limits.projection_timed_blocks = 16384;
	}
	// Include the business replay process RSS inherited at spawn in the wait4 budget.
	limits.max_worker_rss = 2ULL << 30;
	limits.max_resident_bytes = 1 << 20;
	limits.max_wall_ns = 2000000000;
	const bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	const bool predicate = contains || small || direct || family == Cycle::Family::TEXT_SCAN ||
	                       family == Cycle::Family::DOUBLE_SCAN || family == Cycle::Family::SCAN ||
	                       family == Cycle::Family::FILTER;
	const idx_t rounds = small                                  ? 4
	                     : direct                               ? 48
	                     : family == Cycle::Family::DOUBLE_SCAN ? 8
	                     : family == Cycle::Family::GROUP_SUM   ? 12
	                                                            : 4;
	if (small) {
		auto start = Clock::now();
		REQUIRE_NO_FAIL(origin.Query("CREATE TABLE probe_sample AS SELECT city_id FROM test.cust LIMIT 3000000"));
		limits.observation_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	}
	const auto original_memory = BufferManager::GetBufferManager(ctx).GetMaxMemory();
	auto training_memory = Cycle::TrainingMemoryLimit(family, original_memory, limits);
	if (std::getenv("YIHUDB_LIMIT_TRAINING")) {
		training_memory = MinValue<idx_t>(training_memory, 1000000000);
	}
	const bool constrained = training_memory < original_memory;
	if (constrained) {
		auto start = Clock::now();
		REQUIRE_NO_FAIL(origin.Query("SET memory_limit='" + to_string(training_memory) + "B'"));
		REQUIRE(BufferManager::GetBufferManager(ctx).GetMaxMemory() == training_memory);
		limits.observation_ns += std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	}
	auto cycle = make_uniq<Cycle>(ctx, family, rounds, limits, reverse);
	auto train = YihuDBQuery(root, training);
	auto warm = [&](const string &sql) {
		REQUIRE_NO_FAIL(origin.Query(sql));
		REQUIRE_NO_FAIL(peer.Query(sql));
	};
	REQUIRE(catalog->LiveSlots() == 0);
	warm(train);
	REQUIRE(cycle->Hits() == 0);
	auto submit = [&](const string &sql, idx_t rep) {
		auto &client = rep % 2 ? peer : origin;
		Cycle::Replay calibration;
		if (small && cycle->State() == Cycle::Phase::TRAIN) {
			calibration = [&]() -> unique_ptr<QueryResult> {
				return client.Query("SELECT count(*),sum(d.id) FROM probe_sample c "
				                    "JOIN test.city d ON c.city_id=d.id");
			};
		}
		cycle->SubmitOn(
		    *client.context, [&]() -> unique_ptr<QueryResult> { return client.Query(sql); }, 0, calibration);
	};
	for (idx_t k = 0; k < rounds; k++) {
		submit(train, k);
	}
	auto report = cycle->Publication();
	if (constrained) {
		auto start = Clock::now();
		REQUIRE_NO_FAIL(origin.Query("SET memory_limit='" + to_string(original_memory) + "B'"));
		REQUIRE(BufferManager::GetBufferManager(ctx).GetMaxMemory() == original_memory);
		report.limits.observation_ns +=
		    std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	}
	if (small || family == Cycle::Family::FILTER) {
		std::printf("FILTER_PREP,%llu,%llu,%llu,%.0f,%.0f\n", (unsigned long long)report.compilation_ns,
		            (unsigned long long)report.calibration_ns, (unsigned long long)report.worker_cpu_ns,
		            report.native_ns, report.fixed_ns);
	}
	std::printf("ORDER_AUTO,%u,%llu,%llu,%llu,%.0f,%llu,%llu,%llu\n", unsigned(report.status),
	            (unsigned long long)report.version, (unsigned long long)report.limits.observation_ns,
	            (unsigned long long)cycle->PreparationNs(), report.savings_ns,
	            (unsigned long long)report.validation_rows, (unsigned long long)report.reserved_jit_bytes,
	            (unsigned long long)report.worker_peak_rss);
	std::fflush(stdout);
	if (report.selected) {
		std::printf("TRAIN_WORK,%llu,%llu,%llu,%llu\n", (unsigned long long)report.selected->work.executions,
		            (unsigned long long)report.selected->work.rows,
		            (unsigned long long)report.selected->work.eligible_rows,
		            (unsigned long long)report.selected->work.eligible_ns);
		std::fflush(stdout);
	}
	if (missing_peer) {
		REQUIRE(report.status == MaintenanceStatus::UNPROFITABLE);
		REQUIRE(report.validation_rows > 0);
		REQUIRE(report.version == 0);
		REQUIRE(catalog->LiveSlots() == 0);
		REQUIRE(catalog->ReservedJitBytes() == 0);
		return;
	}
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	REQUIRE(report.selected);
	REQUIRE(report.selected->work.executions == rounds);
	if (family == Cycle::Family::DOUBLE_BANDS) {
		REQUIRE(ProjectionPrograms::Classify(report.selected->graph) == ProjectionKind::DOUBLE_BANDS);
	} else if (family == Cycle::Family::DOUBLE_SCAN) {
		REQUIRE(report.selected->graph.IsDoubleThreshold());
		REQUIRE(report.selected->work.eligible_rows > 0);
	} else if (contains) {
		REQUIRE(report.selected->graph.IsContains());
		REQUIRE(report.selected->work.eligible_rows > 0);
		REQUIRE(report.selected->work.eligible_rows <= rounds * 100000000);
	} else if (family == Cycle::Family::TEXT_SCAN) {
		REQUIRE(report.selected->graph.IsVarcharEquality());
		// Q493 prunes 325 row groups whose minimum status is PENDING.
		REQUIRE(report.selected->work.eligible_rows == rounds * 60088320);
	} else if (family == Cycle::Family::SCAN) {
		REQUIRE(report.selected->work.eligible_rows == rounds * 100000000);
	} else if (rank) {
		REQUIRE(report.selected->work.eligible_rows == rounds * 30000000);
	} else {
		REQUIRE(report.selected->work.eligible_rows > 0);
	}
	REQUIRE(report.validation_rows > 0);
	REQUIRE(catalog->LiveSlots() == 1);
	auto version = report.version;
	auto retention = report.retention;
	if (price_operators) {
		REQUIRE_NO_FAIL(origin.Query("SET debug_enable_cbo=true"));
		REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=true"));
		test_hooks::PrepareCBOInputs(*origin.context, true, true);
		test_hooks::PrepareCBOInputs(*peer.context, true, true);
		auto price = catalog->OperatorPrice(report, *limits.operator_setup_work);
		REQUIRE(price.Price(100000000, 100000000, false));
		REQUIRE_FALSE(price.Price(100000000, 100000000, true));
		price.setup_work = 1e30;
		REQUIRE_FALSE(price.Price(100000000, 100000000, false));
		std::printf("OPERATOR_PRICE,%u,%.6f\n", unsigned(family), price.relative_cost);
		std::fflush(stdout);
	}
	if (cbo) {
		auto sql = YihuDBQuery(root, holdouts.front().first);
		auto before = catalog->ExecutedRows(report);
		auto expected = origin.Query(sql);
		REQUIRE_FALSE(expected->HasError());
		REQUIRE(catalog->ExecutedRows(report) == before);
		KernelCatalog::EnableCosting(ctx, 1e30);
		auto declined = origin.Query(sql);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(declined->HasError());
		REQUIRE(expected->Equals(*declined));
		REQUIRE(catalog->ExecutedRows(report) == before);
		KernelCatalog::EnableCosting(ctx, *limits.filter_setup_work);
		auto plan = origin.Query("EXPLAIN " + sql);
		FilterExperiment::Disable(ctx);
		REQUIRE_FALSE(plan->HasError());
		std::printf("CBO_PLAN,%s\n", plan->ToString().c_str());
		std::fflush(stdout);
		REQUIRE(plan->ToString().find("SelfEvol") != string::npos);
	}
	int64_t net = -int64_t(report.limits.observation_ns + cycle->PreparationNs());
	if (mixed) {
		REQUIRE(family == Cycle::Family::FILTER);
		REQUIRE_NO_FAIL(origin.Query("SET threads=4"));
		auto hot = YihuDBQuery(root, "Q268");
		auto other = YihuDBQuery(root, "Q269");
		auto cold = YihuDBQuery(root, "Q274");
		warm(hot);
		warm(other);
		warm(cold);
		using Results = vector<unique_ptr<QueryResult>>;
		auto run = [&](Connection &client, const string &sql, idx_t repeats, bool enabled) {
			Results results;
			if (enabled) {
				KernelCatalog::EnableExperiment(*client.context);
			}
			for (idx_t j = 0; j < repeats; j++) {
				results.push_back(client.Query(sql));
			}
			results.push_back(client.Query(cold));
			if (enabled) {
				FilterExperiment::Disable(*client.context);
			}
			return results;
		};
		const idx_t groups = std::getenv("YIHUDB_SUSTAINED_MIX") ? 2 : 1;
		const idx_t rounds_mixed = groups == 2 ? 8 : 2;
		vector<unique_ptr<Connection>> extra;
		if (groups == 2) {
			for (idx_t j = 0; j < 2; j++) {
				auto client = make_uniq<Connection>(db);
				REQUIRE_NO_FAIL(client->Query("SET debug_enable_cbo=false"));
				REQUIRE_NO_FAIL(client->Query(j ? other : hot));
				REQUIRE_NO_FAIL(client->Query(cold));
				extra.push_back(std::move(client));
			}
		}
		int64_t noise = 0;
		for (bool control : {false, true}) {
			for (idx_t rep = 0; rep < rounds_mixed; rep++) {
				Results outputs[2][4];
				int64_t ns[2];
				for (idx_t pos = 0; pos < 2; pos++) {
					auto arm = pos ^ (rep % 4 == 1 || rep % 4 == 2) ^ reverse;
					auto before = catalog->ExecutedRows(report);
					auto begin = Clock::now();
					vector<std::future<Results>> workers;
					for (idx_t j = 0; j < extra.size(); j++) {
						workers.push_back(std::async(std::launch::async, [&, j, arm] {
							return run(*extra[j], j ? other : hot, control ? 0 : j ? 2 : 4, arm);
						}));
					}
					auto worker =
					    std::async(std::launch::async, [&] { return run(peer, other, control ? 0 : 2, arm); });
					outputs[arm][0] = run(origin, hot, control ? 0 : 4, arm);
					outputs[arm][1] = worker.get();
					for (idx_t j = 0; j < workers.size(); j++) {
						outputs[arm][2 + j] = workers[j].get();
					}
					ns[arm] = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
					auto hits = catalog->ExecutedRows(report) - before;
					REQUIRE(catalog->LiveSlots() == 1);
					REQUIRE(catalog->ReservedJitBytes() == report.reserved_jit_bytes);
					REQUIRE_FALSE(retention->Released());
					std::printf("MIX,%u,%llu,%llu,%lld,%llu\n", unsigned(control), (unsigned long long)rep,
					            (unsigned long long)arm, (long long)ns[arm], (unsigned long long)hits);
					std::fflush(stdout);
					if (arm && !control) {
						REQUIRE(hits > 400000000 * groups);
						REQUIRE(hits <= 600000000 * groups);
					} else {
						REQUIRE(hits == 0);
					}
				}
				for (idx_t client = 0; client < 2 * groups; client++) {
					REQUIRE(outputs[0][client].size() == outputs[1][client].size());
					for (idx_t j = 0; j < outputs[0][client].size(); j++) {
						auto &left = outputs[0][client][j];
						auto &right = outputs[1][client][j];
						REQUIRE_FALSE(left->HasError());
						REQUIRE_FALSE(right->HasError());
						REQUIRE(left->Equals(*right));
					}
				}
				(control ? noise : net) += ns[0] - ns[1];
			}
		}
		auto begin = Clock::now();
		cycle.reset();
		auto retire = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - begin).count();
		net -= retire;
		REQUIRE(retention->Released());
		REQUIRE(catalog->LiveSlots() == 0);
		REQUIRE(catalog->ReservedJitBytes() == 0);
		std::printf("MIX_NET,%lld,%lld,%lld\n", (long long)net, (long long)noise, (long long)retire);
		REQUIRE(net > std::abs(noise));
		return;
	}
	auto window = [&](const string &id, idx_t rows) {
		auto sql = rows ? YihuDBQuery(root, id) : "SELECT sum(id) FROM test.city";
		if (predicate || price_operators || (!rank && report.selected->graph.IsRankedKeys())) {
			// SubmitOn installs the family-specific scan lease on both connections.
			warm(sql);
		} else {
			auto expected = origin.Query(sql);
			REQUIRE_FALSE(expected->HasError());
			if (projection) {
				auto lease = catalog->AcquireProjection(report.selected->graph);
				REQUIRE(lease);
				auto before = catalog->ExecutedRows(report);
				ProjectionExperiment::Enable(*peer.context, lease);
				auto actual = peer.Query(sql);
				ProjectionExperiment::Disable(*peer.context);
				REQUIRE_FALSE(actual->HasError());
				REQUIRE(expected->Equals(*actual));
				REQUIRE(catalog->ExecutedRows(report) == before + rows);
			} else {
				auto lease = catalog->AcquireSummary(version);
				REQUIRE(lease);
				if (rank) {
					AggregateExperiment::Enable(*peer.context, lease);
				} else if (family == Cycle::Family::GROUP_SUM || family == Cycle::Family::GROUP_COUNT) {
					AggregateExperiment::EnableMany(*peer.context,
					                                {CompileBigIntAggregate(BigIntReduction::HOST_COUNT_STAR), lease});
				} else {
					AggregateExperiment::EnableShared(*peer.context, lease);
				}
				auto actual = peer.Query(sql);
				AggregateExperiment::Disable(*peer.context);
				REQUIRE_FALSE(actual->HasError());
				REQUIRE(expected->Equals(*actual));
				std::printf("BUSINESS_WORK,%s,%llu,%llu,%llu\n", id.c_str(), (unsigned long long)lease->accepted.load(),
				            (unsigned long long)lease->filtered_rows.load(),
				            (unsigned long long)lease->fallback.load());
				std::fflush(stdout);
				REQUIRE(lease->accepted.load() == rows);
				REQUIRE(lease->fallback.load() == 0);
			}
		}
		for (idx_t j = 0; j < 2; j++) {
			auto before = cycle->Hits();
			submit(sql, j);
			auto hits = cycle->Hits() - before;
			std::printf("BUSINESS_HITS,%s,%llu\n", id.c_str(), (unsigned long long)hits);
			std::fflush(stdout);
			if ((family == Cycle::Family::FILTER && id == "Q269") || (contains && rows)) {
				REQUIRE(hits > 0);
				REQUIRE(hits <= rows);
			} else {
				REQUIRE(hits == rows);
			}
			REQUIRE(cycle->Publication().version == version);
		}
		auto &win = cycle->LastWindow();
		REQUIRE(win.pairs == 2);
		auto delta = int64_t(win.native_ns) - int64_t(win.specialized_ns);
		std::printf("ORDER_WINDOW,%s,%llu,%llu,%llu,%u\n", id.c_str(), (unsigned long long)rows,
		            (unsigned long long)win.native_ns, (unsigned long long)win.specialized_ns,
		            unsigned(cycle->LastReview()));
		std::fflush(stdout);
		REQUIRE(cycle->LastReview() == (rows ? ReviewStatus::KEPT : ReviewStatus::WATCH));
		return delta;
	};
	if (reverse) {
		std::reverse(holdouts.begin(), holdouts.end());
	}
	// Repeat balanced scan windows to measure the cost of one publication across six uses per SQL.
	const idx_t windows = (contains || family == Cycle::Family::SCAN || family == Cycle::Family::DOUBLE_SCAN) ? 3 : 1;
	for (idx_t k = 0; k < windows; k++) {
		for (auto &sample : holdouts) {
			net += window(sample.first, sample.second);
		}
	}
	auto noise = window("control", 0);
	auto start = Clock::now();
	cycle.reset();
	if (small) {
		REQUIRE_NO_FAIL(origin.Query("DROP TABLE probe_sample"));
	}
	auto retire = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	net -= retire;
	REQUIRE(retention->Released());
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	if (projection) {
		REQUIRE_FALSE(catalog->AcquireProjection(report.selected->graph));
	} else {
		REQUIRE_FALSE(catalog->AcquireSummary(version));
		REQUIRE_FALSE(catalog->Capture().Lookup(report.selected->graph));
	}
	std::printf("ORDER_NET,%lld,%lld,%lld\n", (long long)net, (long long)noise, (long long)retire);
	REQUIRE(net > std::abs(noise));
}

TEST_CASE("Self evolution YihuDB concurrent membership", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::FILTER, "Q267", {}, false, true);
}

TEST_CASE("Self evolution YihuDB costed small probes", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::SMALL_DIRECT_JOIN, "Q777", {{"Q656", 300000000}, {"Q780", 300000000}});
}
TEST_CASE("Self evolution YihuDB automatic small probes", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::SMALL_DIRECT_JOIN, "Q777", {{"Q656", 300000000}, {"Q524", 300000000}});
}
TEST_CASE("Self evolution YihuDB automatic direct probes", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::DIRECT_JOIN, "Q302", {{"Q398", 100000000}, {"Q412", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic double threshold", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::DOUBLE_SCAN, "Q173", {{"Q281", 100000000}, {"Q73", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic double bands", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::DOUBLE_BANDS, "Q601", {{"Q684", 100000000}, {"Q704", 10000000}});
}
TEST_CASE("Self evolution YihuDB automatic encoded top", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::ENCODED_TOP, "Q193", {{"Q196", 100000000}, {"Q415", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic monotone slice", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::MONOTONE_SLICE, "Q351", {{"Q361", 56004817}, {"Q372", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic date edge", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::DATE_EDGE, "Q290", {{"Q235", 100000000}, {"Q571", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic reverse bin", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::REVERSE_BIN, "Q194", {{"Q195", 100000000}, {"Q238", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic tail heap", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::TAIL_HEAP, "Q383", {{"Q384", 56004817}, {"Q385", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic mixed radix", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::MIXED_RADIX, "Q392", {{"Q431", 56004817}, {"Q433", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic ordered bin", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::ORDERED_BIN, "Q424", {{"Q430", 56004817}, {"Q503", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic null slice", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::NULL_SLICE, "Q186", {{"Q198", 100000000}, {"Q200", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic compact prefix", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::COMPACT_PREFIX, "Q343", {{"Q344", 56004817}, {"Q349", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic date lanes", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::DATE_ORDER, "Q290", {{"Q235", 100000000}, {"Q571", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic integer lanes", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::WIDE_PAIR, "Q380", {{"Q381", 56004817}, {"Q382", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic narrow suffix", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::NARROW_SUFFIX, "Q299", {{"Q345", 56004817}, {"Q347", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic byte buckets", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::BYTE_BUCKET, "Q194", {{"Q185", 100000000}, {"Q195", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic scalar order", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::SCALAR_ORDER, "Q351", {{"Q361", 56004817}, {"Q372", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic pair order", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::PAIR_ORDER, "Q284", {{"Q204", 56004817}, {"Q286", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic text order", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::TEXT_ORDER, "Q287", {{"Q289", 56004817}, {"Q316", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic inline keys", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::INLINE_KEYS, "Q37", {{"Q182", 24183857}, {"Q88", 99499999}});
}
TEST_CASE("Self evolution YihuDB automatic buffered keys", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::BUFFERED_KEYS, "Q450", {{"Q446", 100000000}, {"Q448", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic merge offsets", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::MERGE_OFFSET, "Q290", {{"Q567", 5}, {"Q202", 5}});
}
TEST_CASE("Self evolution YihuDB automatic ordered payloads", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::RANK, "Q54", {{"Q236", 100000000}, {"Q318", 56004817}});
}
TEST_CASE("Self evolution YihuDB automatic extrema", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::TEXT_EXTREMA, "Q497", {{"Q444", 96998792}, {"Q499", 96998792}});
}
TEST_CASE("Self evolution YihuDB automatic summary", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::SUMMARY, "Q188", {{"Q189", 100000000}, {"Q419", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic month", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::PROJECTION, "Q547", {{"Q545", 100000000}, {"Q552", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic scan", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::SCAN, "Q451", {{"Q227", 100000000}, {"Q260", 100000000}});
}
TEST_CASE("Self evolution observed generic dictionary", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto path = TestCreatePath("observed_strings.parquet");
	REQUIRE_NO_FAIL(
	    con.Query("COPY (SELECT concat('color-',i%7) k FROM range(200000) r(i)) TO '" + path + "' (FORMAT PARQUET)"));
	auto sql = "SELECT count(*) FROM read_parquet('" + path + "') WHERE contains(k, 'or-4')";
	auto expected = con.Query(sql);
	REQUIRE_FALSE(expected->HasError());
	auto work = make_shared_ptr<FilterWork>();
	FilterExperiment::ObserveScans(
	    *con.context, [work](const Expression &) { return work; }, true);
	auto result = con.Query(sql);
	FilterExperiment::Disable(*con.context);
	REQUIRE_FALSE(result->HasError());
	REQUIRE(expected->Equals(*result));
	if (SparseSelection::Available()) {
		REQUIRE(work->eligible_rows == 200000);
		REQUIRE(work->hits == 28571);
		REQUIRE(work->eligible_ns > 0);
	}
}

TEST_CASE("Self evolution text scan observation isolation", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	auto file = TestCreatePath("isolated_scan.parquet");
	REQUIRE_NO_FAIL(
	    con.Query("COPY (SELECT (i%7)::VARCHAR k,i v FROM range(200000) r(i)) TO '" + file + "' (FORMAT PARQUET)"));
	auto &ctx = *con.context;
	auto family = MaintenanceFamily::TEXT_SCAN;
	REQUIRE(KernelCatalog::Get(ctx, family) != KernelCatalog::Get(ctx, MaintenanceFamily::CONTAINS_SCAN));
	auto catalog = KernelCatalog::Get(ctx, family);
	AutomaticMaintenance cycle(ctx, family, 2, MaintenanceLimits {});
	for (string condition : {"k<'2'", "contains(k, '2')"}) {
		cycle.Submit([&]() -> unique_ptr<QueryResult> {
			return con.Query("SELECT count(*) FROM read_parquet('" + file + "') WHERE " + condition);
		});
	}
	REQUIRE(cycle.Publication().status == MaintenanceStatus::COLD);
	REQUIRE_FALSE(cycle.Publication().selected);
	REQUIRE(cycle.Hits() == 0);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
}

TEST_CASE("Self evolution YihuDB automatic contains", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::CONTAINS_SCAN, "Q217", {{"Q247", 100000000}, {"Q251", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic text scan", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::TEXT_SCAN, "Q493", {{"Q500", 2769}, {"Q509", 9768}});
}
TEST_CASE("Self evolution YihuDB priced input plans", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	auto ids = std::getenv("YIHUDB_PRICED_PLANS");
	if (!root || !ids) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=true"));
	test_hooks::PrepareCBOInputs(*con.context, true, true);
	for (auto &id : StringUtil::Split(ids, ',')) {
		REQUIRE(id.size() > 1);
		REQUIRE(id.find_first_not_of("0123456789", 1) == string::npos);
		REQUIRE(id.front() == 'Q');
		auto result = con.Query("EXPLAIN " + YihuDBQuery(root, id));
		std::printf("PRICE_PLAN,%s,%u,%s\n", id.c_str(), unsigned(result->HasError()), result->ToString().c_str());
	}
}
TEST_CASE("Self evolution costed filter guards", "[.][selfevol]") {
	FilterChoice choice {1, 2, 0.5, 10};
	REQUIRE(choice.Price(100, 100, false).value() == 60);
	REQUIRE_FALSE(choice.Price(20, 20, false));
	REQUIRE_FALSE(choice.Price(100, 100, true));
	REQUIRE_FALSE(choice.Price(100, 0, false));
	choice.relative_cost = std::numeric_limits<double>::quiet_NaN();
	REQUIRE_FALSE(choice.Price(100, 100, false));
}
TEST_CASE("Self evolution YihuDB costed membership", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::FILTER, "Q267", {{"Q268", 100000000}, {"Q269", 100000000}}, true);
}
TEST_CASE("Self evolution YihuDB automatic membership", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::FILTER, "Q267", {{"Q268", 100000000}, {"Q269", 100000000}});
}
TEST_CASE("Self evolution YihuDB automatic grouped counts", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::GROUP_COUNT, "Q622", {{"Q589", 100000000}, {"Q592", 101992377}});
}
TEST_CASE("Self evolution YihuDB automatic groups", "[.][selfevol]") {
	CheckBusinessCycle(MaintenanceFamily::GROUP_SUM, "Q510", {{"Q573", 100000000}, {"Q565", 70000071}});
}
TEST_CASE("Self evolution automatic maintenance", "[.][selfevol]") {
	using Family = AutomaticMaintenance::Family;
	using Phase = AutomaticMaintenance::Phase;
	for (auto family : {Family::PROJECTION, Family::RANK, Family::FILTER}) {
		DuckDB db(nullptr);
		Connection con(db);
		auto &ctx = *con.context;
		REQUIRE_NO_FAIL(con.Query("SET threads=1"));
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		auto catalog = KernelCatalog::Get(ctx, family);
		MaintenanceLimits limits;
		limits.lifetime_ns = 60000000000ULL;
#ifdef SELFEVOL_JITLINK_BUDGET
		limits.max_byte_seconds = 60ULL << 20;
		limits.max_worker_cpu_ns = 1000000000;
		limits.max_worker_rss = 512ULL << 20;
		limits.max_resident_bytes = 1 << 20;
#endif
		limits.max_wall_ns = 2000000000;
		string train, hold;
		// Collect enough work to amortize compilation on both initial publication and retraining.
		idx_t pairs = family == Family::PROJECTION ? 6 : 48;
		if (family == Family::FILTER) {
			REQUIRE_NO_FAIL(
			    con.Query("CREATE TABLE events AS SELECT i id,(i%17)::SMALLINT k FROM range(6000000) t(i)"));
			train = "SELECT count(*) FROM (SELECT * FROM events LIMIT 6000000) e WHERE k IN (1,4)";
			hold = "SELECT sum(id) FROM (SELECT * FROM events LIMIT 6000000) e WHERE k IN (3,8)";
		} else if (family == Family::PROJECTION) {
			REQUIRE_NO_FAIL(
			    con.Query("CREATE TABLE dates AS SELECT DATE '1969-01-01'+(i%20000)::INT d FROM range(4000000) t(i)"));
			train = "SELECT min(date_trunc('quarter',d)) FROM dates";
			hold = "SELECT max(date_trunc('quarter',d)) FROM dates";
		} else {
			REQUIRE_NO_FAIL(con.Query("CREATE TABLE mixed AS SELECT i k,i+1 id FROM range(8192) t(i)"));
			train = "SELECT k FROM range(2000000) scores(k) ORDER BY k DESC LIMIT 6";
			hold = "SELECT k,id FROM mixed ORDER BY k DESC,id LIMIT 1000";
		}
		{
			AutomaticMaintenance cycle(ctx, family, pairs, limits);
			auto run = [&](const string &sql, idx_t reps) {
				for (idx_t j = 0; j < reps; j++) {
					cycle.Submit([&]() -> unique_ptr<QueryResult> { return con.Query(sql); });
				}
			};
			auto publish = [&]() {
				run(train, pairs);
				auto &r = cycle.Publication();
				std::printf("AUTO_PUBLISH,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.0f\n", unsigned(family),
				            unsigned(r.status), (unsigned long long)r.version, (unsigned long long)r.worker_cpu_ns,
				            (unsigned long long)r.worker_peak_rss, (unsigned long long)r.reserved_jit_bytes,
				            (unsigned long long)r.elapsed_ns, (unsigned long long)r.limits.observation_ns,
				            (unsigned long long)r.validation_rows, r.savings_ns);
				std::fflush(stdout);
				CAPTURE(unsigned(family), r.savings_ns, r.elapsed_ns, r.limits.observation_ns);
				REQUIRE(r.status == MaintenanceStatus::PUBLISHED);
#ifdef SELFEVOL_JITLINK_BUDGET
				REQUIRE(r.worker_cpu_ns > 0);
#else
				REQUIRE(r.worker_cpu_ns == 0);
				REQUIRE(r.reserved_jit_bytes == 0);
#endif
				REQUIRE(cycle.State() == Phase::VERIFY);
				return r.version;
			};
			auto first = publish();
			if (family == Family::RANK) {
				vector<std::future<idx_t>> workers;
				std::promise<void> start;
				auto gate = start.get_future().share();
				for (idx_t j = 0; j < 4; j++) {
					auto lease = catalog->AcquireSummary(first);
					workers.emplace_back(std::async(std::launch::async, [&, gate, lease]() {
						Connection client(db);
						if (client.Query("SET debug_enable_cbo=false")->HasError()) {
							return idx_t(0);
						}
						if (!lease) {
							return idx_t(0);
						}
						auto sql = "SELECT k,id FROM mixed ORDER BY k DESC,id LIMIT 6";
						auto expected = client.Query(sql);
						gate.wait();
						AggregateExperiment::Enable(*client.context, lease);
						auto actual = client.Query(sql);
						AggregateExperiment::Disable(*client.context);
						if (expected->HasError() || actual->HasError() || !expected->Equals(*actual)) {
							return idx_t(0);
						}
						return lease->accepted.load();
					}));
				}
				start.set_value();
				idx_t total = 0;
				for (auto &worker : workers) {
					auto accepted = worker.get();
					REQUIRE(accepted > 0);
					total += accepted;
				}
				REQUIRE(catalog->LiveSlots() == 1);
				REQUIRE(catalog->ReservedJitBytes() == cycle.Publication().reserved_jit_bytes);
				std::printf("AUTO_SHARED,4,%llu,%llu\n", (unsigned long long)total,
				            (unsigned long long)catalog->ReservedJitBytes());
			}
			for (idx_t window = 0; window < 2; window++) {
				run(hold, 2);
				auto &w = cycle.LastWindow();
				std::printf("AUTO_REVIEW,%u,%u,%llu,%llu,%llu\n", unsigned(family), unsigned(cycle.LastReview()),
				            (unsigned long long)w.native_ns, (unsigned long long)w.specialized_ns,
				            (unsigned long long)cycle.Hits());
				std::fflush(stdout);
				REQUIRE(cycle.Hits() > 0);
				if (family == Family::RANK) {
					REQUIRE(w.specialized_ns > w.native_ns);
					REQUIRE(cycle.LastReview() == (window ? ReviewStatus::RETIRED : ReviewStatus::WATCH));
				}
			}
			if (family == Family::RANK) {
				REQUIRE(cycle.State() == Phase::COOLDOWN);
				REQUIRE(catalog->ReservedJitBytes() == 0);
				REQUIRE(cycle.Publication().retention->Released());
				run(train, pairs);
				REQUIRE(cycle.State() == Phase::TRAIN);
				REQUIRE(publish() > first);
			} else if (family == Family::PROJECTION) {
				auto hits = cycle.Hits();
				run("SELECT 1", 4);
				REQUIRE(cycle.Hits() == hits);
				REQUIRE(cycle.State() == Phase::COOLDOWN);
			}
		}
		REQUIRE(catalog->ReservedJitBytes() == 0);
		REQUIRE(catalog->LiveSlots() == 0);
	}
}
TEST_CASE("Self evolution resident maintenance families", "[.][selfevol]") {
	using Family = AutomaticMaintenance::Family;
	using Phase = AutomaticMaintenance::Phase;
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE events AS SELECT i id,(i%17)::SMALLINT k FROM range(6000000) t(i)"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE dates AS SELECT DATE '1969-01-01'+(i%20000)::INT d FROM range(4000000) t(i)"));
	auto path = TestCreatePath("resident.parquet");
	REQUIRE_NO_FAIL(con.Query("COPY (SELECT i%20 a,i%3 b,i%12345 v,NULLIF((i*4099)%37,0)-18 "
	                          "n,'category-'||NULLIF((i*31)%11,0)::VARCHAR AS s FROM range(32000000) r(i)) TO '" +
	                          path + "' (FORMAT PARQUET)"));
	REQUIRE_NO_FAIL(con.Query("CREATE VIEW events_view AS SELECT * FROM read_parquet('" + path + "')"));
	struct Workload {
		Family family;
		idx_t pairs;
		string train, hold;
	};
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE scan_events AS SELECT ((hash(i)%4096)::BIGINT) k FROM range(16000000) t(i)"));
	vector<Workload> workloads {
	    {Family::SCAN, 12, "SELECT count(*) FROM scan_events WHERE k>1762",
	     "SELECT count(*) FROM scan_events WHERE k>2334"},
	    {Family::FILTER, 48, "SELECT count(*) FROM (SELECT * FROM events LIMIT 6000000) e WHERE k IN (1,4)",
	     "SELECT count(*) FROM (SELECT * FROM events LIMIT 6000000) e WHERE k IN (3,8)"},
	    {Family::PROJECTION, 6, "SELECT min(date_trunc('quarter',d)) FROM dates",
	     "SELECT max(date_trunc('quarter',d)) FROM dates"},
	    {Family::RANK, 10, "SELECT k FROM range(2000000) scores(k) ORDER BY k DESC LIMIT 6",
	     "SELECT k FROM range(2100000) scores(k) ORDER BY k DESC LIMIT 9"},
	    {Family::GROUP_SUM, 8, "SELECT a*10000000000,b,count(*),sum(v) FROM events_view GROUP BY 1,2 ORDER BY 1,2",
	     "SELECT b*20000000000,a,count(*),sum(v) FROM events_view GROUP BY 1,2 ORDER BY 1,2"},
	    {Family::SUMMARY, 8, "SELECT sum(n),count(n),min(n),max(n) FROM events_view",
	     "SELECT max(n),count(n),min(n),sum(n) FROM events_view"},
	    {Family::TEXT_EXTREMA, 8, "SELECT min(s) FROM events_view WHERE s>'category-1'",
	     "SELECT min(s) FROM events_view WHERE s>'category-2'"}};
	MaintenanceLimits limits;
	limits.lifetime_ns = 120000000000ULL;
	limits.max_byte_seconds = 120ULL << 20;
	limits.max_worker_cpu_ns = 1000000000;
	limits.max_worker_rss = 512ULL << 20;
	limits.max_resident_bytes = 1 << 20;
	limits.max_wall_ns = 2000000000;
	bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	if (reverse) {
		std::reverse(workloads.begin(), workloads.end());
	}
	vector<unique_ptr<AutomaticMaintenance>> sessions;
	vector<shared_ptr<KernelCatalog>> residents;
	int64_t net = 0;
	using Clock = std::chrono::steady_clock;
	for (auto &w : workloads) {
		auto catalog = KernelCatalog::Get(ctx, w.family);
		REQUIRE(catalog == KernelCatalog::Get(*peer.context, w.family));
		REQUIRE(catalog->LiveSlots() == 0);
		residents.push_back(catalog);
		sessions.push_back(make_uniq<AutomaticMaintenance>(ctx, w.family, w.pairs, limits, reverse));
		REQUIRE_NO_FAIL(con.Query(w.train));
	}
	for (idx_t k = 0; k < 48; k++) {
		for (idx_t j = 0; j < workloads.size(); j++) {
			auto &w = workloads[j];
			if (k >= w.pairs) {
				continue;
			}
			auto &session = *sessions[j];
			auto &client = k % 2 ? peer : con;
			auto query = w.train;
			if (w.family == Family::SCAN && k % 2) {
				query = "SELECT count(*) FROM scan_events WHERE k>2142";
			}
			if (w.family == Family::FILTER && k % 2) {
				query = "SELECT count(*) FROM (SELECT * FROM events LIMIT 6000000) e WHERE k IN (5,7)";
			}
			session.SubmitOn(*client.context, [&]() -> unique_ptr<QueryResult> { return client.Query(query); });
			if (k + 1 != w.pairs) {
				continue;
			}
			auto &r = session.Publication();
			std::printf("MIXED_PUBLISH,%u,%u,%llu,%llu,%llu,%llu,%llu,%.0f\n", unsigned(w.family), unsigned(r.status),
			            (unsigned long long)r.version, (unsigned long long)r.elapsed_ns,
			            (unsigned long long)r.limits.observation_ns, (unsigned long long)r.reserved_jit_bytes,
			            (unsigned long long)r.validation_rows, r.savings_ns);
			std::fflush(stdout);
			const bool rejected = r.status == MaintenanceStatus::UNPROFITABLE;
			if (rejected) {
				REQUIRE(w.family == Family::GROUP_SUM);
				REQUIRE(session.State() == Phase::COOLDOWN);
				REQUIRE(r.savings_ns <= double(r.elapsed_ns) + double(r.limits.observation_ns));
				REQUIRE(residents[j]->LiveSlots() == 0);
				REQUIRE(residents[j]->ReservedJitBytes() == 0);
			} else {
				REQUIRE(r.status == MaintenanceStatus::PUBLISHED);
				REQUIRE(session.State() == Phase::VERIFY);
			}
			REQUIRE(r.validation_rows > 0);
			auto &t = session.TrainingWindow();
			REQUIRE(t.pairs == w.pairs);
			if (w.family == Family::SCAN || w.family == Family::FILTER) {
				REQUIRE(r.selected->work.executions == w.pairs);
			}
			REQUIRE(t.native_ns > 0);
			REQUIRE(session.PreparationNs() >= r.elapsed_ns);
			std::printf("MIXED_TRAIN,%u,%llu,%llu,%llu,%llu,%llu\n", unsigned(w.family),
			            (unsigned long long)t.native_ns, (unsigned long long)t.specialized_ns,
			            (unsigned long long)session.PreparationNs(), (unsigned long long)r.selected->work.executions,
			            (unsigned long long)r.selected->work.eligible_rows);
			net -= int64_t(session.PreparationNs() + r.limits.observation_ns);
		}
	}
	idx_t bytes = 0;
	idx_t live = 0;
	for (auto &resident : residents) {
		live += resident->LiveSlots();
		bytes += resident->ReservedJitBytes();
	}
	REQUIRE(live >= 6);
	REQUIRE(bytes <= residents.size() * limits.max_resident_bytes.value());
	for (idx_t rep = 0; rep < 4; rep++) {
		for (idx_t j = 0; j < workloads.size(); j++) {
			auto &w = workloads[j];
			auto &session = *sessions[j];
			if (session.Publication().status == MaintenanceStatus::UNPROFITABLE) {
				REQUIRE_NO_FAIL(con.Query(w.hold));
				REQUIRE(session.Hits() == 0);
				continue;
			}
			auto before = session.Hits();
			auto &client = rep % 2 ? con : peer;
			session.SubmitOn(*client.context, [&]() -> unique_ptr<QueryResult> { return client.Query(w.hold); });
			std::printf("MIXED_HIT,%u,%llu,%llu\n", unsigned(w.family), (unsigned long long)rep,
			            (unsigned long long)(session.Hits() - before));
			std::fflush(stdout);
			CAPTURE(unsigned(w.family), rep, session.Hits(), before);
			REQUIRE(session.Hits() > before);
			if (rep % 2 == 0) {
				continue;
			}
			auto &window = session.LastWindow();
			net += int64_t(window.native_ns) - int64_t(window.specialized_ns);
			std::printf("MIXED_VERIFY,%u,%u,%llu,%llu,%llu\n", unsigned(w.family), unsigned(session.LastReview()),
			            (unsigned long long)window.native_ns, (unsigned long long)window.specialized_ns,
			            (unsigned long long)session.Hits());
			std::fflush(stdout);
		}
	}
	// An unrelated query drives two idle windows while a peer still holds the old code.
	int64_t control = 0;
	for (idx_t j = 0; j < workloads.size(); j++) {
		if (workloads[j].family != Family::RANK) {
			continue;
		}
		auto &session = *sessions[j];
		auto &catalog = *residents[j];
		auto &report = session.Publication();
		REQUIRE(session.State() == Phase::VERIFY);
		auto peer_lease = KernelCatalog::Get(*peer.context, Family::RANK)->AcquireSummary(report.version);
		REQUIRE(peer_lease);
		auto before = session.Hits();
		string unrelated = "SELECT sum(id) FROM events";
		REQUIRE_NO_FAIL(con.Query(unrelated));
		for (idx_t rep = 0; rep < 4; rep++) {
			auto &client = rep % 2 ? peer : con;
			session.SubmitOn(*client.context, [&]() -> unique_ptr<QueryResult> { return client.Query(unrelated); });
			REQUIRE(session.Hits() == before);
			if (rep % 2) {
				auto &win = session.LastWindow();
				control += int64_t(win.native_ns) - int64_t(win.specialized_ns);
				REQUIRE(session.LastReview() == (rep == 1 ? ReviewStatus::WATCH : ReviewStatus::RETIRED));
			}
		}
		REQUIRE(session.State() == Phase::COOLDOWN);
		REQUIRE_FALSE(catalog.AcquireSummary(report.version));
		REQUIRE(catalog.LiveSlots() == 1);
		REQUIRE(catalog.ReservedJitBytes() == report.reserved_jit_bytes);
		REQUIRE_FALSE(report.retention->Released());
		auto release = Clock::now();
		peer_lease.reset();
		net -= std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - release).count();
		REQUIRE(report.retention->Released());
		REQUIRE(catalog.LiveSlots() == 0);
		REQUIRE(catalog.ReservedJitBytes() == 0);
		for (idx_t k = 0; k < workloads.size(); k++) {
			if (j != k && sessions[k]->State() == Phase::VERIFY) {
				REQUIRE(residents[k]->LiveSlots() == 1);
			}
		}
		std::printf("MIXED_IDLE,%d,%lld,%llu\n", int(reverse), (long long)control, (unsigned long long)before);
	}
	auto start = Clock::now();
	sessions.clear();
	net -= std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	for (auto &resident : residents) {
		REQUIRE(resident->LiveSlots() == 0);
		REQUIRE(resident->ReservedJitBytes() == 0);
	}
	std::printf("MIXED_NET,%lld,%llu\n", (long long)net, (unsigned long long)bytes);
}
TEST_CASE("Self evolution observed maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection workload(db), driver(db);
	auto &context = *driver.context;
	REQUIRE_NO_FAIL(workload.Query("SET threads=1"));
	REQUIRE_NO_FAIL(workload.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(driver.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(workload.Query("CREATE TABLE events AS SELECT (hash(i*6+1)%2)::INT "
	                               "a,(hash(i*6+2)%2)::INT b,(hash(i*6+3)%2)::INT "
	                               "c,(hash(i*6+4)%2)::INT d,(hash(i*6+5)%2)::INT "
	                               "e,(hash(i*6+6)%2)::INT f FROM range(2000000) t(i)"));
	REQUIRE_NO_FAIL(workload.Query("CREATE TABLE small_events AS SELECT * FROM events LIMIT 16384"));
	REQUIRE_NO_FAIL(workload.Query("CREATE TABLE invalid_events AS SELECT "
	                               "NULLIF(a,1) AS a,b,c,d,e,f FROM events"));
	const string sql = "SELECT count(*) FROM events WHERE a=b AND c>d AND e<=f";
	auto execute = [&](const string &statement) {
		auto result = workload.Query(statement);
		REQUIRE_FALSE(result->HasError());
		auto chunk = result->Fetch();
		REQUIRE(chunk);
		return chunk->data[0].Values<int64_t>()[0].GetValue();
	};
	auto catalog = KernelCatalog::Get(context);
	auto expected = execute(sql);
	REQUIRE(catalog->RunMaintenance(context).status == MaintenanceStatus::COLD);
	FilterObservation::Enable(*workload.context);
	REQUIRE(execute(sql) == expected);
	auto single = catalog->RunMaintenance(context);
	REQUIRE(single.status == MaintenanceStatus::COLD);
	REQUIRE(single.observed_graphs == 1);
	REQUIRE(single.validation_rows == 0);
	for (int i = 0; i < 2; i++) {
		execute("SELECT count(*) FROM invalid_events WHERE a=b AND c>d AND e<=f");
	}
	auto ineligible = catalog->RunMaintenance(context);
	REQUIRE(ineligible.observed_graphs == 1);
	REQUIRE(ineligible.status == MaintenanceStatus::COLD);
	REQUIRE(ineligible.validation_rows == 0);

	const string unsupported = "SELECT count(*) FROM events WHERE a=b AND c=d AND e=f";
	execute(unsupported);
	execute(unsupported);
	auto rejected = catalog->RunMaintenance(context);
	REQUIRE(rejected.status == MaintenanceStatus::UNSUPPORTED);
	REQUIRE(rejected.rejected_graphs == 1);
	REQUIRE(rejected.validation_rows == 0);
	REQUIRE(catalog->LiveSlots() == 0);

	// Two eligible graphs, a frequent out-of-corpus graph and a non-lowerable
	// filter.
	for (int i = 0; i < 10; i++) {
		execute(unsupported);
	}
	for (int i = 0; i < 2; i++) {
		execute("SELECT count(*) FROM small_events WHERE a<b AND c>=d AND e=f");
	}
	execute("SELECT count(*) FROM events WHERE a<b");
	for (int i = 0; i < 8; i++) {
		REQUIRE(execute(sql) == expected);
	}
	FilterObservation::Disable(*workload.context);
	auto before = catalog->Capture();
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::COLD);
	auto report = catalog->RunMaintenance(context);
	REQUIRE(report.observed_graphs == 3);
	REQUIRE(report.rejected_graphs == 1);
	REQUIRE(report.unsupported_blocks > 0);
	REQUIRE(report.dropped == 0);
	REQUIRE(report.selected);
	auto &hot = *report.selected;
	auto &work = hot.work;
	REQUIRE(work.executions == 8);
	REQUIRE(work.rows == 16000000);
	REQUIRE(work.hits == 8 * idx_t(expected));
	REQUIRE(work.eligible_rows == work.rows);
	REQUIRE(work.eligible_ns > 0);
	REQUIRE(report.validation_rows == 4 * 64 * STANDARD_VECTOR_SIZE);
	REQUIRE_FALSE(before.Lookup(hot.graph));
	REQUIRE(catalog->RunMaintenance(context).status == MaintenanceStatus::COLD);
	std::printf("M52_REPORT,%d,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%.0f,%.0f,%.0f\n", int(report.status),
	            static_cast<unsigned long long>(hot.graph.Fingerprint()),
	            static_cast<unsigned long long>(work.executions), static_cast<unsigned long long>(work.rows),
	            static_cast<unsigned long long>(work.hits), static_cast<unsigned long long>(work.eligible_blocks),
	            static_cast<unsigned long long>(work.eligible_ns), static_cast<unsigned long long>(report.elapsed_ns),
	            static_cast<unsigned long long>(report.version), report.native_ns, report.fixed_ns, report.savings_ns);
	std::fflush(stdout);
	auto after = catalog->Capture();
	auto candidate = after.Lookup(hot.graph);
	if (report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE(report.savings_ns <= report.elapsed_ns);
		REQUIRE_FALSE(candidate);
		REQUIRE(catalog->LiveSlots() == 0);
		return;
	}
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	REQUIRE(report.savings_ns > report.elapsed_ns);
	REQUIRE(candidate);
	REQUIRE(candidate->version == report.version);
	REQUIRE(candidate->evidence.native_window.executions == 8);
	REQUIRE(candidate->evidence.native_window.eligible_ns == work.eligible_ns);
	FilterObservation::Enable(*workload.context);
	REQUIRE(execute(sql) == expected);
	REQUIRE(execute(sql) == expected);
	FilterObservation::Disable(*workload.context);
	auto reuse = catalog->RunMaintenance(context);
	REQUIRE(reuse.status == MaintenanceStatus::REUSED);
	REQUIRE(reuse.version == report.version);
	REQUIRE(reuse.validation_rows == 0);
	REQUIRE(reuse.selected->work.executions == 2);
	REQUIRE(candidate->evidence.native_window.executions == 8);
	catalog->Retire(false);
	REQUIRE_FALSE(catalog->Capture().Lookup(hot.graph));
	REQUIRE(after.Lookup(hot.graph) == candidate);
}

TEST_CASE("Self evolution projection forecast", "[.][selfevol]") {
	ReuseForecast forecast;
	forecast.SetWindow(4, 1000, 2);
	REQUIRE(forecast.reuses == 2);
	REQUIRE(forecast.MaximumSavings() == 500);
	REQUIRE(forecast.Estimate(0.5) == 250);
	REQUIRE(forecast.RequiredReuses(250).value() == 3);
	REQUIRE(forecast.RequiredReuses(249).value() == 2);
	forecast.SetWindow(4, 1000, 100);
	REQUIRE(forecast.reuses == 4);
	REQUIRE(forecast.Estimate(-0.25) == -250);
	REQUIRE_FALSE(forecast.RequiredReuses(1));
}

TEST_CASE("Self evolution independent peer forecast", "[.][selfevol]") {
	ReuseForecast forecast;
	forecast.SetWindow(2, 1000, 2);
	REQUIRE(forecast.GuardSavings(300, 3, 40, 100) == 240);
	REQUIRE(forecast.RequiredReuses(240).value() == 3);
	REQUIRE(forecast.GuardSavings(300, 2, 40, 100) == 100);
	REQUIRE(forecast.GuardSavings(90, 10, 40, 100) == 90);
	REQUIRE(forecast.GuardSavings(300, 0, 40, 100) <= 100);
	REQUIRE(forecast.GuardSavings(300, 10, 0, 100) == 0);
	REQUIRE(forecast.GuardSavings(300, std::numeric_limits<double>::quiet_NaN(), 40, 100) == 0);
}

TEST_CASE("Self evolution projection layout forecast", "[.][selfevol]") {
	MaintenanceReport report;
	auto &forecast = report.forecast;
	forecast.SetWindow(4, 1200, 2);
	forecast.layouts[0] = {80, 800};
	forecast.layouts[1] = {20, 400};
	REQUIRE(report.LayoutSavings(0, 0).value() == 0);
	REQUIRE_FALSE(report.LayoutSavings(1, 0));
	report.diagnostic.calibration = {{{100, 25}, {100, 50}, {100, 125}, {100, 80}}};
	REQUIRE(report.EstimateProjection(-0.25) == 150);
	REQUIRE(report.conservative_ns == -150);
	REQUIRE(forecast.RequiredReuses(150).value() == 3);
	REQUIRE(report.LayoutSavings(40, 0).value() == 200);
	REQUIRE(report.LayoutSavings(0, 10).value() == -50);
	REQUIRE(report.LayoutSavings(20, 5).value() == 75);
	REQUIRE_FALSE(report.LayoutSavings(41, 0));
	REQUIRE_FALSE(report.LayoutSavings(0, 11));
	forecast.SetWindow(4, 1200, 4);
	REQUIRE_FALSE(report.LayoutSavings(1, 0));
	forecast.layouts[0] = {80, 800};
	REQUIRE(report.EstimateProjection(-0.25) == -300);
	REQUIRE(report.LayoutSavings(80, 0).value() == 400);
	REQUIRE_FALSE(report.LayoutSavings(0, 1));
	forecast.SetWindow(4, 1200, 0);
	forecast.layouts[0] = {80, 800};
	REQUIRE_FALSE(report.LayoutSavings(1, 0));
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution training memory", "[.][selfevol]") {
	using Cycle = AutomaticMaintenance;
	MaintenanceLimits limits;
	const idx_t available = 4000000000ULL;
	REQUIRE(Cycle::TrainingMemoryLimit(Cycle::Family::TEXT_ORDER, available, limits) == available);
	limits.max_worker_rss = 2ULL << 30;
	for (auto mode : {Cycle::Family::TEXT_ORDER, Cycle::Family::BYTE_BUCKET, Cycle::Family::WIDE_PAIR,
	                  Cycle::Family::TAIL_HEAP, Cycle::Family::MIXED_RADIX, Cycle::Family::ORDERED_BIN,
	                  Cycle::Family::NULL_SLICE, Cycle::Family::COMPACT_PREFIX, Cycle::Family::REVERSE_BIN}) {
		REQUIRE(Cycle::TrainingMemoryLimit(mode, available, limits) == (1ULL << 30));
		REQUIRE(Cycle::TrainingMemoryLimit(mode, 128ULL << 20, limits) == (128ULL << 20));
	}
	REQUIRE(Cycle::TrainingMemoryLimit(Cycle::Family::SCAN, available, limits) == available);
}
TEST_CASE("Self evolution quarter admission", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE dates AS SELECT DATE '1969-01-01'+(i%20000)::INTEGER d FROM range(4000000) t(i)"));
	auto publish = [&](idx_t cap, MaintenanceLimits limits) {
		ProjectionObservation::Enable(ctx, 4096);
		for (idx_t i = 0; i < 2; i++) {
			REQUIRE_NO_FAIL(con.Query("SELECT min(date_trunc('quarter',d)) FROM dates"));
		}
		ProjectionObservation::Disable(ctx);
		return catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION, cap, limits);
	};
	auto cold = publish(0, {});
	REQUIRE(cold.status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE(cold.compilation_ns == 0);
	MaintenanceLimits limits;
	limits.observation_ns = UINT64_MAX;
	auto costly = publish(2, limits);
	REQUIRE(costly.status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE(costly.compilation_ns == 0);
	limits.observation_ns = 0;
	limits.lifetime_ns = 60000000000ULL;
	limits.max_byte_seconds = 1;
	auto denied = publish(2, limits);
	for (idx_t mode = 0; mode < 4; mode++) {
		MaintenanceLimits budget;
		if (mode == 0) {
			budget.max_worker_cpu_ns = 1;
		} else if (mode == 1) {
			budget.max_worker_rss = 1;
		} else if (mode == 2) {
			budget.max_wall_ns = 1;
		} else {
			budget.max_resident_bytes = 1;
		}
		auto refused = publish(2, budget);
		REQUIRE(refused.status == MaintenanceStatus::RESOURCE_LIMIT);
		REQUIRE(refused.worker_cpu_ns > 0);
		REQUIRE(catalog->ReservedJitBytes() == 0);
	}
	REQUIRE(denied.status == MaintenanceStatus::RESOURCE_LIMIT);
	REQUIRE(denied.validation_rows == 4 * STANDARD_VECTOR_SIZE);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	auto live = publish(2, {});
	REQUIRE(live.status == MaintenanceStatus::PUBLISHED);
	auto graph = ProjectionPrograms::Quarter();
	auto lease = catalog->AcquireProjection(graph);
	REQUIRE(lease);
	REQUIRE_FALSE(catalog->AcquireProjection(ProjectionPrograms::Month()));
	REQUIRE(catalog->Review(live, {1, 2, 200, 100, 10}) == ReviewStatus::KEPT);
	REQUIRE(catalog->Review(live, {2, 2, 100, 200, 10}) == ReviewStatus::WATCH);
	REQUIRE(catalog->Review(live, {3, 2, 100, 200, 10}) == ReviewStatus::RETIRED);
	REQUIRE_FALSE(catalog->AcquireProjection(graph));
	REQUIRE(catalog->ReservedJitBytes() == live.reserved_jit_bytes);
	lease.reset();
	REQUIRE(live.retention->Released());
	REQUIRE(catalog->ReservedJitBytes() == 0);
}

#endif

TEST_CASE("Self evolution publication review", "[.][selfevol]") {
	DuckDB db(nullptr), other(nullptr);
	Connection con(db), peer(other);
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(
	    con.Query("CREATE TABLE dates AS SELECT DATE '1969-01-01'+(i%20000)::INTEGER d FROM range(4000000) t(i)"));
	auto graph = ProjectionPrograms::Month();
	auto publish = [&](MaintenanceLimits limits) {
		ProjectionObservation::Enable(ctx, 4096);
		for (idx_t i = 0; i < 2; i++) {
			REQUIRE_NO_FAIL(con.Query("SELECT min(date_trunc('month',d)) FROM dates"));
		}
		ProjectionObservation::Disable(ctx);
		return catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION, std::nullopt, limits);
	};
	MaintenanceLimits limits;
	limits.max_byte_seconds = 1;
	REQUIRE(catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION, std::nullopt, limits).status ==
	        MaintenanceStatus::RESOURCE_LIMIT);
#ifdef SELFEVOL_JITLINK_BUDGET
	limits.lifetime_ns = 1000000000;
#else
	limits.max_byte_seconds.reset();
	limits.max_wall_ns = 1;
#endif
	auto denied = publish(limits);
	REQUIRE(denied.status == MaintenanceStatus::RESOURCE_LIMIT);
#ifdef SELFEVOL_JITLINK_BUDGET
	REQUIRE(denied.projected_byte_seconds.value() == denied.reserved_jit_bytes);
#else
	REQUIRE(denied.elapsed_ns > 1);
	limits.max_wall_ns.reset();
#endif
	REQUIRE_FALSE(denied.retention);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	limits.lifetime_ns = 1;
	auto short_lived = publish(limits);
	REQUIRE(short_lived.status == MaintenanceStatus::PUBLISHED);
	while (short_lived.retention->ElapsedNs() < 1) {
		std::this_thread::yield();
	}
	REQUIRE_FALSE(catalog->AcquireProjection(graph));
	REQUIRE(short_lived.retention->Released());

	limits.lifetime_ns = 60000000000ULL;
#ifdef SELFEVOL_JITLINK_BUDGET
	limits.max_byte_seconds = 60ULL << 20;
#endif
	auto live = publish(limits);
	REQUIRE(live.status == MaintenanceStatus::PUBLISHED);
	auto lease = catalog->AcquireProjection(graph);
	REQUIRE(lease);
	KernelReview mismatch {1, 0, 0, 0, 0, false};
	REQUIRE(KernelCatalog::Get(*peer.context)->Review(live, mismatch) == ReviewStatus::STALE);
	REQUIRE(catalog->Review(short_lived, mismatch) == ReviewStatus::STALE);
	auto wrong = live;
	wrong.version++;
	REQUIRE(catalog->Review(wrong, mismatch) == ReviewStatus::STALE);
	REQUIRE(catalog->Review(live, {1, 1, 100, 150, 5}) == ReviewStatus::INVALID);
	REQUIRE(catalog->Review(live, {1, 2, 100, 150, 5}) == ReviewStatus::WATCH);
	REQUIRE(catalog->Review(live, {1, 2, 100, 150, 5}) == ReviewStatus::STALE);
	REQUIRE(catalog->Review(live, {2, 2, 100, 105, 5}) == ReviewStatus::KEPT);
	REQUIRE(catalog->Review(live, {3, 2, 100, 150, 5}) == ReviewStatus::WATCH);
	REQUIRE(catalog->Review(live, {4, 2, 100, 120, 5}) == ReviewStatus::RETIRED);
	REQUIRE_FALSE(catalog->AcquireProjection(graph));
	REQUIRE(catalog->ReservedJitBytes() == live.reserved_jit_bytes);
	REQUIRE(catalog->LiveSlots() == 1);
	DataChunk input;
	input.Initialize(ctx, {LogicalType::DATE});
	input.data[0].Append(Value::DATE(date_t(1)));
	input.CheckCardinality(1);
	Vector output(LogicalType::TIMESTAMP);
	REQUIRE(lease->TryProject(input, {0}, output));
	lease.reset();
	REQUIRE(live.retention->Released());
	REQUIRE(catalog->ReservedJitBytes() == 0);

	auto idle = publish(limits);
	REQUIRE(idle.status == MaintenanceStatus::PUBLISHED);
	lease = catalog->AcquireProjection(graph);
	REQUIRE(lease);
	REQUIRE(catalog->Review(idle, {1, 0, 1, 0, 0}) == ReviewStatus::INVALID);
	REQUIRE(catalog->Review(idle, {1, 0, 0, 0, 0}) == ReviewStatus::WATCH);
	REQUIRE(catalog->Review(idle, {2, 0, 0, 0, 0}) == ReviewStatus::RETIRED);
	REQUIRE(catalog->Review(idle, mismatch) == ReviewStatus::QUARANTINED);
	REQUIRE_THROWS(lease->TryProject(input, {0}, output));
	REQUIRE(catalog->RunMaintenance(ctx).status == MaintenanceStatus::INVALID);
	lease.reset();
	REQUIRE(idle.retention->Released());
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->ReservedJitBytes() == 0);
}

TEST_CASE("Self evolution integer and date maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE events AS SELECT i::INTEGER x,DATE '1969-01-01'+(i%20000)::INTEGER a,"
	                          "DATE '1970-01-01'-(i%365)::INTEGER b FROM range(2000000) t(i)"));
	for (bool dates : {false, true}) {
		auto graph = dates ? ProjectionPrograms::DateDifference() : ProjectionPrograms::Widen();
		string sql = dates ? "SELECT min(a-b) FROM events" : "SELECT min(x::BIGINT) FROM events";
		ProjectionObservation::Enable(ctx, 4096);
		REQUIRE_NO_FAIL(con.Query(sql));
		REQUIRE_NO_FAIL(con.Query(sql));
		ProjectionObservation::Disable(ctx);
		auto report = catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION, 1);
		REQUIRE(report.selected);
		REQUIRE(report.selected->graph.Matches(graph));
		REQUIRE(report.forecast.reuses == 1);
		REQUIRE(report.validation_rows == 4 * STANDARD_VECTOR_SIZE);
		REQUIRE((report.status == MaintenanceStatus::UNPROFITABLE || report.status == MaintenanceStatus::PUBLISHED));
		if (report.status == MaintenanceStatus::PUBLISHED) {
			REQUIRE(catalog->AcquireProjection(graph));
			catalog->Retire(false);
		}
		REQUIRE(catalog->LiveSlots() == 0);
		REQUIRE(catalog->ReservedJitBytes() == 0);
	}
}

TEST_CASE("Self evolution projection maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE monthly AS SELECT DATE '1969-01-01'+(i%20000)::INTEGER d "
	                          "FROM range(4000000) t(i)"));
	auto catalog = KernelCatalog::Get(ctx);
	auto observe = [&](const string &sql) {
		ProjectionObservation::Enable(ctx, 4096);
		REQUIRE_NO_FAIL(con.Query(sql));
		REQUIRE_NO_FAIL(con.Query(sql));
		ProjectionObservation::Disable(ctx);
		return catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION);
	};
	auto small = observe("SELECT date_trunc('month',d) FROM (SELECT d FROM monthly LIMIT 5)");
	REQUIRE(small.status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE(catalog->LiveSlots() == 0);
	const string sql = "SELECT min(date_trunc('month',d)) FROM monthly";
	ProjectionObservation::Enable(ctx, 4096);
	REQUIRE_NO_FAIL(con.Query(sql));
	REQUIRE_NO_FAIL(con.Query(sql));
	ProjectionObservation::Disable(ctx);
	auto skipped = catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION, 0);
	REQUIRE(skipped.status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE(skipped.compilation_ns == 0);
	REQUIRE_FALSE(skipped.retention);
	auto report = observe(sql);
	REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
	REQUIRE(report.validation_ns > 0);
	REQUIRE(report.calibration_ns > 0);
	REQUIRE(report.validation_ns + report.calibration_ns <= report.evaluation_ns);
	REQUIRE(report.forecast.reuses == 2);
	REQUIRE(report.forecast.RequiredReuses(report.elapsed_ns).value() <= 2);
	REQUIRE(report.diagnostic.adapt_ns > 0);
	REQUIRE(report.diagnostic.validity_ns > 0);
	REQUIRE(report.diagnostic.compute_store_ns > 0);
	REQUIRE(report.retention);
	REQUIRE_FALSE(report.retention->Released());
	REQUIRE(report.validation_rows > 0);
	REQUIRE(report.compilation_ns > 0);
	REQUIRE(report.evaluation_ns > 0);
	REQUIRE(report.elapsed_ns >= report.compilation_ns + report.evaluation_ns);
	REQUIRE(report.savings_ns > report.elapsed_ns);
#ifdef SELFEVOL_JITLINK_BUDGET
	REQUIRE(report.worker_peak_rss > 0);
	REQUIRE(report.reserved_jit_bytes == catalog->ReservedJitBytes());
	std::printf("I4_BUDGET,%llu,%llu,%llu,%llu\n", (unsigned long long)report.worker_peak_rss,
	            (unsigned long long)report.reserved_jit_bytes, (unsigned long long)report.compilation_ns,
	            (unsigned long long)report.elapsed_ns);
#endif
	auto graph = ProjectionPrograms::Month();
	auto lease = catalog->AcquireProjection(graph);
	REQUIRE(lease);
	REQUIRE_FALSE(catalog->AcquireProjection(ProjectionPrograms::Product()));
	REQUIRE_FALSE(catalog->Capture().Lookup(graph));
	REQUIRE(observe(sql).status == MaintenanceStatus::REUSED);
	auto expected = con.Query(sql);
	ProjectionExperiment::Enable(ctx, lease);
	ProjectionObservation::Enable(ctx, 16);
	auto result = con.Query(sql);
	REQUIRE(expected->Equals(*result));
	auto window = ProjectionObservation::Take(ctx);
	REQUIRE(window.entries.size() == 1);
	REQUIRE(window.entries[0].specialized_rows == 4000000);
	ProjectionObservation::Disable(ctx);
	catalog->Retire(false);
	REQUIRE_FALSE(catalog->AcquireProjection(graph));
	REQUIRE(catalog->LiveSlots() == 1);
	REQUIRE_NO_FAIL(con.Query(sql));
	catalog->Retire(true);
	REQUIRE(con.Query(sql)->HasError());
	ProjectionExperiment::Disable(ctx);
	REQUIRE_FALSE(report.retention->Released());
	lease.reset();
	REQUIRE(report.retention->Released());
	REQUIRE(report.retention->ElapsedNs() > 0);
	auto held = report.retention->ElapsedNs();
	REQUIRE(report.retention->ElapsedNs() == held);
	std::printf("I4_COST,%llu,%llu,%llu,%llu,%llu,%.0f,%llu,%llu,%.3f\n", (unsigned long long)report.validation_ns,
	            (unsigned long long)report.calibration_ns, (unsigned long long)report.diagnostic.adapt_ns,
	            (unsigned long long)report.diagnostic.validity_ns,
	            (unsigned long long)report.diagnostic.compute_store_ns, report.forecast.saved_per_query_ns,
	            (unsigned long long)report.forecast.RequiredReuses(report.elapsed_ns).value(), (unsigned long long)held,
	            report.retention->ByteSeconds().value_or(-1));
	std::fflush(stdout);
#ifdef SELFEVOL_JITLINK_BUDGET
	REQUIRE(report.retention->ByteSeconds().value() == double(report.reserved_jit_bytes) * double(held) / 1e9);
	REQUIRE(catalog->ReservedJitBytes() == 0);
#else
	REQUIRE_FALSE(report.retention->ByteSeconds());
#endif
	REQUIRE(catalog->LiveSlots() == 0);
}

TEST_CASE("Self evolution product maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	auto &ctx = *con.context;
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(con.Query("CREATE TABLE products AS SELECT i a,(i%101)::DOUBLE b FROM range(1000000) t(i)"));
	auto catalog = KernelCatalog::Get(ctx);
	ProjectionObservation::Enable(ctx, 1024);
	const string sql = "SELECT sum(a*b) FROM products";
	for (idx_t i = 0; i < 2; i++) {
		REQUIRE_NO_FAIL(con.Query(sql));
	}
	ProjectionObservation::Disable(ctx);
	auto report = catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION);
	REQUIRE(report.validation_rows == STANDARD_VECTOR_SIZE * 4);
	for (auto &sample : report.diagnostic.calibration) {
		REQUIRE(sample.native_ns > 0);
		REQUIRE(sample.fixed_ns > 0);
		std::printf("PRODUCT_CAL,%.0f,%.0f\n", sample.native_ns, sample.fixed_ns);
	}
	std::printf("PRODUCT_GATE,%.0f,%llu,%.0f\n", report.forecast.MaximumSavings(),
	            (unsigned long long)report.elapsed_ns, report.savings_ns);
	std::fflush(stdout);
	REQUIRE(report.compilation_ns > 0);
	REQUIRE(report.evaluation_ns > 0);
	REQUIRE(catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION).status == MaintenanceStatus::COLD);
	if (report.savings_ns <= report.elapsed_ns) {
		REQUIRE(report.status == MaintenanceStatus::UNPROFITABLE);
		REQUIRE(catalog->LiveSlots() == 0);
	} else {
		REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
		REQUIRE(catalog->AcquireProjection(ProjectionPrograms::Product()));
		catalog->Retire(false);
		REQUIRE(catalog->LiveSlots() == 0);
	}
}

TEST_CASE("Self evolution projection shutdown", "[.][selfevol]") {
	shared_ptr<KernelCatalog> retained;
	shared_ptr<const ProjectionKernel> lease;
	auto graph = ProjectionPrograms::Month();
	{
		DuckDB db(nullptr);
		Connection con(db);
		auto &ctx = *con.context;
		retained = KernelCatalog::Get(ctx);
		REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
		REQUIRE_NO_FAIL(con.Query("CREATE TABLE dates AS SELECT DATE '2001-01-01'+(i%5000)::INTEGER d "
		                          "FROM range(4000000) t(i)"));
		ProjectionObservation::Enable(ctx, 4096);
		for (idx_t i = 0; i < 3; i++) {
			REQUIRE_NO_FAIL(con.Query("SELECT min(date_trunc('month',d)) FROM dates"));
		}
		ProjectionObservation::Disable(ctx);
		auto report = retained->RunMaintenance(ctx, MaintenanceSource::PROJECTION);
		REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
		lease = retained->AcquireProjection(graph);
		REQUIRE(lease);
	}
	REQUIRE_FALSE(retained->AcquireProjection(graph));
	REQUIRE(retained->LiveSlots() == 1);
#ifdef SELFEVOL_JITLINK_BUDGET
	REQUIRE(retained->ReservedJitBytes() > 0);
#endif
	DataChunk input;
	Vector output(LogicalType::TIMESTAMP);
	REQUIRE_THROWS_WITH(lease->TryProject(input, {0}, output), Catch::Contains("Quarantined projection version"));
	lease.reset();
	REQUIRE(retained->LiveSlots() == 0);
	REQUIRE(retained->ReservedJitBytes() == 0);
}

TEST_CASE("Self evolution maintenance contention", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection workload(db), driver(db);
	auto &ctx = *workload.context;
	auto catalog = KernelCatalog::Get(ctx);
	REQUIRE_NO_FAIL(workload.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(workload.Query("CREATE TABLE items AS SELECT i a,(i%19)::DOUBLE b FROM range(200000) t(i)"));
	ProjectionObservation::Enable(ctx, 256);
	auto observe = [&] {
		for (idx_t i = 0; i < 2; i++) {
			REQUIRE_NO_FAIL(workload.Query("SELECT sum(a*b) FROM items"));
		}
	};
	observe();
	std::future<MaintenanceReport> task;
	// Hold the reference binder's context until the competing request and retirement finish.
	driver.context->RunFunctionInTransaction([&] {
		task = std::async(std::launch::async,
		                  [&] { return catalog->RunMaintenance(*driver.context, MaintenanceSource::PROJECTION); });
		auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!catalog->LiveSlots() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::yield();
		}
		REQUIRE(catalog->LiveSlots() == 1);
		observe();
		REQUIRE(catalog->RunMaintenance(ctx, MaintenanceSource::PROJECTION).status == MaintenanceStatus::BUSY);
		catalog->Retire(false);
	});
	REQUIRE(task.get().status == MaintenanceStatus::CANCELLED);
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE_FALSE(catalog->AcquireProjection(ProjectionPrograms::Product()));
	auto next = ProjectionObservation::Take(ctx);
	REQUIRE(next.entries.size() == 1);
	REQUIRE(next.entries.front().work.executions == 2);
	ProjectionObservation::Disable(ctx);
}

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution contrast lifetime", "[.][selfevol]") {
	auto budget = make_shared_ptr<JitPageBudget>(1 << 20);
	REQUIRE_FALSE(budget->ContrastBatch());
	double gain = 0;
	{
		auto plain = JitPageBudget::BeginBatch(budget);
		REQUIRE_FALSE(budget->ContrastBatch());
	}
	{
		auto batch = JitPageBudget::BeginBatch(budget, true);
		REQUIRE(budget->ContrastBatch());
		JitPageBudget::StoreContrast(*batch, 2, 0.25);
		JitPageBudget::StoreContrast(*batch, 3, -0.5);
		REQUIRE_FALSE(JitPageBudget::TakeContrast(*batch, 4, gain));
		REQUIRE(JitPageBudget::TakeContrast(*batch, 2, gain));
		REQUIRE(gain == 0.25);
		REQUIRE_FALSE(JitPageBudget::TakeContrast(*batch, 2, gain));
		REQUIRE(JitPageBudget::TakeContrast(*batch, 3, gain));
		REQUIRE(gain == -0.5);
		JitPageBudget::StoreContrast(*batch, 4, 0.5);
	}
	REQUIRE(budget->reserved == 0);
	auto next = JitPageBudget::BeginBatch(budget, true);
	REQUIRE_FALSE(JitPageBudget::TakeContrast(*next, 4, gain));
}
TEST_CASE("Self evolution isolated reuse", "[.][selfevol]") {
	using namespace duckdb::selfevol::llvm_backend;
	auto small = make_shared_ptr<JitPageBudget>(4096);
	REQUIRE_THROWS(JitPageBudget::BeginBatch(small));
	REQUIRE(small->reserved == 0);
	auto budget = make_shared_ptr<JitPageBudget>(1 << 20);
	auto batch = JitPageBudget::BeginBatch(budget);
	REQUIRE_THROWS(JitPageBudget::BeginBatch(budget));
	auto bytes = budget->reserved.load();
	REQUIRE(bytes > 0);
	auto compile = [&] {
		auto owner = make_uniq<JitOwner>(budget);
		CompileKernel<ProjectionEmitter>(*owner, SuboperatorType::MULTIPLY_DOUBLE);
		REQUIRE(owner->Lookup("project") != 0);
		return owner;
	};
	compile();
	REQUIRE(budget->reserved == bytes);
	auto first = compile();
	REQUIRE(budget->compilations == 1);
	REQUIRE(budget->image_hits == 1);
	auto second = compile();
	REQUIRE(first->Lookup("project") != second->Lookup("project"));
	REQUIRE(budget->compilations == 2);
	first.reset();
	second.reset();
	{
		JitOwner other(budget);
		CompileKernel<ProjectionEmitter>(other, SuboperatorType::MULTIPLY_DOUBLE);
		REQUIRE(budget->image_hits == 2);
	}
	REQUIRE(budget->reserved == bytes);
	{
		JitOwner incompatible(budget);
		CompileKernel<ProjectionEmitter>(incompatible, SuboperatorType::INTEGER_TO_BIGINT);
		REQUIRE(budget->compilations == 3);
		REQUIRE(budget->image_hits == 2);
	}
	compile();
	REQUIRE(budget->compilations == 3);
	REQUIRE(budget->image_hits == 3);
	{
		JitOwner third(budget);
		CompileKernel<ProjectionEmitter>(third, SuboperatorType::DATE_DIFFERENCE);
		REQUIRE(budget->compilations == 4);
	}
	{
		JitOwner retained(budget);
		CompileKernel<ProjectionEmitter>(retained, SuboperatorType::INTEGER_TO_BIGINT);
		REQUIRE(budget->image_hits == 4);
	}
	compile();
	REQUIRE(budget->compilations == 5);
	REQUIRE(budget->reserved == bytes);
	batch.reset();
	REQUIRE(budget->reserved == 0);
	compile();
	REQUIRE(budget->compilations == 6);
	{
		auto active = compile();
		auto address = active->Lookup("project");
		JitPageReservation pressure(budget);
		auto spare = budget->limit - budget->reserved.load();
		REQUIRE(pressure.Reserve(spare));
		JitOwner denied(budget);
		REQUIRE_THROWS(CompileKernel<ProjectionEmitter>(denied, SuboperatorType::INTEGER_TO_BIGINT));
		REQUIRE(budget->reserved == budget->limit);
		REQUIRE(active->Lookup("project") == address);
		pressure.Release(spare);
		compile();
	}
	REQUIRE(budget->reserved == 0);
}

TEST_CASE("Self evolution YihuDB filter preparation", "[.][selfevol]") {
	auto root = std::getenv("YIHUDB_COVERAGE_ROOT");
	if (!root) {
		return;
	}
	DuckDB db(nullptr);
	Connection con(db), peer(db);
	SetupYihuDB(con, root);
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	REQUIRE_NO_FAIL(peer.Query("SET debug_enable_cbo=false"));
	auto &ctx = *con.context;
	auto catalog = KernelCatalog::Get(ctx);
	using Clock = std::chrono::steady_clock;
	auto elapsed = [](Clock::time_point start) {
		return std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
	};
	const bool cache = std::getenv("YIHUDB_COMPILATION_BATCH") != nullptr;
	const bool reverse = std::getenv("YIHUDB_REVERSE") != nullptr;
	auto begin = Clock::now();
	const bool incremental = std::getenv("YIHUDB_INCREMENTAL_CALIBRATION") != nullptr;
	auto batch = cache ? catalog->BeginCompilationBatch(incremental) : nullptr;
	auto setup = elapsed(begin);
	auto held = catalog->ReservedJitBytes();
	auto train = YihuDBQuery(root, "Q267");
	auto hold = YihuDBQuery(root, "Q268");
	const bool alternate = std::getenv("YIHUDB_ALTERNATE_TRAINING") != nullptr;
	auto control = "SELECT sum(id) FROM test.city";
	REQUIRE_NO_FAIL(con.Query(train));
	REQUIRE_NO_FAIL(peer.Query(hold));
	REQUIRE_NO_FAIL(peer.Query(control));
	for (idx_t k = 0; k < 4; k++) {
		if (alternate && k) {
			std::swap(train, hold);
		}
		FilterObservation::Enable(ctx);
		for (idx_t j = 0; j < 4; j++) {
			REQUIRE_NO_FAIL(con.Query(train));
		}
		FilterObservation::Disable(ctx);
		begin = Clock::now();
		auto report = catalog->RunMaintenance(ctx);
		auto prep = elapsed(begin);
		REQUIRE(report.status == MaintenanceStatus::PUBLISHED);
		REQUIRE(report.selected);
		REQUIRE(report.selected->work.eligible_rows == 400000000);
		REQUIRE(report.validation_rows > 0);
		REQUIRE(report.version == 2 * k + 1);
		if (incremental && alternate && cache) {
			const idx_t contrast = 4 * 4 * 32 * 3 * STANDARD_VECTOR_SIZE;
			const idx_t model_rows = 2 * 2 * 32 * (2 * SetCostModel::SHORT_ROWS + 3 * STANDARD_VECTOR_SIZE);
			REQUIRE(report.validation_rows == model_rows + (k >= 2 ? 1 : 2) * contrast);
		}
		if (alternate) {
			REQUIRE((report.worker_cpu_ns == 0) == (cache && k >= 2));
			REQUIRE((report.worker_peak_rss == 0) == (cache && k >= 2));
		}
		const bool smaller = alternate && k % 2;
		if (smaller) {
			auto before = catalog->ExecutedRows(report);
			auto expected = peer.Query(hold);
			KernelCatalog::EnableExperiment(*peer.context);
			auto actual = peer.Query(hold);
			FilterExperiment::Disable(*peer.context);
			REQUIRE_FALSE(expected->HasError());
			REQUIRE_FALSE(actual->HasError());
			REQUIRE(expected->Equals(*actual));
			REQUIRE(catalog->ExecutedRows(report) == before);
		}
		for (bool cold : {false, true}) {
			auto sql = cold ? control : smaller ? YihuDBQuery(root, "Q269") : hold;
			auto before = catalog->ExecutedRows(report);
			unique_ptr<QueryResult> results[2];
			int64_t times[2];
			for (idx_t pos = 0; pos < 2; pos++) {
				auto arm = pos ^ reverse ^ (k % 2);
				begin = Clock::now();
				if (arm) {
					KernelCatalog::EnableExperiment(*peer.context);
				}
				results[arm] = peer.Query(sql);
				if (arm) {
					FilterExperiment::Disable(*peer.context);
				}
				times[arm] = elapsed(begin);
				REQUIRE_FALSE(results[arm]->HasError());
			}
			REQUIRE(results[0]->Equals(*results[1]));
			auto hits = catalog->ExecutedRows(report) - before;
			if (smaller && !cold) {
				REQUIRE(hits > 0);
				REQUIRE(hits <= 100000000);
			} else {
				REQUIRE(hits == (cold ? 0 : 100000000));
			}
			std::printf("PREP_HOLD,%u,%lld,%lld,%llu\n", unsigned(cold), (long long)times[0], (long long)times[1],
			            (unsigned long long)hits);
		}
		begin = Clock::now();
		catalog->Retire(false);
		auto retire = elapsed(begin);
		REQUIRE(report.retention->Released());
		REQUIRE(catalog->LiveSlots() == 0);
		REQUIRE(catalog->ReservedJitBytes() == held);
		std::printf("PREP_CYCLE,%llu,%lld,%lld,%llu,%llu,%llu,%llu\n", (unsigned long long)report.version,
		            (long long)prep, (long long)retire, (unsigned long long)report.compilation_ns,
		            (unsigned long long)report.calibration_ns, (unsigned long long)report.worker_cpu_ns,
		            (unsigned long long)report.validation_rows);
	}
	begin = Clock::now();
	batch.reset();
	auto release = elapsed(begin);
	REQUIRE(catalog->ReservedJitBytes() == 0);
	std::printf("PREP_BATCH,%lld,%lld,%llu\n", (long long)setup, (long long)release, (unsigned long long)held);
}

TEST_CASE("Self evolution isolated link", "[.][selfevol]") {
	using namespace duckdb::selfevol::llvm_backend;
	const uint32_t page = getpagesize();
	auto budget = make_shared_ptr<JitPageBudget>(1 << 20);
	{
		JitOwner owner(budget);
		REQUIRE(owner.jit == nullptr);
		CompileKernel<ProjectionEmitter>(owner, SuboperatorType::MULTIPLY_DOUBLE);
		REQUIRE(owner.jit == nullptr);
		REQUIRE(budget->reserved == owner.image.size);
		REQUIRE(owner.mapping.capacity == owner.image.size);
		auto address = owner.Lookup("project");
		REQUIRE(address >= owner.mapping.address);
		REQUIRE(address < owner.mapping.address + owner.image.executable);
		REQUIRE_THROWS(owner.Lookup("aggregate_batch"));
		REQUIRE_THROWS(CompileKernel<ProjectionEmitter>(owner, SuboperatorType::MULTIPLY_DOUBLE));

		std::ifstream maps("/proc/self/maps");
		string line;
		bool found = false;
		while (std::getline(maps, line)) {
			uint64_t begin, end;
			char permissions[5] {};
			if (std::sscanf(line.c_str(), "%" SCNx64 "-%" SCNx64 " %4s", &begin, &end, permissions) == 3 &&
			    address >= begin && address < end) {
				REQUIRE(string(permissions) == "r-xp");
				found = true;
				break;
			}
		}
		REQUIRE(found);
	}
	REQUIRE(budget->reserved == 0);

	LinkedImage image;
	image.size = page * 2;
	image.executable = page;
	REQUIRE_FALSE(image.Valid(image.size, page));
	image.entries[0] = 1;
	REQUIRE(image.Valid(image.size, page));
	REQUIRE_FALSE(image.Valid(page, page));
	image.entries[0] = page + 1;
	REQUIRE_FALSE(image.Valid(image.size, page));
	image.entries[0] = 1;
	image.executable--;
	REQUIRE_FALSE(image.Valid(image.size, page));
}

TEST_CASE("Self evolution isolated projection request", "[.][selfevol]") {
	for (auto graph : {ProjectionPrograms::Product(), ProjectionPrograms::Month()}) {
		auto denied = make_shared_ptr<JitPageBudget>(1 << 20, 512ULL << 20, 0);
		REQUIRE_THROWS_WITH(CompileProjection(graph, denied), Catch::Contains("transfer"));
		REQUIRE(denied->reserved == 0);
		REQUIRE(denied->last_worker_rss == 0);
		auto bounded = make_shared_ptr<JitPageBudget>(1 << 20, 512ULL << 20, 1);
		auto code = CompileProjection(graph, bounded);
		REQUIRE(code->Graph().Matches(graph));
		REQUIRE(bounded->last_worker_rss > 0);
		REQUIRE(bounded->reserved > 0);
		code.reset();
		REQUIRE(bounded->reserved == 0);
	}
}

TEST_CASE("Self evolution JIT page admission", "[.][selfevol]") {
	auto tiny = make_shared_ptr<JitPageBudget>(1024 * 1024, 1);
	REQUIRE_THROWS_WITH(CompileProjection(ProjectionPrograms::Product(), tiny), Catch::Contains("compiler budget"));
	REQUIRE(tiny->reserved == 0);
	auto budget = make_shared_ptr<JitPageBudget>(1);
	REQUIRE_THROWS_WITH(CompileProjection(ProjectionPrograms::Product(), budget), Catch::Contains("page budget"));
	REQUIRE(budget->reserved == 0);
	auto allowed = make_shared_ptr<JitPageBudget>(1024 * 1024);
	auto code = CompileProjection(ProjectionPrograms::Month(), allowed);
	auto held = allowed->reserved.load();
	REQUIRE(allowed->last_worker_rss > 0);
	REQUIRE(held > Date::DAYS_PER_YEAR_INTERVAL);
	auto insufficient = make_shared_ptr<JitPageBudget>(held - 1);
	REQUIRE_THROWS_WITH(CompileProjection(ProjectionPrograms::Month(), insufficient), Catch::Contains("page budget"));
	REQUIRE(insufficient->reserved == 0);
	REQUIRE(held <= allowed->limit);
	auto lease = code;
	code.reset();
	REQUIRE(allowed->reserved == held);
	lease.reset();
	REQUIRE(allowed->reserved == 0);
	auto exact = make_shared_ptr<JitPageBudget>(held);
	auto first = CompileProjection(ProjectionPrograms::Month(), exact);
	REQUIRE(exact->reserved == held);
	REQUIRE_THROWS_WITH(CompileProjection(ProjectionPrograms::Month(), exact), Catch::Contains("page budget"));
	REQUIRE(exact->reserved == held);
	first.reset();
	REQUIRE(exact->reserved == 0);
}
#endif

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution reduction and region requests", "[.][selfevol]") {
	using namespace llvm_backend;
	REQUIRE_FALSE(AggregateEmitter::ValidRequest(static_cast<BigIntReduction>(255)));
	RegionRequest request {};
	request.count = 2;
	request.inputs = request.outputs = 1;
	request.nodes[0].kind = SuboperatorType::LOAD_COLUMN;
	request.nodes[1].kind = SuboperatorType::CHECKED_INT32_CAST;
	request.roots[0] = 1;
	REQUIRE(RegionEmitter::ValidRequest(request));
	request.nodes[1].args[0] = 1;
	REQUIRE_FALSE(RegionEmitter::ValidRequest(request));
	request.nodes[1].args[0] = 0;
	request.roots[0] = 2;
	REQUIRE_FALSE(RegionEmitter::ValidRequest(request));
	request.roots[0] = 1;
	request.outputs = Program::MAX_OUTPUTS + 1;
	REQUIRE_FALSE(RegionEmitter::ValidRequest(request));
	request.outputs = 1;
	request.nodes[0].args[0] = 1;
	REQUIRE_FALSE(RegionEmitter::ValidRequest(request));
}
#endif

#ifdef SELFEVOL_JITLINK_BUDGET
#include "../../src/selfevol/compiler/llvm/region_kernel.hpp"
TEST_CASE("Self evolution region costs", "[.][selfevol]") {
	using namespace llvm_backend;
	using Clock = std::chrono::steady_clock;
	ProgramBuilder builder;
	auto a = builder.LoadColumn(0, LogicalTypeId::BIGINT);
	auto v = builder.Append({SuboperatorType::CHECKED_INT32_CAST, {a}});
	builder.Append({SuboperatorType::EMIT_VALUES, {v}});
	auto graph = std::move(builder).FinishProjection().value();
	auto pages = make_shared_ptr<JitPageBudget>(1 << 20);
	JitOwner owner(pages);
	RegionKernel kernel(owner, graph);
	constexpr idx_t n = STANDARD_VECTOR_SIZE;
	for (bool nullable : {false, true}) {
		DuckDB db(nullptr);
		Connection con(db);
		DataChunk input;
		input.Initialize(*con.context, {LogicalType::BIGINT});
		auto &column = input.data[0];
		Vector target(LogicalType::INTEGER);
		KernelContract contract(graph);
		vector<idx_t> slots {0};
		{
			auto writer = FlatVector::Writer<int64_t>(column, n);
			for (idx_t i = 0; i < n; i++) {
				if (nullable && i % 17 == 0) {
					writer.WriteNull();
				} else {
					writer.WriteValue(i);
				}
			}
		}
		input.CheckCardinality(n);
		uint64_t times[5] = {};
		for (idx_t j = 0; j <= 2048; j++) {
			auto prev = Clock::now();
			auto mark = [&](idx_t k) {
				auto now = Clock::now();
				if (j) {
					times[k] += std::chrono::duration_cast<std::chrono::nanoseconds>(now - prev).count();
				}
				prev = now;
			};
			vector<int64_t> out(2 * n);
			mark(0);
			RegionKernel::Batch batch;
			auto ok = batch.Prepare(contract, input, slots, {});
			mark(1);
			auto done = ok && kernel.Execute(batch, n, out.data());
			mark(2);
			FlatVector::ValidityMutable(target).Reset(n);
			mark(3);
			RegionKernel::Write<int32_t>(target, out.data(), n);
			mark(4);
			REQUIRE(ok);
			REQUIRE(done);
		}
		REQUIRE(target.GetValue(1).GetValue<int32_t>() == 1);
		if (!nullable) {
			RegionKernel::Batch batch;
			REQUIRE(batch.Prepare(contract, input, slots, {}));
			REQUIRE(batch.flat);
			data_ptr_t dest[] = {FlatVector::GetDataMutable(target)};
			constexpr validity_t valid = ~validity_t(0);
			auto branchless = reinterpret_cast<RegionKernel::Entry>(owner.Lookup("project_indexed_masked"));
			for (auto fn : {kernel.scalar, branchless, kernel.direct, kernel.direct, branchless, kernel.scalar}) {
				REQUIRE(fn);
				auto start = Clock::now();
				uint32_t accepted = 0;
				for (idx_t j = 0; j < 2048; j++) {
					accepted += fn(batch.inputs, dest, n, nullptr, nullptr, &valid);
				}
				auto elapsed = std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - start).count();
				REQUIRE(accepted == 2048);
				std::printf("NARROW,%d,%.3f\n", fn == branchless ? 2 : fn == kernel.direct, double(elapsed) / 1e6);
			}
			for (auto e : target.Values<int32_t>()) {
				REQUIRE(e.GetValue() == NumericCast<int32_t>(e.GetIndex()));
			}
			column.SetValue(6, Value::BIGINT(INT64_MAX));
			target.SetValue(0, Value::INTEGER(77));
			REQUIRE_FALSE(kernel.Execute(batch, 7, dest, true));
			REQUIRE(target.GetValue(0) == Value::INTEGER(77));
		}
		std::printf("STAGES,%d", nullable);
		for (auto value : times) {
			std::printf(",%.3f", double(value) / 1e6);
		}
		std::printf("\n");
	}
}
#endif
