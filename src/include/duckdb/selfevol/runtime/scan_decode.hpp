#pragma once
#include "duckdb/selfevol/compiler/jit_page_budget.hpp"
#include "duckdb/common/array_ptr.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb {
class ObjectCacheEntry;
namespace selfevol {
class ByteEquality {
public:
	virtual ~ByteEquality() = default;
	virtual bool Equal(array_ptr<const uint8_t> left, array_ptr<const uint8_t> right) const = 0;
	DUCKDB_API static unique_ptr<ByteEquality> Builtin();
	static unique_ptr<ByteEquality> Compile(shared_ptr<JitPageBudget> budget);
};

class ScanDecode final : public ClientContextState {
public:
	DUCKDB_API ScanDecode(ClientContext &context, shared_ptr<JitPageBudget> budget, unique_ptr<ByteEquality> code);
	DUCKDB_API void Install(unique_ptr<ByteEquality> kernel);
	DUCKDB_API ~ScanDecode() override;
	DUCKDB_API static void Enable(ClientContext &context, shared_ptr<ScanDecode> state);
	DUCKDB_API static void Disable(ClientContext &context);
	DUCKDB_API static shared_ptr<ScanDecode> Get(ClientContext &context);
	DUCKDB_API shared_ptr<ObjectCacheEntry> Lookup(const string &path, idx_t size, array_ptr<const uint8_t> bytes);
	DUCKDB_API void Remember(const string &path, idx_t size, array_ptr<const uint8_t> bytes,
	                         shared_ptr<ObjectCacheEntry> entry);
	DUCKDB_API void ObservePages(bool extended = false);
	bool extended_pages = false;
	std::atomic<idx_t> skipped_dictionary_pages {0};
	std::atomic<idx_t> dictionary_rows {0};
	bool data_pages = false;
	std::atomic<bool> published {false};
	DUCKDB_API bool TrySnappy(array_ptr<const uint8_t> src, array_ptr<uint8_t> dst);
	const void *GetStateTag() const override;
	static constexpr idx_t MAX_BYTES = 4 << 20;
	std::atomic<idx_t> hits {0}, matched_bytes {0}, misses {0}, stored {0};

private:
	struct Entry;
	weak_ptr<ClientContext> owner;
	JitPageReservation reservation;
	unique_ptr<ByteEquality> code;
	mutex guard;
	vector<unique_ptr<Entry>> entries;
};
} // namespace selfevol
} // namespace duckdb
