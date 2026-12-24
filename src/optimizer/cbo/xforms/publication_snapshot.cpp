#include "duckdb/optimizer/cbo/xforms/exploration_publication.hpp"
#include <algorithm>
#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {
namespace cbo {
static constexpr const char *PUBLICATION_KEY = "duckdb.cbo.physical_publications";

class PublicationState final : public ClientContextState {
public:
	template <class T>
	static void Update(ClientContext &context, vector<T> approved,
	                   shared_ptr<const vector<T>> PublicationSnapshot::*field) {
		auto &states = context.GetContext().GetRegisteredState();
		shared_ptr<const vector<T>> replacement;
		if (!approved.empty()) {
			replacement = make_shared_ptr<const vector<T>>(std::move(approved));
		}
		auto state = replacement ? states.GetOrCreate<PublicationState>(PUBLICATION_KEY)
		                         : states.Get<PublicationState>(PUBLICATION_KEY);
		if (!state) {
			return;
		}
		auto next = make_shared_ptr<PublicationSnapshot>();
		shared_ptr<const PublicationSnapshot> previous;
		{
			lock_guard<mutex> guard(state->lock);
			previous = std::move(state->current);
			if (previous) {
				*next = *previous;
			}
			(*next).*field = std::move(replacement);
			if (next->physical || next->exploration) {
				state->current = std::move(next);
			}
		}
	}

	shared_ptr<const PublicationSnapshot> Capture() {
		lock_guard<mutex> guard(lock);
		return current;
	}

private:
	mutex lock;
	shared_ptr<const PublicationSnapshot> current;
};

static void RegisterExploration(NativeRuleRegistry &registry, const ExplorationPublication &entry) {
	auto rule = entry.rule;
	rule.name = entry.provider + "." + rule.name;
	registry.RegisterRule(std::move(rule));
}

void PublicationSnapshot::Register(NativeRuleRegistry &registry) const {
	if (exploration) {
		for (auto &entry : *exploration) {
			RegisterExploration(registry, entry);
		}
	}
	if (physical) {
		for (auto &entry : *physical) {
			registry.RegisterPublication(entry);
		}
	}
}

void ExplorationPublication::Replace(ClientContext &context, vector<ExplorationPublication> proposals,
                                     const Review &review) {
	if (!review) {
		throw InvalidInputException("CBO exploration requires host approval");
	}
	std::sort(proposals.begin(), proposals.end(), [](const ExplorationPublication &a, const ExplorationPublication &b) {
		return std::tie(a.provider, a.rule.name) < std::tie(b.provider, b.rule.name);
	});
	NativeRuleRegistry registry;
	for (const auto &entry : proposals) {
		if (entry.provider.empty() || entry.rule.name.empty() || !entry.generation || !entry.evidence ||
		    entry.rule.id || !review(entry)) {
			throw InvalidInputException("Unapproved CBO exploration transform");
		}
		RegisterExploration(registry, entry);
	}
	registry.Freeze();
	PublicationState::Update(context, std::move(proposals), &PublicationSnapshot::exploration);
}

void PublicationSnapshot::Replace(ClientContext &context, vector<PhysicalPublication> approved) {
	std::sort(approved.begin(), approved.end(), [](const PhysicalPublication &a, const PhysicalPublication &b) {
		return std::tie(a.provider, a.name) < std::tie(b.provider, b.name);
	});
	NativeRuleRegistry registry;
	RegisterNativeImplementationRules(registry);
	for (const auto &entry : approved) {
		registry.RegisterPublication(entry);
	}
	registry.Freeze();
	PublicationState::Update(context, std::move(approved), &PublicationSnapshot::physical);
}

shared_ptr<const PublicationSnapshot> PublicationSnapshot::Capture(ClientContext &context) {
	auto state = context.GetContext().GetRegisteredState().Get<PublicationState>(PUBLICATION_KEY);
	return state ? state->Capture() : nullptr;
}
} // namespace cbo
} // namespace duckdb
