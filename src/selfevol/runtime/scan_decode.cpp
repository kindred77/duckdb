#include "duckdb/selfevol/runtime/scan_decode.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/context.hpp"
#include "duckdb/storage/object_cache.hpp"
#include <cstring>

namespace duckdb {
namespace selfevol {
namespace {
constexpr const char *DECODE_KEY = "selfevol.scan_decode.v1";
const char DECODE_TAG = 0;
} // namespace

unique_ptr<ByteEquality> ByteEquality::Builtin() {
	class BuiltinEquality final : public ByteEquality {
	public:
		bool Equal(array_ptr<const uint8_t> lhs, array_ptr<const uint8_t> rhs) const override {
			return lhs.size() >= 64 && lhs.size() <= ScanDecode::MAX_BYTES && lhs.size() == rhs.size() && lhs.data() &&
			       rhs.data() && std::memcmp(lhs.data(), rhs.data(), lhs.size()) == 0;
		}
	};
	return make_uniq<BuiltinEquality>();
}

struct ScanDecode::Entry {
	string path;
	idx_t size;
	vector<uint8_t> bytes;
	shared_ptr<ObjectCacheEntry> metadata;
};
ScanDecode::ScanDecode(ClientContext &context, shared_ptr<JitPageBudget> budget, unique_ptr<ByteEquality> kernel)
    : owner(context.shared_from_this()), reservation(std::move(budget)), code(std::move(kernel)) {
	if (!reservation.budget) {
		throw InvalidInputException("Missing decode budget");
	}
}
void ScanDecode::Install(unique_ptr<ByteEquality> kernel) {
	lock_guard<mutex> lock(guard);
	if (!kernel || code || entries.empty()) {
		throw InvalidInputException("Missing scan observation or occupied version");
	}
	code = std::move(kernel);
}
ScanDecode::~ScanDecode() {
	entries.clear();
	reservation.Release(reservation.held.load());
}
const void *ScanDecode::GetStateTag() const {
	return &DECODE_TAG;
}
void ScanDecode::Enable(ClientContext &context, shared_ptr<ScanDecode> state) {
	if (!state || state->owner.lock().get() != &context ||
	    context.GetContext().GetRegisteredState().GetOrInsert(DECODE_KEY, state) != state) {
		throw InvalidInputException("Invalid scan decode owner or occupied slot");
	}
}
void ScanDecode::Disable(ClientContext &context) {
	context.GetContext().GetRegisteredState().RemoveIf(
	    DECODE_KEY, [](ClientContextState &state) { return state.GetStateTag() == &DECODE_TAG; });
}
shared_ptr<ScanDecode> ScanDecode::Get(ClientContext &context) {
	auto state = context.GetContext().GetRegisteredState().Get<ClientContextState>(DECODE_KEY);
	if (!state || state->GetStateTag() != &DECODE_TAG) {
		return nullptr;
	}
	return shared_ptr_cast<ClientContextState, ScanDecode>(state);
}
shared_ptr<ObjectCacheEntry> ScanDecode::Lookup(const string &path, idx_t size, array_ptr<const uint8_t> bytes) {
	lock_guard<mutex> lock(guard);
	for (auto &entry : entries) {
		if (code && entry->size == size && entry->path == path &&
		    code->Equal(bytes, {entry->bytes.data(), entry->bytes.size()})) {
			hits++;
			matched_bytes += bytes.size();
			return entry->metadata;
		}
	}
	misses++;
	return nullptr;
}
void ScanDecode::Remember(const string &path, idx_t size, array_ptr<const uint8_t> bytes,
                          shared_ptr<ObjectCacheEntry> entry) {
	if (!entry || bytes.size() < 64 || bytes.size() > MAX_BYTES || !bytes.data() || path.size() > 4096) {
		return;
	}
	auto cost = entry->GetEstimatedCacheMemory();
	if (!cost.IsValid() || cost.GetIndex() > reservation.budget->limit) {
		return;
	}
	lock_guard<mutex> lock(guard);
	if (code || entries.size() >= 8) {
		return;
	}
	for (auto &item : entries) {
		if (item->path == path) {
			return;
		}
	}
	auto extra = bytes.size() + path.size() + sizeof(Entry) + 128;
	if (extra > reservation.budget->limit - cost.GetIndex() || !reservation.Reserve(extra + cost.GetIndex())) {
		return;
	}
	auto stored_entry = make_uniq<Entry>();
	stored_entry->path = path;
	stored_entry->size = size;
	stored_entry->bytes.assign(bytes.data(), bytes.data() + bytes.size());
	stored_entry->metadata = std::move(entry);
	entries.push_back(std::move(stored_entry));
	++stored;
}
} // namespace selfevol
} // namespace duckdb
