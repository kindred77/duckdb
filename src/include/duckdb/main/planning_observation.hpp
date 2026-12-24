#pragma once

#include "duckdb/main/client_context_state.hpp"
#include <chrono>
#include <optional>

namespace duckdb {

enum class SearchOutcome : uint8_t;
enum class PlanningPath : uint8_t { UNKNOWN, NATIVE, CBO, REUSED };

//! Optional statement-local diagnostics. Read after a synchronous query on the owning connection.
class PlanningObservation final : public ClientContextState {
public:
	using Clock = std::chrono::steady_clock;
	DUCKDB_API static shared_ptr<PlanningObservation> Register(ClientContext &context);

	void StatementBegin(ClientContext &) override {
		Reset();
	}
	void Reset() {
		path = PlanningPath::UNKNOWN;
		outcome.reset();
		start = ready = Clock::time_point {};
	}

	PlanningPath path = PlanningPath::UNKNOWN;
	std::optional<SearchOutcome> outcome;
	Clock::time_point start;
	Clock::time_point ready;

private:
	const void *GetStateTag() const override;
};

} // namespace duckdb
