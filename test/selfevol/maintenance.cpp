#include "duckdb/selfevol/discovery/native_hotspots.hpp"
#include "catch.hpp"
#include "duckdb/planner/expression/bound_comparison_expression.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/expression/bound_reference_expression.hpp"
#include "duckdb/planner/expression/bound_conjunction_expression.hpp"
#include "duckdb/selfevol/catalog/kernel_candidate.hpp"
#include "duckdb/selfevol/runtime/filtered_counts.hpp"
#include "duckdb/common/vector/vector_writer.hpp"
#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include "test_helpers.hpp"
#ifdef SELFEVOL_TEST_LLVM
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/main/profiler/profiling_node.hpp"
#include "duckdb/main/query_profiler.hpp"
#include "duckdb/selfevol/compiler/compiled_filter.hpp"
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#include "duckdb/selfevol/evaluation/kernel_evaluation.hpp"
#include "duckdb/selfevol/kernel/input/int32_column_view.hpp"
#include "test_exception_matcher.hpp"
#include <chrono>
#endif
using namespace duckdb;
using namespace duckdb::selfevol;

#ifdef SELFEVOL_TEST_LLVM
static unique_ptr<Expression> EvaluationPredicate(ClientContext &context) {
	vector<unique_ptr<Expression>> terms;
	for (auto type : {ExpressionType::COMPARE_LESSTHAN, ExpressionType::COMPARE_GREATERTHANOREQUALTO,
	                  ExpressionType::COMPARE_EQUAL}) {
		auto slot = terms.size() * 2;
		terms.push_back(BoundComparisonExpression::CreateOnColumns(context, type, LogicalType::INTEGER, slot,
		                                                           LogicalType::INTEGER, slot + 1));
	}
	return BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
}

#endif

#ifdef SELFEVOL_JITLINK_BUDGET
TEST_CASE("Self evolution isolated filter request", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	vector<unique_ptr<Expression>> terms;
	for (idx_t i = 0; i < Program::MAX_TERMS; i++) {
		unique_ptr<Expression> column = make_uniq<BoundReferenceExpression>(LogicalType::INTEGER, 0);
		unique_ptr<Expression> literal = make_uniq<BoundConstantExpression>(
		    Value::INTEGER(i % 2 ? -NumericCast<int32_t>(i) : NumericCast<int32_t>(i) + 8));
		if (i % 2) {
			std::swap(column, literal);
		}
		terms.push_back(
		    BoundComparisonExpression::Create(ExpressionType::COMPARE_LESSTHAN, std::move(column), std::move(literal)));
	}
	auto predicate = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
	auto binding = FilterBinding::Lower(*predicate).value();
	REQUIRE(binding.Columns().size() == 1);
	REQUIRE(binding.Constants().size() == Program::MAX_TERMS);
	auto bounded = make_shared_ptr<JitPageBudget>(1 << 20, 512ULL << 20, 4 + 3 * Program::MAX_TERMS);
	{
		CompiledFilter filter(binding, false, SetVariant::LINEAR, bounded);
		REQUIRE(bounded->last_worker_rss > 0);
		REQUIRE(bounded->reserved > 0);
		auto data = con.Query("SELECT i::INTEGER FROM range(-10, 11) t(i)");
		REQUIRE_FALSE(data->HasError());
		auto input = data->Fetch();
		ExpressionExecutor native(*con.context, *predicate);
		SelectionVector expected(STANDARD_VECTOR_SIZE), actual(STANDARD_VECTOR_SIZE);
		auto hits = native.SelectExpression(*input, expected);
		REQUIRE(hits == 8);
		for (bool eager : {false, true}) {
			REQUIRE(filter.TrySelect(*input, actual, eager).value() == hits);
			for (idx_t i = 0; i < hits; i++) {
				REQUIRE(actual.get_index(i) == expected.get_index(i));
			}
		}
	}
	REQUIRE(bounded->reserved == 0);
	auto denied = make_shared_ptr<JitPageBudget>(1 << 20, 512ULL << 20, 0);
	REQUIRE_THROWS_WITH(CompiledFilter(binding, true, SetVariant::LINEAR, denied), Catch::Contains("transfer"));
	REQUIRE(denied->reserved == 0);
	REQUIRE(denied->last_worker_rss == 0);
}
#endif

