#pragma once
#include <array>

#include "duckdb/selfevol/feedback/computation_pattern.hpp"
#include "duckdb/selfevol/program/projection_program.hpp"

namespace duckdb {
class DataChunk;
namespace selfevol {

struct ProjectionPattern {
	static constexpr idx_t MAX_OUTPUTS = Program::MAX_OUTPUTS;
	std::array<ComputationPattern, MAX_OUTPUTS> outputs;
	idx_t count = 0;
	bool truncated = false;
	//! Recognized computation: 0 unknown, otherwise ProjectionKind. Diagnostic only.
	uint8_t computation = 0;
	//! Only populated by exact semantic binding, never inferred from diagnostic tokens.
	std::optional<Program> graph;
	bool Matches(const ProjectionPattern &other) const;
};

enum class ProjectionRefusal : uint8_t { NONE, SEMANTICS, LAYOUT, DATE_RANGE, COUNT };

struct ProjectionLayoutWork {
	idx_t rows = 0;
	idx_t blocks = 0;
	idx_t eligible_rows = 0;
	idx_t timed_rows = 0;
	//! Only timed, replaceable batches executed by the native projection.
	idx_t eligible_native_rows = 0;
	uint64_t eligible_native_ns = 0;
	uint64_t native_ns = 0;
	uint64_t specialized_ns = 0;
	void Accumulate(const ProjectionLayoutWork &other);
};

struct ProjectionWork {
	FilterWork work;
	idx_t timed_blocks = 0;
	idx_t timed_rows = 0;
	uint64_t native_ns = 0;
	uint64_t specialized_ns = 0;
	idx_t specialized_rows = 0;
	//! Flat, Dictionary, Constant, mixed/other. Each batch contributes once.
	std::array<ProjectionLayoutWork, 4> layouts {};
	std::array<idx_t, static_cast<idx_t>(ProjectionRefusal::COUNT)> refusal_rows {};
	void Accumulate(const ProjectionWork &other);
};

struct ObservedProjection : ProjectionWork {
	ProjectionPattern pattern;
};

struct ProjectionWindow {
	static constexpr idx_t CAPACITY = 32;
	vector<ObservedProjection> entries;
	ProjectionWork overflow;
	//! Rank by measured native work only. Never extrapolate prefix samples.
	DUCKDB_API const ObservedProjection *HottestNative() const;
	DUCKDB_API void Merge(const ProjectionPattern &pattern, const ProjectionWork &work, bool query_end);
};

struct PendingProjections;

//! Diagnostic mode, independent of installed code. Enable between queries.
class ProjectionObservation {
public:
	DUCKDB_API static void Enable(ClientContext &context, idx_t timed_blocks);
	DUCKDB_API static void Disable(ClientContext &context);
	DUCKDB_API static ProjectionWindow Take(ClientContext &context);
	static bool Enabled(ClientContext &context);
	static unique_ptr<ProjectionObservation> Create(ClientContext &context,
	                                                const vector<unique_ptr<Expression>> &expressions);
	ProjectionRefusal Check(const DataChunk &input) const;
	bool ShouldTime();
	void Record(const DataChunk &input, ProjectionRefusal refusal, bool specialized, uint64_t nanos, bool timed);
	void Finalize();
	void Reset();

private:
	ProjectionObservation(shared_ptr<PendingProjections> pending, ClientContext &context,
	                      const vector<unique_ptr<Expression>> &expressions);
	shared_ptr<PendingProjections> pending;
	ProjectionPattern pattern;
	unique_ptr<ProjectionPlan> binding;
	ProjectionWork local;
};
} // namespace selfevol
} // namespace duckdb
