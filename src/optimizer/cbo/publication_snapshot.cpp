#include "duckdb/optimizer/cbo/operators/published.hpp"
#include "duckdb/optimizer/cbo/rule_registry.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "duckdb/main/context.hpp"

namespace duckdb {
namespace cbo {
namespace {
constexpr const char *PUBLICATION_KEY = "duckdb.cbo.physical_publications";
class PublicationState final : public ClientContextState {
public:
	void Replace(shared_ptr<const PublicationSnapshot> next) {
		lock_guard<mutex> guard(lock);
		current.swap(next);
	}
	shared_ptr<const PublicationSnapshot> Capture() {
		lock_guard<mutex> guard(lock);
		return current;
	}

private:
	mutex lock;
	shared_ptr<const PublicationSnapshot> current;
};
} // namespace

PublicationSnapshot::PublicationSnapshot(vector<PhysicalPublication> approved) : approved(std::move(approved)) {
	// Reject collisions and incompatible versions before making the snapshot visible.
	NativeRuleRegistry registry;
	RegisterNativeImplementationRules(registry);
	Register(registry);
	registry.Freeze();
}
void PublicationSnapshot::Register(NativeRuleRegistry &registry) const {
	for (const auto &entry : approved) {
		registry.RegisterPublication(entry);
	}
}

void PublicationSnapshot::Replace(ClientContext &context, vector<PhysicalPublication> approved) {
	auto &states = context.GetContext().GetRegisteredState();
	if (approved.empty()) {
		auto state = states.Get<PublicationState>(PUBLICATION_KEY);
		if (state) {
			state->Replace(nullptr);
		}
		return;
	}
	auto next = make_shared_ptr<const PublicationSnapshot>(std::move(approved));
	states.GetOrCreate<PublicationState>(PUBLICATION_KEY)->Replace(std::move(next));
}
shared_ptr<const PublicationSnapshot> PublicationSnapshot::Capture(ClientContext &context) {
	auto state = context.GetContext().GetRegisteredState().Get<PublicationState>(PUBLICATION_KEY);
	return state ? state->Capture() : nullptr;
}
} // namespace cbo
} // namespace duckdb