TEST_CASE("Self evolution maintenance", "[.][selfevol]") {
	DuckDB db(nullptr);
	Connection con(db);
	REQUIRE_NO_FAIL(con.Query("SET debug_enable_cbo=false"));
	REQUIRE_NO_FAIL(con.Query("SET threads=1"));
	auto &context = *con.context;
	vector<unique_ptr<Expression>> terms;
	for (idx_t i = 0; i < 2; i++) {
		terms.push_back(BoundComparisonExpression::CreateOnColumns(
		    context, ExpressionType::COMPARE_EQUAL, LogicalType::INTEGER, i, LogicalType::INTEGER, i + 1));
	}
	auto expr = BoundConjunctionExpression::Create(ExpressionType::CONJUNCTION_AND, std::move(terms));
	auto other = FilterBinding::Lower(*expr).value();
	FilterWork small;
	small.Add(10, 5, true, 100);
	small.Add(15, 0, false, 900);
	WorkloadProfile profile;
	profile.Merge(other.Graph(), 0, small);
	REQUIRE_FALSE(NativeHotspots::Rank(profile).best);
	profile.Merge(other.Graph(), 0, small);
	auto &work = NativeHotspots::Rank(profile).best->work;
	REQUIRE(work.executions == 2);
	REQUIRE(work.rows == 50);
	REQUIRE(work.eligible_rows == 20);
	REQUIRE(work.eligible_ns == 200);
	REQUIRE(work.hits == 10);
	for (idx_t v = 1; v <= WorkloadProfile::CAPACITY; v++) {
		profile.Merge(other.Graph(), v, small);
	}
	REQUIRE(profile.Entries().size() == WorkloadProfile::CAPACITY);
	REQUIRE(profile.Dropped() == 1);
	REQUIRE(NativeHotspots::Rank(profile).best);
#ifdef SELFEVOL_TEST_LLVM
	Connection peer(db);
	DuckDB separate(nullptr);
	Connection isolated(separate);
	auto catalog = KernelCatalog::Get(context);
	REQUIRE(catalog == KernelCatalog::Get(*peer.context));
	REQUIRE(catalog != KernelCatalog::Get(*isolated.context));
	REQUIRE_THROWS(catalog->RunMaintenance(*isolated.context));
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::COLD);
	auto observe = [&](const Program &graph, const FilterWork &local) {
		catalog->Commit(graph, 0, local);
		catalog->Commit(graph, 0, local);
	};
	FilterWork tiny;
	tiny.Add(100, 9, true, 100);
	observe(other.Graph(), tiny);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::UNSUPPORTED);
	REQUIRE(catalog->LiveSlots() == 0);
	auto predicate = EvaluationPredicate(context);
	auto binding = FilterBinding::Lower(*predicate).value();
	observe(binding.Graph(), small);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::UNSUPPORTED);

	observe(binding.Graph(), tiny);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::UNPROFITABLE);
	REQUIRE_FALSE(catalog->Acquire(binding));
	REQUIRE(catalog->LiveSlots() == 0);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::COLD);

	// The fixture knows the single filter's graph. No SQL text enters the
	// catalog.
	REQUIRE_NO_FAIL(con.Query("SET enable_profiling='no_output'"));
	REQUIRE_NO_FAIL(con.Query("CREATE TEMP TABLE m4 AS SELECT (hash(i*6+1)%2)::INT "
	                          "a,(hash(i*6+2)%2)::INT "
	                          "b,(hash(i*6+3)%2)::INT c,(hash(i*6+4)%2)::INT d,(hash(i*6+5)%2)::INT "
	                          "e,(hash(i*6+6)%2)::INT f FROM range(2000000) t(i)"));
	// Replay materialized batches separately. The profiler alone cannot tell
	// which storage vectors were borrowable inside the physical filter.
	ExpressionExecutor native(context, *predicate);
	SelectionVector selected(STANDARD_VECTOR_SIZE);
	uint64_t measured = 0;
	uint64_t replayed = 0;
	idx_t blocks = 0;
	idx_t eligible = 0;
	for (idx_t pass = 0; pass < 8; pass++) {
		REQUIRE_NO_FAIL(con.Query("SELECT count(*) FROM m4 WHERE a<b AND c>=d AND e=f"));
		idx_t actual_rows = 0;
		idx_t actual_hits = 0;
		QueryProfiler::Get(context).GetRootUnderLock([&](optional_ptr<ProfilingNode> node) {
			while (node) {
				auto &metrics = node->GetOperatorMetrics();
				if (metrics.operator_type == PhysicalOperatorType::FILTER && node->GetChildCount() == 1) {
					auto rows = node->GetChild(0)->GetOperatorMetrics().elements_returned;
					actual_rows = rows;
					actual_hits = metrics.elements_returned;
					measured += uint64_t(metrics.time * 1e9);
					break;
				}
				if (node->GetChildCount() != 1) {
					break;
				}
				node = node->GetChild(0);
			}
		});
		REQUIRE(actual_rows == 2000000);
		auto data = con.Query("SELECT * FROM m4");
		REQUIRE_FALSE(data->HasError());
		FilterWork local;
		while (auto chunk = data->Fetch()) {
			bool supported = chunk->size() <= STANDARD_VECTOR_SIZE;
			for (auto &column : chunk->data) {
				supported = supported && Int32ColumnView::TryBorrow(column, chunk->size()).has_value();
			}
			auto start = std::chrono::steady_clock::now();
			auto hits = native.SelectExpression(*chunk, selected);
			auto elapsed =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
			local.Add(chunk->size(), hits, supported, elapsed);
		}
		REQUIRE(local.rows == actual_rows);
		REQUIRE(local.hits == actual_hits);
		REQUIRE(local.eligible_ns > 0);
		replayed += local.eligible_ns;
		blocks += local.blocks;
		eligible += local.eligible_blocks;
		catalog->Commit(binding.Graph(), 0, local);
	}
	REQUIRE(measured > 0);
	std::printf("M4_REPLAY,%llu,%llu,%llu\n", static_cast<unsigned long long>(replayed),
	            static_cast<unsigned long long>(blocks), static_cast<unsigned long long>(eligible));
	auto before = catalog->Capture();
	REQUIRE_FALSE(before.Lookup(binding.Graph()));
	auto report = catalog->RunMaintenance(context, MaintenanceSource::REPLAY);
	std::printf("M4_REPORT,%d,%llu,%llu,%.0f,%.0f,%.0f\n", int(report.status),
	            static_cast<unsigned long long>(measured), static_cast<unsigned long long>(report.elapsed_ns),
	            report.native_ns, report.fixed_ns, report.savings_ns);
	std::fflush(stdout);
	REQUIRE((report.status == MaintenanceStatus::PUBLISHED || report.status == MaintenanceStatus::UNPROFITABLE));
	if (report.status == MaintenanceStatus::UNPROFITABLE) {
		REQUIRE_FALSE(catalog->Acquire(binding));
		return;
	}
	// Search observes one generation, independent of later publications.
	REQUIRE_FALSE(before.Lookup(binding.Graph()));
	auto snapshot = catalog->Capture();
	REQUIRE(snapshot.Generation() > before.Generation());
	auto candidate = snapshot.Lookup(binding.Graph());
	REQUIRE(candidate);
	REQUIRE(candidate->version == report.version);
	REQUIRE(candidate->policy == FilterPolicy::FIXED_EAGER);
	REQUIRE(candidate->abi.layout == KernelLayout::FLAT_ALL_VALID);
	REQUIRE(candidate->abi.fallback == KernelFallback::NATIVE_BATCH);
	REQUIRE(candidate->abi.max_batch_rows == STANDARD_VECTOR_SIZE);
	REQUIRE(candidate->abi.version == 1);
	REQUIRE(candidate->evidence.native_window.executions == 8);
	REQUIRE(candidate->evidence.native_window.eligible_blocks == eligible);
	REQUIRE(candidate->evidence.native_window.eligible_ns == replayed);
	REQUIRE(candidate->evidence.validation_rows == 4 * 64 * STANDARD_VECTOR_SIZE);
	REQUIRE(candidate->evidence.validation_native_ns == report.native_ns);
	REQUIRE(candidate->evidence.validation_fixed_ns == report.fixed_ns);
	REQUIRE(snapshot.Lookup(binding.Graph()) == candidate);
	REQUIRE_FALSE(snapshot.Lookup(other.Graph()));
	REQUIRE_FALSE(catalog->Bind(before, *candidate, binding));
	REQUIRE_FALSE(catalog->Bind(snapshot, *candidate, other));
	REQUIRE_FALSE(KernelCatalog::Get(*isolated.context)->Bind(snapshot, *candidate, binding));
	auto copy = *candidate;
	REQUIRE_FALSE(catalog->Bind(snapshot, copy, binding));
	auto lease = KernelCatalog::Get(*peer.context)->Bind(snapshot, *candidate, binding);
	REQUIRE(lease);
	REQUIRE(lease->Id() == report.version);
	// Fresh input, alternating order on adjacent batches. No timing assertions.
	auto holdout = con.Query("SELECT "
	                         "(hash(i*6+1)%2)::INT,(hash(i*6+2)%2)::INT,(hash(i*6+3)%2)"
	                         "::INT,(hash(i*6+4)%2)::INT,(hash(i*6+5)%2)::INT,(hash("
	                         "i*6+6)%2)::INT FROM range(2000000,4000000) t(i)");
	REQUIRE_FALSE(holdout->HasError());
	SelectionVector actual(STANDARD_VECTOR_SIZE);
	FilterWork control, published;
	while (auto chunk = holdout->Fetch()) {
		auto run = [&](bool fixed) {
			auto start = std::chrono::steady_clock::now();
			auto count = fixed ? lease->TrySelect(*chunk, actual).value() : native.SelectExpression(*chunk, selected);
			auto elapsed =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count();
			(fixed ? published : control).Add(chunk->size(), count, true, elapsed);
			return count;
		};
		bool first = control.blocks % 2 != 0;
		auto count = run(first);
		REQUIRE(run(!first) == count);
		for (idx_t i = 0; i < count; i++) {
			if (actual.get_index(i) != selected.get_index(i)) {
				FAIL("Published selection differs from native");
			}
		}
	}
	REQUIRE(published.rows == 2000000);
	catalog->Commit(binding.Graph(), lease->Id(), published);
	std::printf("M4_HOLDOUT,%llu,%llu,%llu\n", static_cast<unsigned long long>(published.hits),
	            static_cast<unsigned long long>(control.eligible_ns),
	            static_cast<unsigned long long>(published.eligible_ns));
	std::fflush(stdout);
	REQUIRE_FALSE(catalog->Acquire(other));
	REQUIRE_FALSE(KernelCatalog::Get(*isolated.context)->Acquire(binding));
	observe(binding.Graph(), tiny);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::REUSED);
	observe(binding.Graph(), small);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::UNSUPPORTED);
	REQUIRE(catalog->Acquire(binding));
	catalog->Retire(false);
	auto after = catalog->Capture();
	REQUIRE(after.Generation() > snapshot.Generation());
	REQUIRE_FALSE(after.Lookup(binding.Graph()));
	REQUIRE_FALSE(catalog->Bind(after, *candidate, binding));
	REQUIRE(snapshot.Lookup(binding.Graph()) == candidate);
	REQUIRE(catalog->Bind(snapshot, *candidate, binding));
	REQUIRE_FALSE(catalog->Acquire(binding));
	REQUIRE(catalog->LiveSlots() == 1);
	observe(binding.Graph(), tiny);
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::FULL);
	DataChunk input;
	input.Initialize(context, vector<LogicalType>(6, LogicalType::INTEGER));
	for (idx_t i = 0; i < 6; i++) {
		auto writer = FlatVector::Writer<int32_t>(input.data[i], 1);
		writer.WriteValue(i == 1 ? 1 : 0);
	}
	input.CheckCardinality(1);
	SelectionVector out(1);
	REQUIRE(lease->TrySelect(input, out).value() == 1);
	REQUIRE(out.get_index(0) == 0);
	catalog->Retire(true);
	REQUIRE_FALSE(snapshot.Lookup(binding.Graph()));
	REQUIRE_FALSE(catalog->Bind(snapshot, *candidate, binding));
	REQUIRE_THROWS(lease->TrySelect(input, out));
	REQUIRE(catalog->RunMaintenance(context, MaintenanceSource::REPLAY).status == MaintenanceStatus::INVALID);
	lease.reset();
	REQUIRE(catalog->LiveSlots() == 1);
	snapshot = after;
	// The descriptor outlives the module without keeping its slot charged.
	REQUIRE(candidate->version == report.version);
	REQUIRE(catalog->LiveSlots() == 0);
