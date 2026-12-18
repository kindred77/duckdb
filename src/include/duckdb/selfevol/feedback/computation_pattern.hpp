#pragma once

#include "duckdb/selfevol/feedback/workload_profile.hpp"
#include "duckdb/selfevol/program/filter_program.hpp"
#include <array>

namespace duckdb {
class Expression;
namespace selfevol {

//! Preorder diagnostic tokens. No names, literal payloads or physical column ordinals.
struct PatternNode {
	ExpressionClass kind;
	ExpressionType op;
	LogicalTypeId type;
	uint8_t children;
	uint8_t slot;
	bool operator==(const PatternNode &other) const {
		return kind == other.kind && op == other.op && type == other.type && children == other.children &&
		       slot == other.slot;
	}
};

//! A lossy description of a residual Filter, never a binding or executable identity.
struct ComputationPattern {
	static constexpr idx_t MAX_NODES = 97;
	static constexpr idx_t MAX_DEPTH = 8;
	static constexpr idx_t FORMAT_VERSION = 1;
	std::array<PatternNode, MAX_NODES> nodes {};
	idx_t count = 0;
	bool opaque = false;
	bool truncated = false;
	FilterRejection rejection = FilterRejection::NONE;
	static ComputationPattern Describe(const Expression &expr);
	DUCKDB_API bool Matches(const ComputationPattern &other) const;
};

struct PatternWork {
	FilterWork work;
	idx_t timed_blocks = 0;
	idx_t timed_rows = 0;
	uint64_t sampled_ns = 0;
	void Accumulate(const PatternWork &other);
};

struct ObservedPattern {
	ComputationPattern pattern;
	idx_t version;
	PatternWork stats;
};

class PatternProfile {
public:
	static constexpr idx_t CAPACITY = 32;
	DUCKDB_API void Merge(const ComputationPattern &pattern, idx_t version, const PatternWork &stats, bool query_end);
	DUCKDB_API void Publish(const PatternProfile &query);
	const vector<ObservedPattern> &Entries() const {
		return entries;
	}
	const PatternWork &Overflow() const {
		return overflow;
	}

private:
	vector<ObservedPattern> entries;
	PatternWork overflow;
};
} // namespace selfevol
} // namespace duckdb
