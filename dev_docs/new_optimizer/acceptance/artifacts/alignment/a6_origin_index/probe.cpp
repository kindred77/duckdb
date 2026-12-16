#include "duckdb/optimizer/cbo/memo.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <new>
#include <unordered_map>

using namespace duckdb;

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

static unique_ptr<NativeOperatorSnapshot> Snapshot(idx_t table) {
	vector<unique_ptr<Expression>> values;
	values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
	auto plan = make_uniq<LogicalProjection>(TableIndex(table), std::move(values));
	plan->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));
	plan->ResolveOperatorTypes();
	return std::move(NativeOperatorSnapshot::CaptureOperator(std::move(plan)).snapshot);
}

struct Fixture {
	Memo memo;
	GroupId root;
	GroupId child;
	vector<GroupExpressionId> origins;

	Fixture(idx_t width, idx_t variants) {
		child = memo.InsertLogicalPlan(make_uniq<LogicalDummyScan>(TableIndex(0)));
		root = memo.InsertGroupExpression(Snapshot(1), {child}).group;
		for (idx_t i = 1; i < width; i++) {
			memo.InsertEquivalentExpression(root, Snapshot(i + 1), {child});
		}
		origins = memo.GetLogicalGroupExpressions(root);
		if (origins.size() != width) {
			throw InternalException("Unexpected origin count");
		}
		Publish(variants);
	}

	void Publish(idx_t variants) {
		for (idx_t j = 0; j < variants; j++) {
			for (auto origin : origins) {
				PhysicalExpressionDescriptor descriptor;
				descriptor.origin = origin;
				descriptor.implementation = PhysicalOperatorId(j);
				if (!memo.InsertPhysicalExpression(descriptor, {child})) {
					throw InternalException("Missing implementation");
				}
			}
		}
	}

	idx_t Walk(bool indexed) const {
		idx_t checksum = 0;
		auto visit = [&](GroupExpressionId id) {
			checksum = checksum * 31 + id.index + memo.GetChildGroups(id).size();
		};
		for (auto origin : origins) {
			if (!indexed) {
				for (auto id : memo.GetGroupExpressions(root)) {
					if (!memo.IsLogicalExpression(id) && memo.GetPhysicalExpression(id).origin == origin &&
					    !memo.GetPhysicalExpression(id).enforcer) {
						visit(id);
					}
				}
				continue;
			}
#ifdef VECTOR_INDEX
			idx_t position = 0;
			while (auto id = memo.GetImplementationAt(origin, position++)) {
				visit(*id);
			}
#else
			GroupExpressionId previous;
			while (auto id = memo.NextImplementation(origin, previous)) {
				visit(*id);
				previous = *id;
			}
#endif
		}
		return checksum;
	}
};

static double Measure(const Fixture &fixture, bool indexed, idx_t repeats, idx_t expected) {
	vector<double> samples;
	for (idx_t i = 0; i < 9; i++) {
		auto start = std::chrono::steady_clock::now();
		for (idx_t r = 0; r < repeats; r++) {
			if (fixture.Walk(indexed) != expected) {
				throw InternalException("Inconsistent implementation order");
			}
		}
		auto elapsed = std::chrono::steady_clock::now() - start;
		samples.push_back(std::chrono::duration<double, std::nano>(elapsed).count() / repeats);
	}
	std::sort(samples.begin(), samples.end());
	return samples[4];
}

static double MeasurePublication(idx_t width, idx_t variants, idx_t expected) {
	vector<double> samples;
	for (idx_t i = 0; i < 9; i++) {
		Fixture fixture(width, 0);
		auto start = std::chrono::steady_clock::now();
		fixture.Publish(variants);
		auto checksum = fixture.Walk(true);
		auto elapsed = std::chrono::steady_clock::now() - start;
		if (checksum != expected) {
			throw InternalException("Inconsistent publication order");
		}
		samples.push_back(std::chrono::duration<double, std::nano>(elapsed).count());
	}
	std::sort(samples.begin(), samples.end());
	return samples[4];
}

int main() {
	std::cout << "origins\tvariants\tallocations\tlive_bytes\tpeak_bytes\tscan_ns\tindex_ns\tpublish_walk_ns\n";
	for (idx_t width : {1, 48, 256}) {
		for (idx_t variants : {1, 4}) {
			Fixture fixture(width, variants);
			auto expected = fixture.Walk(false);
			Allocations state;
			tracking = &state;
			idx_t live;
			{
				Fixture counted(width, variants);
				live = state.live;
			}
			tracking = nullptr;
			if (!live || state.live || !state.sizes.empty()) {
				throw InternalException("Incomplete allocation accounting");
			}
			auto scan = Measure(fixture, false, 1 + 2048 / (width * width), expected);
			auto index = Measure(fixture, true, 1 + 32768 / width, expected);
			std::cout << width << '\t' << variants << '\t' << state.count << '\t' << live << '\t' << state.peak << '\t'
			          << scan << '\t' << index << '\t' << MeasurePublication(width, variants, expected) << '\n';
		}
	}
}