#endif
}

TEST_CASE("Self evolution filtered count commit", "[.][selfevol]") {
	uint64_t groups[2][2] = {{10, 20}, {30, 40}};
	Vector addresses(LogicalType::POINTER, 3);
	DataChunk payload;
	payload.data.emplace_back(LogicalType::BOOLEAN, 3);
	payload.data.emplace_back(LogicalType::BOOLEAN, 3);
	{
		auto addr = FlatVector::Writer<data_ptr_t>(addresses, 3);
		addr.WriteValue(reinterpret_cast<data_ptr_t>(groups[0]));
		addr.WriteValue(reinterpret_cast<data_ptr_t>(groups[1]));
		addr.WriteValue(reinterpret_cast<data_ptr_t>(groups[0]));
		auto first = FlatVector::Writer<bool>(payload.data[0], 3);
		first.WriteValue(true);
		first.WriteValue(false);
		first.WriteValue(true);
		auto second = FlatVector::Writer<bool>(payload.data[1], 3);
		second.WriteNull();
		second.WriteValue(true);
		second.WriteValue(true);
	}
	payload.CheckCardinality(3);
	unsafe_vector<idx_t> filter {0, 1};
	// Decline after the first predicate has already been read. Retrying must not double-count it.
	REQUIRE_FALSE(TryUpdateFilteredCounts(addresses, payload, {0, 2}, filter, 3));
	REQUIRE(groups[0][0] == 10);
	REQUIRE(groups[0][1] == 20);
	REQUIRE(groups[1][0] == 30);
	REQUIRE(groups[1][1] == 40);
	REQUIRE(TryUpdateFilteredCounts(addresses, payload, {0, 1}, filter, 3));
	REQUIRE(groups[0][0] == 12);
	REQUIRE(groups[0][1] == 21);
	REQUIRE(groups[1][0] == 30);
	REQUIRE(groups[1][1] == 41);
}
