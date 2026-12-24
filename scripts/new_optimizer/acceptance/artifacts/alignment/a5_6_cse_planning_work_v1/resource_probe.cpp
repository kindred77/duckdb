#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/xforms/native_rules.hpp"
#include "duckdb/optimizer/cbo/search/memo_search.hpp"
#include "duckdb/optimizer/cse_optimizer.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/planner.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <unordered_map>

using namespace duckdb;

#ifdef MEASURE_ALLOCATIONS
// Same ordinary C++ allocation accounting as the Memo origin index probe.
struct Allocations {
	std::unordered_map<void *, std::size_t> sizes;
	idx_t live = 0;
	idx_t peak = 0;
	idx_t count = 0;
};

static thread_local Allocations *tracking = nullptr;

void *operator new(std::size_t bytes) {
	auto memory = std::malloc(bytes ? bytes : 1);
	if (!memory) {
		throw std::bad_alloc();
	}
	if (tracking) {
		auto state = tracking;
		tracking = nullptr;
		state->sizes.emplace(memory, bytes);
		state->live += bytes;
		state->peak = std::max(state->peak, state->live);
		state->count++;
		tracking = state;
	}
	return memory;
}

void operator delete(void *memory) noexcept {
	if (tracking) {
		auto state = tracking;
		tracking = nullptr;
		auto entry = state->sizes.find(memory);
		if (entry != state->sizes.end()) {
			state->live -= entry->second;
			state->sizes.erase(entry);
		}
		tracking = state;
	}
	std::free(memory);
}

void operator delete(void *memory, std::size_t) noexcept {
	::operator delete(memory);
}

#ifdef MEASURE_SEARCH
static void Measure(Planner &planner, ClientContext &context, const string &shape, idx_t size) {
	Optimizer optimizer(*planner.binder, context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (idx_t limit : {0, 64}) {
		Allocations allocations;
		idx_t stages = 0, work = 0, suspended_peak = 0, completed = 0;
		{
			Memo memo;
			const auto root = memo.InsertLogicalPlan(planner.plan->Copy(context));
			SearchBudget budget(context, 5000000);
			NativeRuleSearch search(optimizer, memo, budget, registry);
			tracking = &allocations;
			for (;;) {
				SearchBudget::WorkScope scope(budget, limit ? optional<idx_t>(limit) : nullopt,
				                              SearchBudget::WorkScope::LimitMode::STOP_SEARCH);
				stages++;
				if (search.Explore(root) == SchedulerResult::COMPLETED) {
					break;
				}
				if (!limit || !scope.IsSearchStopped() || stages >= 10000) {
					tracking = nullptr;
					throw InternalException("CSE search did not converge");
				}
				suspended_peak = std::max(suspended_peak, allocations.live);
			}
			completed = allocations.live;
			work = budget.GetConsumedWork();
			if (search.GetCandidateRecords().size() != 1 ||
			    search.GetMemoSearch().GetState(root) != MemoState::EXPLORED) {
				tracking = nullptr;
				throw InternalException("Expected one published CSE candidate");
			}
		}
		tracking = nullptr;
		std::cout << shape << '\t' << size << '\t' << limit << '\t' << stages << '\t' << work << '\t'
		          << allocations.count << '\t' << allocations.peak << '\t' << suspended_peak << '\t' << completed
		          << '\t' << allocations.live << '\n';
	}
}
#else
static void Measure(Planner &planner, ClientContext &, const string &shape, idx_t size) {
	auto &op = *planner.plan;
	auto bindings = op.children.at(0)->GetColumnBindings();
	for (idx_t limit : {0, 64}) {
		Allocations allocations;
		idx_t work = 0, stages = 0, retained = 0, classes = 0;
		tracking = &allocations;
		{
			CommonSubExpressionOptimizer::InputProgress progress;
			struct Stop {};
			for (;;) {
				idx_t used = 0;
				stages++;
				try {
					auto result = CommonSubExpressionOptimizer::Analyze(
					    op, bindings, 1000,
					    [&]() {
						    if (limit && used == limit) {
							    throw Stop();
						    }
						    used++;
						    work++;
					    },
					    progress);
					if (!result || result->expressions.empty()) {
						throw InternalException("Expected repeated scalar expressions");
					}
					classes = result->expressions.size();
					retained = allocations.live;
					break;
				} catch (const Stop &) {
					if (work > 5000000) {
						throw InternalException("Analysis did not converge");
					}
				}
			}
		}
		tracking = nullptr;
		if (allocations.live || !allocations.peak) {
			throw InternalException("Invalid allocation accounting");
		}
		std::cout << shape << '\t' << size << '\t' << limit << '\t' << stages << '\t' << work << '\t' << classes << '\t'
		          << allocations.count << '\t' << allocations.peak << '\t' << retained << '\t' << allocations.live
		          << '\n';
	}
}
#endif
#else
static void Measure(Planner &planner, ClientContext &context, const string &shape, idx_t size) {
	using Clock = std::chrono::steady_clock;
	Optimizer optimizer(*planner.binder, context);
	NativeRuleRegistry registry;
	RegisterNativeCommonSubExpressionRules(registry);
	for (idx_t round = 0; round < 3; round++) {
		for (idx_t limit : {0, 1}) {
			Memo memo;
			const auto root = memo.InsertLogicalPlan(planner.plan->Copy(context));
			SearchBudget budget(context, 5000000);
			NativeRuleSearch search(optimizer, memo, budget, registry);
			idx_t stages = 0, stops = 0, longest = 0, total = 0;
			for (;;) {
				const auto start = Clock::now();
				SearchBudget::WorkScope scope(budget, nullopt, SearchBudget::WorkScope::LimitMode::STOP_SEARCH,
				                              limit ? optional<idx_t>(limit) : nullopt);
				const auto status = search.Explore(root);
				const auto elapsed =
				    idx_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count());
				total += elapsed;
				longest = std::max(longest, elapsed);
				stages++;
				if (status == SchedulerResult::COMPLETED) {
					break;
				}
				if (!scope.IsTimedOut() || stages >= 512) {
					throw InternalException("CSE timeout recovery failed");
				}
				stops++;
			}
			if (search.GetCandidateRecords().size() != 1 ||
			    search.GetMemoSearch().GetState(root) != MemoState::EXPLORED) {
				throw InternalException("CSE candidate publication failed");
			}
			std::cout << shape << '\t' << size << '\t' << round << '\t' << limit << '\t' << stages << '\t' << stops
			          << '\t' << budget.GetConsumedWork() << '\t' << longest << '\t' << total << '\n';
		}
	}
}
#endif

