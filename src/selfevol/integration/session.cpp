#include "duckdb/selfevol/integration/session.hpp"
#include "duckdb/selfevol/common/connection_keys.hpp"
#include "duckdb/selfevol/feedback/filter_observation.hpp"
#include "duckdb/selfevol/feedback/projection_observation.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"
#ifdef SELFEVOL_SESSION_LLVM
#include "duckdb/selfevol/catalog/kernel_catalog.hpp"
#endif

namespace duckdb {
namespace selfevol {

namespace {
using namespace connection_keys;
#ifdef SELFEVOL_SESSION_LLVM
constexpr bool HAS_PUBLISHED_FILTERS = true;
#else
constexpr bool HAS_PUBLISHED_FILTERS = false;
#endif

const char *FilterKey(SessionMode mode) {
	return mode == SessionMode::OBSERVE ? FILTER_OBSERVATION : FILTER_BINDING;
}
} // namespace

SelfEvolutionSession::SelfEvolutionSession(Connection &connection, SessionConfig options) : config(options) {
	if (config.mode != SessionMode::OBSERVE && config.timed_blocks) {
		throw InvalidInputException("Only observation accepts a timing budget");
	}
	if (config.mode == SessionMode::OFF) {
		return;
	}
	if (config.mode != SessionMode::OBSERVE && config.mode != SessionMode::PUBLISHED_FILTERS) {
		throw InvalidInputException("Unknown SelfEvolution mode");
	}
	context = connection.context;
	auto &states = context->GetContext().GetRegisteredState();
	for (auto key : {FILTER_OBSERVATION, PROJECTION_OBSERVATION, FILTER_BINDING, PROJECTION_BINDING}) {
		if (states.Get<ClientContextState>(key)) {
			throw InvalidInputException("SelfEvolution connection slot already occupied: %s", key);
		}
	}
	if (config.mode == SessionMode::PUBLISHED_FILTERS) {
#ifdef SELFEVOL_SESSION_LLVM
		KernelCatalog::EnableExperiment(*context);
		filter = states.Get<ClientContextState>(FILTER_BINDING);
#else
		throw NotImplementedException("Published filters require the SelfEvolution LLVM target");
#endif
		return;
	}
	FilterObservation::EnableDiscovery(*context, config.timed_blocks);
	filter = states.Get<ClientContextState>(FILTER_OBSERVATION);
	try {
		ProjectionObservation::Enable(*context, config.timed_blocks);
		projection = states.Get<ClientContextState>(PROJECTION_OBSERVATION);
	} catch (...) {
		Stop();
		throw;
	}
}

SelfEvolutionSession::~SelfEvolutionSession() {
	Stop();
}

SessionStatus SelfEvolutionSession::Status() const {
	SessionStatus result {config, HAS_PUBLISHED_FILTERS, false, false};
	if (context) {
		auto &states = context->GetContext().GetRegisteredState();
		result.filter_attached = filter && states.Get<ClientContextState>(FilterKey(config.mode)) == filter;
		result.projection_attached = projection && states.Get<ClientContextState>(PROJECTION_OBSERVATION) == projection;
	}
	return result;
}

void SelfEvolutionSession::Stop() {
	if (!context) {
		return;
	}
	auto &states = context->GetContext().GetRegisteredState();
	states.RemoveIf(FilterKey(config.mode), [&](ClientContextState &s) { return &s == filter.get(); });
	states.RemoveIf(PROJECTION_OBSERVATION, [&](ClientContextState &s) { return &s == projection.get(); });
	filter.reset();
	projection.reset();
	context.reset();
	config = {};
}
} // namespace selfevol
} // namespace duckdb
