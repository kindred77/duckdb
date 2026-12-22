#pragma once

#include "duckdb/common/common.hpp"

namespace duckdb {
class ClientContext;
class ClientContextState;
class Connection;
namespace selfevol {

enum class SessionMode : uint8_t { OFF, OBSERVE, PUBLISHED_FILTERS };

struct SessionConfig {
	SessionMode mode = SessionMode::OFF;
	//! Per query, separately for filters and projections. Zero keeps counters without timing.
	idx_t timed_blocks = 0;
};

struct SessionStatus {
	SessionConfig config;
	bool published_filters_available;
	bool filter_attached;
	bool projection_attached;
};

//! Attach between queries on one connection. Stop before replacing the configuration.
//! Existing prepared plans retain their own leases. No compilation occurs here.
class SelfEvolutionSession final {
public:
	explicit SelfEvolutionSession(Connection &connection, SessionConfig config = {});
	~SelfEvolutionSession();
	SelfEvolutionSession(const SelfEvolutionSession &) = delete;
	SelfEvolutionSession &operator=(const SelfEvolutionSession &) = delete;
	SessionStatus Status() const;
	void Stop();

private:
	SessionConfig config;
	shared_ptr<ClientContext> context;
	shared_ptr<ClientContextState> filter;
	shared_ptr<ClientContextState> projection;
};
} // namespace selfevol
} // namespace duckdb