int main() {
	DuckDB db(nullptr);
	Connection con(db);
	auto config = con.Query("SET threads=1");
	if (config->HasError()) {
		config->ThrowError();
	}
	con.BeginTransaction();
#ifdef MEASURE_SEARCH
	std::cout << "shape\tsize\twork_limit\tstages\twork\tallocations\tpeak_bytes\tsuspended_peak\tcompleted_"
	             "bytes\tremaining_bytes\n";
#elif defined(MEASURE_ALLOCATIONS)
	std::cout
	    << "shape\tsize\twork_limit\tstages\twork\tclasses\tallocations\tpeak_bytes\tresult_bytes\tremaining_bytes\n";
#else
	std::cout << "shape\tsize\tround\tlimit_ms\tstages\ttimeouts\twork\tmax_stage_us\ttotal_us\n";
#endif
	for (const string shape : {"depth", "columns", "arguments"}) {
		for (idx_t size : {32, 128, 256, 512, 2048}) {
			if ((shape == "depth" && size > 256) || (shape == "arguments" && size > 512)) {
				continue;
			}
			string output;
			if (shape == "depth") {
				string expression = "i";
				for (idx_t i = 0; i < size; i++) {
					expression = "sign(" + expression + ")";
				}
				output = expression + ", " + expression;
			} else {
				output = "sign(i)";
				for (idx_t i = 1; i < size; i++) {
					output += ", sign(i)";
				}
				if (shape == "arguments") {
					output = "hash(" + output + ")";
				}
			}
			Parser parser(*con.context);
			parser.ParseQuery("SELECT " + output + " FROM range(3) t(i)");
			Planner planner(*con.context);
			planner.CreatePlan(std::move(parser.statements[0]));
			Measure(planner, *con.context, shape, size);
		}
	}
	con.Rollback();
}
