#include "storage_test_helpers.hpp"
#include "bitmap_merge_test_helpers.hpp"
#include "bound_file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/common/disk_space.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/host_native_resources.hpp"
#include "../../extension/rocksdb/storage/bitmap_codec.h"
#include "../../extension/rocksdb/storage/bitmap_merge.h"
#include "../../extension/rocksdb/storage/bitmap_namespace.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "../../extension/rocksdb/storage/prepared_batch.hpp"
#include "../../extension/rocksdb/storage/reclamation.hpp"
#include "duckdb/main/config.hpp"
#include "rocksdb/advanced_cache.h"
#include "../../extension/rocksdb/storage/base_maintenance.hpp"
#include "../../extension/rocksdb/storage/sparse_delete_waits.hpp"
#include <chrono>
#include <thread>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::migration;

namespace {
struct HeldIteratorSlot {
	explicit HeldIteratorSlot(NativeResources &owner) : owner(owner) {
		REQUIRE(owner.TryAcquireIterator());
	}
	HeldIteratorSlot(const HeldIteratorSlot &) = delete;
	HeldIteratorSlot &operator=(const HeldIteratorSlot &) = delete;
	~HeldIteratorSlot() {
		owner.ReleaseIterator();
	}
	NativeResources &owner;
};

class ControlledDiskFileSystem final : public LocalFileSystem {
public:
	explicit ControlledDiskFileSystem(string volume) : volume(std::move(volume)) {
	}
	optional<DiskSpaceInfo> GetDiskSpace(Context &, const string &) override {
		const auto mode = failure.load();
		if (mode == 1) {
			return nullopt;
		}
		if (mode == 5) {
			throw IOException("controlled disk capacity query failure");
		}
		const auto free = available.load();
		auto info = DiskSpaceInfo {capacity, free, free, volume};
		if (mode == 2) {
			info.capacity_bytes = 0;
		}
		if (mode == 3) {
			info.available_bytes = capacity + 1;
		}
		if (mode == 4) {
			info.volume_id.clear();
		}
		if (mode == 6) {
			info.volume_id += "-changed";
		}
		return info;
	}
	const string volume;
	const uint64_t capacity = 100ULL << 30;
	std::atomic<uint64_t> available {50ULL << 30};
	std::atomic<int> failure {0};
};
} // namespace

TEST_CASE("Prepared atomic batches keep metadata and pending payload capacities separate",
          "[rocks_pending_batch_budget]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	{
		rocksdb::WriteBatch native;
		const auto header = native.GetDataSize();
		REQUIRE(native.Put("m", "v").ok());
		const auto metadata_limit = native.GetDataSize();
		const string payload(2048, 'x');
		rocksdb::WriteBatch payload_oracle;
		REQUIRE(payload_oracle.Put("p", payload).ok());
		const auto payload_limit = payload_oracle.GetDataSize() - header;
		Reservation buffer(manager, 0), metadata(manager, 0);
		PreparedWriteBatch batch(buffer, metadata, 0, metadata_limit, payload_limit);
		SECTION("metadata first") {
			batch.PutRecord("m", "v");
			batch.PutPayloadRecord("p", payload);
		}
		SECTION("payload first") {
			batch.PutPayloadRecord("p", payload);
			batch.PutRecord("m", "v");
		}
		REQUIRE(batch.GetDataSize() == metadata_limit + payload_limit);
		REQUIRE(batch.Count() == 2);
		const auto saved = batch.Data();
		REQUIRE_THROWS(batch.PutRecord("n", "v"));
		REQUIRE_THROWS(batch.MergeRecord("n", "v"));
		REQUIRE_THROWS(batch.DeleteRecord("n"));
		REQUIRE_THROWS(batch.DeleteRangeRecords({"a", "z"}));
		REQUIRE_THROWS(batch.PutPayloadRecord("q", ""));
		REQUIRE(batch.Data() == saved);
		REQUIRE(batch.Count() == 2);
		REQUIRE(batch.Metrics().reserved_bytes >= batch.Metrics().serialized_bytes);
		REQUIRE_THROWS(batch.PayloadBytes());
		batch.Freeze();
		REQUIRE(batch.PayloadBytes() == payload_limit);
		REQUIRE_THROWS(batch.PutPayloadRecord("q", ""));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Pending payload allowance cannot enlarge ordinary batches or borrow unused metadata capacity",
          "[rocks_pending_batch_budget]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	Reservation buffer(manager, 0), metadata(manager, 0);
	SECTION("ordinary records cannot borrow payload capacity") {
		PreparedWriteBatch batch(buffer, metadata, 0, 128, 4096);
		REQUIRE_THROWS(batch.PutRecord("m", string(256, 'x')));
		REQUIRE(batch.Count() == 0);
		batch.PutPayloadRecord("p", string(1024, 'x'));
		batch.PutRecord("m", "v");
		batch.Freeze();
	}
	SECTION("payload cannot borrow ordinary capacity") {
		PreparedWriteBatch batch(buffer, metadata, 0, 4096, 128);
		REQUIRE_THROWS(batch.PutPayloadRecord("p", string(256, 'x')));
		REQUIRE(batch.Count() == 0);
		batch.PutRecord("m", string(1024, 'x'));
		batch.PutPayloadRecord("p", "v");
		batch.Freeze();
	}
	SECTION("existing constructor has no payload allowance") {
		PreparedWriteBatch batch(buffer, metadata, 0, 4096);
		REQUIRE_THROWS(batch.PutPayloadRecord("p", "v"));
		REQUIRE(batch.Count() == 0);
		batch.PutRecord("m", "v");
	}
	SECTION("combined allowance overflow is rejected") {
		REQUIRE_THROWS(PreparedWriteBatch(buffer, metadata, 0, UINT64_MAX, 1));
	}
}

TEST_CASE("Mixed prepared batches retain native write admission publication and WAL durability",
          "[rocks_pending_batch_budget]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	const auto root = TestCreatePath("pending-batch-wal");
	const auto commit_key = TaggedKey(KeyDomain::CATALOG, 1, 'Q', 1);
	const auto payload_key = TaggedKey(KeyDomain::CATALOG, 1, 'Q', 2);
	const string payload(2048, 'x');
	{
		auto domain = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, backend);
		auto before = make_shared_ptr<SnapshotCore>(domain);
		Reservation buffer(manager, 0), metadata(manager, 128);
		PreparedWriteBatch batch(buffer, metadata, 1, 128, 4096);
		batch.PutRecord(commit_key, Number(0));
		batch.AddStamp(false, 0, PublicationField::COMMIT);
		batch.PutPayloadRecord(payload_key, payload);
		batch.Freeze();
		std::vector<NativeResources::WriteLease> held;
		for (idx_t index = 0; index < 3; ++index) {
			auto lease = native->TryAdmitWrite(0, 0);
			REQUIRE(lease.ok());
			held.emplace_back(std::move(lease.value()));
		}
		bool published = false;
		auto publish = [&] {
			published = true;
			batch.PublishVersions({1, 1, 1, 7});
		};
		const auto attempts = domain->write_attempts;
		REQUIRE_THROWS_MATCHES(domain->Write(batch, publish), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("backpressure")));
		REQUIRE_FALSE(published);
		REQUIRE_FALSE(domain->recovery);
		REQUIRE(domain->write_attempts == attempts);
		REQUIRE_FALSE(domain->Get(ForegroundReadOptions(), commit_key));
		REQUIRE_FALSE(domain->Get(ForegroundReadOptions(), payload_key));
		held.clear();
		REQUIRE(domain->Write(batch, publish).ok());
		REQUIRE(published);
		REQUIRE(domain->GetRequired(ForegroundReadOptions(), commit_key) == Number(7));
		REQUIRE(domain->GetRequired(ForegroundReadOptions(), payload_key) == payload);
		REQUIRE_FALSE(domain->Get(before->Reads(), commit_key));
		REQUIRE_FALSE(domain->Get(before->Reads(), payload_key));
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	}
	{
		StorageOptions options;
		options.read_only = true;
		DomainCore reopened(fs, manager, root, 1, options, backend);
		REQUIRE(reopened.GetRequired(ForegroundReadOptions(), commit_key) == Number(7));
		REQUIRE(reopened.GetRequired(ForegroundReadOptions(), payload_key) == payload);
	}
}

TEST_CASE("Primary key reservations are optional and preserve native framing", "[rocks_pending_batch_budget]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	{
		Reservation buffer(manager, 0), metadata(manager, 0);
		PreparedWriteBatch batch(buffer, metadata, 0, 65536, 1ULL << 20);
		const auto initial = batch.Metrics().native_buffer_capacity;
		batch.TryReservePrimaryKeys(0);
		batch.TryReservePrimaryKeys(UINT64_MAX);
		batch.TryReservePrimaryKeys(2048);
		batch.TryReservePrimaryKeys(1, UINT64_MAX);
		batch.TryReservePrimaryKeys(1, (1ULL << 20) + 1);
		REQUIRE(batch.Metrics().native_buffer_capacity == initial);
		SECTION("reserve pending pages together with index entries") {
			batch.TryReservePrimaryKeys(1024, 65536);
			REQUIRE(batch.Metrics().native_buffer_capacity >= 65536 + 1024 * (STORAGE_NAMESPACE_BYTES + 24));
		}
		SECTION("preallocate before appending") {
			batch.TryReservePrimaryKeys(1024);
			REQUIRE(batch.Metrics().native_buffer_capacity > initial);
		}
		SECTION("declined host reservation leaves incremental growth available") {
			struct RestoreLimit {
				BufferManager &manager;
				idx_t limit;
				~RestoreLimit() {
					manager.SetMemoryLimit(limit);
				}
			} restore {manager, manager.GetMaxMemory()};
			manager.SetMemoryLimit(manager.GetUsedMemory() + 128);
			batch.TryReservePrimaryKeys(1024);
			batch.TryReservePrimaryKeys(1024, 65536);
			REQUIRE(batch.Metrics().native_buffer_capacity == initial);
		}
		rocksdb::WriteBatch expected;
		for (uint32_t i = 0; i < 1024; ++i) {
			const auto key = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, 1, 1}, EncodePrimaryKey(int64_t(i)));
			if (i % 3 == 0) {
				batch.DeleteRecord(key);
				REQUIRE(expected.Delete(key).ok());
			} else {
				const auto location = migration::codec::EncodeRowLocation({2, i});
				batch.PutRecord(key, location);
				REQUIRE(expected.Put(key, location).ok());
			}
		}
		REQUIRE_THROWS(batch.PutRecord("overflow", string(65536, 'x')));
		const string payload(65536, 'v');
		batch.PutPayloadRecord("pending", payload);
		REQUIRE(expected.Put("pending", payload).ok());
		batch.Freeze();
		REQUIRE_THROWS(batch.TryReservePrimaryKeys(1));
		REQUIRE(batch.Data() == expected.Data());
		REQUIRE(batch.Count() == expected.Count());
		REQUIRE(batch.Metrics().reserved_bytes >= batch.Metrics().native_buffer_capacity);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Pending prepared buffer growth obeys the host memory budget before native mutation",
          "[rocks_pending_batch_budget]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	Reservation buffer(manager, 0), metadata(manager, 0);
	PreparedWriteBatch batch(buffer, metadata, 0, 128, 4096);
	const auto saved = batch.Data();
	struct RestoreLimit {
		BufferManager &manager;
		idx_t limit;
		~RestoreLimit() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	manager.SetMemoryLimit(manager.GetUsedMemory() + 128);
	REQUIRE_THROWS_MATCHES(batch.PutPayloadRecord("p", string(2048, 'x')), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("reservation")));
	REQUIRE(batch.Data() == saved);
	REQUIRE(batch.Count() == 0);
	manager.SetMemoryLimit(restore.limit);
	batch.PutPayloadRecord("p", string(2048, 'x'));
	batch.PutRecord("m", "v");
	batch.Freeze();
}

TEST_CASE("Pending payload expansion uses on-demand host admission and preserves ordinary capacity",
          "[rocks_pending_native_capacity]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	const auto root = TestCreatePath("pending-native-capacity");
	const string payload(8ULL << 20, 'x');
	{
		DomainCore core(fs, manager, root, 1, StorageOptions {}, backend);
		Reservation buffer(manager, 0), metadata(manager, 0);
		PreparedWriteBatch batch(buffer, metadata, 0, 16ULL << 20, 256ULL << 20);
		batch.PutRecord("metadata", "valid");
		batch.PutPayloadRecord("payload", payload);
		batch.Freeze();
		const auto used = manager.GetUsedMemory();
		const auto attempts = core.write_attempts;
		bool published = false;
		REQUIRE(core.Write(batch,
		                   [&] {
			                   published = true;
			                   REQUIRE(manager.GetUsedMemory() > used + (128ULL << 20));
			                   REQUIRE(native->stats().write_headroom_in_use_bytes < (128ULL << 20));
		                   })
		            .ok());
		REQUIRE(published);
		REQUIRE(core.write_attempts == attempts + 1);
		REQUIRE_FALSE(core.recovery);
		REQUIRE(core.GetRequired({}, "metadata") == "valid");
		rocksdb::PinnableSlice value;
		REQUIRE(core.db->Get(ForegroundReadOptions(), core.db->DefaultColumnFamily(), "payload", &value).ok());
		REQUIRE(std::string_view(value.data(), value.size()) == payload);
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		rocksdb::WriteBatch ordinary;
		REQUIRE(ordinary.Put("ordinary", payload).ok());
		REQUIRE_THROWS_MATCHES(
		    core.Write(ordinary), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("write capacity exceeded")));
		REQUIRE(core.write_attempts == attempts + 1);
	}
	{
		StorageOptions options;
		options.read_only = true;
		DomainCore reopened(fs, manager, root, 1, options, backend);
		REQUIRE(reopened.GetRequired({}, "metadata") == "valid");
		rocksdb::PinnableSlice value;
		REQUIRE(reopened.db->Get(ForegroundReadOptions(), reopened.db->DefaultColumnFamily(), "payload", &value).ok());
		REQUIRE(std::string_view(value.data(), value.size()) == payload);
		REQUIRE_FALSE(reopened.Get({}, "ordinary"));
	}
}

TEST_CASE("Native pending payload leases share the host authority and release all failed admissions",
          "[rocks_pending_native_admission]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	std::optional<NativeResources::WriteLease> retained;
	{
		auto native = CreateHostNativeResources(manager);
		const auto provision = native->stats().reserved_bytes;
		const auto used = manager.GetUsedMemory();
		constexpr uint64_t payload = 8ULL << 20;
		constexpr uint64_t ordinary = 128;
		constexpr uint64_t expansion = payload * 16;
		SECTION("concurrent ordinary and payload leases remain separately bounded") {
			{
				auto first = native->TryAdmitWrite(ordinary + payload, 2, payload);
				auto second = native->TryAdmitWrite(ordinary + payload, 2, payload);
				auto third = native->TryAdmitWrite(ordinary + payload, 2, payload);
				REQUIRE(first.ok());
				REQUIRE(second.ok());
				REQUIRE(third.ok());
				REQUIRE(manager.GetUsedMemory() == used + expansion * 3);
				REQUIRE(native->stats().reserved_bytes == provision);
				auto fourth = native->TryAdmitWrite(ordinary + payload, 2, payload);
				REQUIRE_FALSE(fourth.ok());
				REQUIRE(fourth.error().code == ErrorCode::kBackpressure);
				REQUIRE(manager.GetUsedMemory() == used + expansion * 3);
			}
			REQUIRE(manager.GetUsedMemory() == used);
		}
		SECTION("host capacity refusal returns the ordinary child charge") {
			struct RestoreLimit {
				BufferManager &manager;
				idx_t limit;
				~RestoreLimit() {
					manager.SetMemoryLimit(limit);
				}
			} restore {manager, manager.GetMaxMemory()};
			manager.SetMemoryLimit(used + expansion - 1);
			auto refused = native->TryAdmitWrite(ordinary + payload, 2, payload);
			REQUIRE_FALSE(refused.ok());
			REQUIRE(refused.error().code == ErrorCode::kBackpressure);
			REQUIRE(manager.GetUsedMemory() == used);
			REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		}
		SECTION("WBM refusal returns both host and child charges") {
			auto wbm = native->write_buffer_manager();
			const auto fill = 64ULL << 20;
			wbm->ReserveMem(fill);
			auto refused = native->TryAdmitWrite(ordinary + payload, 2, payload);
			wbm->ScheduleFreeMem(fill);
			wbm->FreeMem(fill);
			REQUIRE_FALSE(refused.ok());
			REQUIRE(refused.error().code == ErrorCode::kBackpressure);
			REQUIRE(native->stats().write_buffer_refusals == 1);
			REQUIRE(manager.GetUsedMemory() == used);
		}
		SECTION("invalid arithmetic and ordinary capacity cannot borrow payload allowance") {
			REQUIRE_FALSE(native->TryAdmitWrite(ordinary, 2, ordinary + 1).ok());
			REQUIRE_FALSE(native->TryAdmitWrite(UINT64_MAX, 1, UINT64_MAX).ok());
			REQUIRE_FALSE(native->TryAdmitWrite(payload, UINT64_MAX, payload).ok());
			auto refused = native->TryAdmitWrite(2 * payload, 2, payload);
			REQUIRE_FALSE(refused.ok());
			REQUIRE(refused.error().code == ErrorCode::kCapacityExceeded);
			REQUIRE(manager.GetUsedMemory() == used);
		}
		SECTION("retained lease keeps the native owner and its host expansion alive") {
			auto lease = native->TryAdmitWrite(ordinary + payload, 2, payload);
			REQUIRE(lease.ok());
			retained.emplace(std::move(lease.value()));
			std::weak_ptr<NativeResources> observer = native;
			native.reset();
			REQUIRE_FALSE(observer.expired());
			REQUIRE(manager.GetUsedMemory() == used + expansion);
		}
		if (native) {
			REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		}
	}
	retained.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Pending payload host refusal and publication failure remain retryable before submission",
          "[rocks_pending_native_admission]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	bool cancel = false;
	SECTION("host rejection happens before publication") {
	}
	SECTION("publication cancellation returns the admitted leases") {
		cancel = true;
	}
	const auto root = TestCreatePath(cancel ? "pending-native-cancel" : "pending-native-retry");
	DomainCore core(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	Reservation buffer(manager, 0), metadata(manager, 0);
	PreparedWriteBatch batch(buffer, metadata, 0, 128, 16ULL << 20);
	batch.PutRecord("metadata", "valid");
	batch.PutPayloadRecord("payload", string(8ULL << 20, 'x'));
	batch.Freeze();
	const auto used = manager.GetUsedMemory();
	const auto attempts = core.write_attempts;
	bool published = false;
	if (!cancel) {
		struct RestoreLimit {
			BufferManager &manager;
			idx_t limit;
			~RestoreLimit() {
				manager.SetMemoryLimit(limit);
			}
		} restore {manager, manager.GetMaxMemory()};
		manager.SetMemoryLimit(used + (64ULL << 20));
		REQUIRE_THROWS_MATCHES(core.Write(batch, [&] { published = true; }), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("backpressure")));
	} else {
		REQUIRE_THROWS_MATCHES(core.Write(batch, [] { throw InterruptException(); }), std::exception,
		                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("")));
	}
	REQUIRE_FALSE(published);
	REQUIRE(core.write_attempts == attempts);
	REQUIRE_FALSE(core.recovery);
	REQUIRE_FALSE(core.Get({}, "metadata"));
	REQUIRE_FALSE(core.Get({}, "payload"));
	REQUIRE(core.native_resources->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(manager.GetUsedMemory() == used);
	REQUIRE(core.Write(batch).ok());
	REQUIRE(core.GetRequired({}, "metadata") == "valid");
}

TEST_CASE("Private pending Base pages own one bounded immutable host reservation", "[rocks_pending_private_owner]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto used = manager.GetUsedMemory();
	shared_ptr<const PendingBaseData> retained;
	{
		vector<string> pages {string(2048, 'x'), string(4096, 'y')};
		const std::array<std::string_view, 2> views {pages[0], pages[1]};
		auto owner = make_shared_ptr<const PendingBaseData>(manager, views, 6144);
		REQUIRE(owner->DataBytes() == 6144);
		REQUIRE(owner->PageCount() == 2);
		REQUIRE(manager.GetUsedMemory() >= used + 6144);
		const auto charged = manager.GetUsedMemory();
		retained = owner;
		REQUIRE(manager.GetUsedMemory() == charged);
		pages[0].assign(2048, 'z');
		REQUIRE(owner->Page(0) == string(2048, 'x'));
		REQUIRE_THROWS(owner->Page(2));
		REQUIRE_THROWS(make_shared_ptr<const PendingBaseData>(manager, views, 6143));
		REQUIRE(manager.GetUsedMemory() == charged);
	}
	REQUIRE(retained->Page(1) == string(4096, 'y'));
	retained.reset();
	REQUIRE(manager.GetUsedMemory() == used);
	{
		struct RestoreLimit {
			BufferManager &manager;
			idx_t limit;
			~RestoreLimit() {
				manager.SetMemoryLimit(limit);
			}
		} restore {manager, manager.GetMaxMemory()};
		manager.SetMemoryLimit(used + 128);
		const string bytes(2048, 'x');
		const std::array<std::string_view, 1> view {bytes};
		REQUIRE_THROWS_MATCHES(make_shared_ptr<const PendingBaseData>(manager, view, bytes.size()), std::exception,
		                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
		REQUIRE(manager.GetUsedMemory() == used);
	}
}

TEST_CASE("External Base IO retains the original shared foreground byte limiter", "[rocks_native_base_io]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	const auto root = TestCreatePath("native-base-io");
	auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, backend);
	struct RestoreRate {
		std::shared_ptr<rocksdb::RateLimiter> limiter;
		int64_t original;
		~RestoreRate() {
			limiter->SetBytesPerSecond(original);
		}
	} restore {native->rate_limiter(), native->rate_limiter()->GetBytesPerSecond()};
	native->rate_limiter()->SetBytesPerSecond(640);
	REQUIRE(native->rate_limiter()->GetSingleBurstBytes() == 64);
	const auto before = native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER);
	BaseSegmentWriter writer(fs, manager, root, {1, 42, 123, 1, 1}, {{1, LogicalType::BIGINT}}, core->BaseOptions());
	DataChunk input;
	input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 4);
	{
		auto values = FlatVector::Writer<int64_t>(input.data[0], 4);
		for (int64_t value = 0; value < 4; ++value) {
			values.WriteValue(value);
		}
	}
	writer.Append(input);
	auto prepared = writer.Finish();
	SECTION("writes charge the exact encoded file bytes") {
		REQUIRE(native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER) - before ==
		        int64_t(prepared.Reference().file_size));
	}
	SECTION("metadata and payload reads charge their exact bytes") {
		const auto before_read = native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER);
		BaseSegmentReader reader(fs, manager, root, prepared.Reference(), {1, 4}, {{1, LogicalType::BIGINT}},
		                         core->BaseOptions());
		DataChunk output;
		reader.ReadRange(0, 4, output);
		REQUIRE(output.GetValue(0, 3).GetValue<int64_t>() == 3);
		REQUIRE(native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER) - before_read ==
		        int64_t(reader.Metrics().metadata_bytes + reader.Metrics().payload_bytes));
	}
}

TEST_CASE("Production commit refuses exhausted native write headroom before consuming prepared Base ownership",
          "[rocks_native_consumers]") {
	using namespace test_support;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	const auto root = TestCreatePath("native-commit-admission");
	StorageDomain domain(fs, manager, root, 1, {}, backend);
	const auto table = Seed(domain);
	{
		auto seed = domain.Begin();
		seed->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}});
		seed->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		seed->FinishStatement();
		REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	transaction->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
	transaction->FinishStatement();
	const auto group = transaction->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
	const auto file = transaction->BaseFiles(table, 1, group).back();
	const auto path = fs.JoinPath(root, file.relative_locator);
	auto prepared = transaction->PrepareCommit();
	const auto attempts = domain.Metrics().write_attempts;
	std::vector<NativeResources::WriteLease> held;
	for (idx_t index = 0; index < 3; ++index) {
		auto lease = native->TryAdmitWrite(0, 0);
		REQUIRE(lease.ok());
		held.emplace_back(std::move(lease.value()));
	}
	REQUIRE_THROWS_MATCHES(transaction->Commit(*prepared), std::exception,
	                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("backpressure")));
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE(fs.FileExists(path));
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1) == vector<RowGroupId> {1});
	held.clear();
	SECTION("retry the same prepared commit after capacity returns") {
		REQUIRE(transaction->Commit(*prepared).state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1, group).row_count == 1);
		REQUIRE(fs.FileExists(path));
	}
	SECTION("rollback releases the unpublished Base file") {
		transaction->Rollback();
		REQUIRE_FALSE(fs.FileExists(path));
	}
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Production metadata iterator admission preserves fixed Delta point reads", "[rocks_native_consumers]") {
	using namespace test_support;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions options;
	options.max_iterators = 1;
	auto native = domain_detail::CreateHostNativeResources(manager, options);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("native-iterator-admission"),
	                     1, {}, backend);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		auto writer = domain.Begin();
		const auto target = *writer->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		writer->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(99);
		writer->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
		writer->FinishStatement();
		REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
	}
	auto snapshot = domain.CaptureSnapshot();
	HeldIteratorSlot held(*native);
	SECTION("table enumeration") {
		REQUIRE_THROWS_MATCHES(snapshot->Tables(), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("backpressure")));
	}
	SECTION("rowgroup enumeration") {
		REQUIRE_THROWS_MATCHES(snapshot->RowGroups(table, 1), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Contains("backpressure")));
	}
	SECTION("fixed Delta point read") {
		const auto result = snapshot->Read(table, 1, 1, 0, 1, test_support::BOTH);
		REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == 99);
		REQUIRE(result.metrics.delta_records == 1);
	}

	REQUIRE(native->stats().active_iterators == 1);
}

static TableId SeedStringRows(StorageDomain &domain, BufferManager &manager) {
	using namespace test_support;
	auto create = domain.Begin();
	create->BeginStatement();
	auto definition = Definition();
	definition.columns[1].type = LogicalType::VARCHAR;
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(Commit(*create).state == CommitState::COMMITTED);

	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 2);
	{
		auto keys = FlatVector::Writer<int64_t>(rows.data[0], 2);
		auto values = FlatVector::Writer<string_t>(rows.data[1], 2);
		keys.WriteValue(1);
		keys.WriteValue(2);
		values.WriteValue(string_t("base"));
		values.WriteValue(string_t("base"));
	}
	rows.SetChildCardinality(2);
	insert->Stage(table, 1, MutationKind::INSERT, rows, BOTH);
	insert->FinishStatement();
	REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	return table;
}

TEST_CASE("Delta capacity rejection respects conflicts and retained history", "[rocks_delta_rejection_order]") {
	using namespace test_support;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	migration::NativeResourceOptions limits;
	limits.write_headroom_bytes = 41ULL << 20;
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, limits);
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager, TestCreatePath("delta-rejection-order"), 1,
	                     StorageOptions {}, backend);
	const auto table = SeedStringRows(domain, manager);
	auto update = [&](int64_t key, const string &value) {
		auto writer = domain.Begin();
		const auto target = writer->Lookup(table, 1, EncodePrimaryKey(key)).value();
		writer->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1);
		FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(string_t(value));
		input.SetChildCardinality(1);
		writer->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
		writer->FinishStatement();
		return writer;
	};
	FlushBase(domain, table);
	auto rewrite_group = [&]() {
		auto rewrite = domain.Begin();
		rewrite->BeginStatement();
		rewrite->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows});
		rewrite->FinishStatement();
		REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
	};
	SECTION("rewriting retained history makes room for the same update in a new transaction") {
		const string first(40 * 1024, 'a');
		const string second(40 * 1024, 'b');
		auto seed = update(1, first);
		REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
		auto old = domain.CaptureSnapshot();
		auto blocked = update(2, second);
		auto batch = blocked->PrepareCommit();
		const auto before = batch->Metrics();
		REQUIRE(before.retained_committed_delta_cells_min == 1);
		REQUIRE(before.possible_history_put_bytes == before.delta_put_bytes);
		REQUIRE_THROWS_MATCHES(
		    blocked->Commit(*batch), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("native write expansion exceeds headroom")));
		blocked->Rollback();

		rewrite_group();
		auto fresh = update(2, second);
		auto smaller = fresh->PrepareCommit();
		REQUIRE(smaller->Metrics().retained_committed_delta_cells_min == 0);
		REQUIRE(smaller->Metrics().serialized_bytes < before.serialized_bytes);
		REQUIRE(fresh->Commit(*smaller).state == CommitState::COMMITTED);
		auto current = domain.CaptureSnapshot();
		const auto group = current->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location.row_group_id;
		REQUIRE(group != 1);
		auto rows = current->Read(table, 1, group, 0, 2, VALUE_ONLY);
		REQUIRE(rows.data.GetValue(0, 0) == Value(first));
		REQUIRE(rows.data.GetValue(0, 1) == Value(second));
		REQUIRE(old->Read(table, 1, 1, 1, 1, VALUE_ONLY).data.GetValue(0, 0) == Value("base"));
		REQUIRE(backend.native_resources->stats().write_headroom_in_use_bytes == 0);
	}
	SECTION("table conflicts precede capacity rejection for oversized input") {
		const string large(128 * 1024, 'x');
		REQUIRE_FALSE(backend.native_resources->EstimateWrite(large.size(), 0).ok());
		auto stale = update(1, large);
		auto prepared = stale->PrepareCommit();
		auto other = update(2, "short");
		REQUIRE(Commit(*other).state == CommitState::COMMITTED);
		REQUIRE(stale->Commit(*prepared).state == CommitState::REJECTED);
		REQUIRE(string(prepared->RejectionReason()) == "table write version changed");
		stale->Rollback();

		auto fresh = update(1, large);
		auto retry = fresh->PrepareCommit();
		REQUIRE(retry->Metrics().retained_committed_delta_cells_min == 1);
		REQUIRE(retry->Metrics().possible_history_put_bytes == retry->Metrics().delta_put_bytes);
		REQUIRE_THROWS_MATCHES(
		    fresh->Commit(*retry), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("native write expansion exceeds headroom")));
		fresh->Rollback();
		rewrite_group();
		auto clean = update(1, large);
		auto oversized = clean->PrepareCommit();
		REQUIRE(oversized->Metrics().possible_history_put_bytes == 0);
		REQUIRE_THROWS_MATCHES(
		    clean->Commit(*oversized), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("native write expansion exceeds headroom")));
		clean->Rollback();
		REQUIRE(backend.native_resources->stats().write_headroom_in_use_bytes == 0);
		auto snapshot = domain.CaptureSnapshot();
		const auto group = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location.row_group_id;
		REQUIRE(group != 1);
		auto current = snapshot->Read(table, 1, group, 0, 2, VALUE_ONLY);
		REQUIRE(current.data.GetValue(0, 0) == Value("base"));
		REQUIRE(current.data.GetValue(0, 1) == Value("short"));
	}
}

TEST_CASE("String Delta updates can miss and hit committed values with no free iterator slots",
          "[rocks_delta_iterator_admission]") {
	using namespace test_support;
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	migration::NativeResourceOptions limits;
	limits.max_iterators = 1;
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, limits);
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager, TestCreatePath("delta-iterator-admission"),
	                     1, StorageOptions {}, backend);
	const auto table = SeedStringRows(domain, manager);

	const string large(65536, 'x');
	for (idx_t i = 0; i < 2; i++) {
		auto old = domain.CaptureSnapshot();
		auto writer = domain.Begin();
		const auto target = writer->Lookup(table, 1, EncodePrimaryKey(int64_t(i + 1))).value();
		writer->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1);
		FlatVector::Writer<string_t>(input.data[0], 1).WriteValue(i ? string_t("short") : string_t(large));
		input.SetChildCardinality(1);
		{
			HeldIteratorSlot held(*backend.native_resources);
			writer->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
			REQUIRE(backend.native_resources->stats().active_iterators == 1);
		}
		REQUIRE(backend.native_resources->stats().active_iterators == 0);
		writer->FinishStatement();
		REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
		REQUIRE(old->Read(table, 1, 1, i, 1, VALUE_ONLY).data.GetValue(0, 0) == Value("base"));
		auto current = domain.CaptureSnapshot()->Read(table, 1, 1, 0, 2, VALUE_ONLY);
		REQUIRE(current.metrics.delta_records == 1);
		REQUIRE(current.data.GetValue(0, 0) == Value(large));
		REQUIRE(current.data.GetValue(0, 1) == Value(i ? "short" : "base"));
	}
}

TEST_CASE("Native iterator cleanup returns its shared permit after destruction", "[rocks_native_consumers]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions options;
	options.max_iterators = 1;
	auto native = CreateHostNativeResources(manager, options);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto core = make_shared_ptr<DomainCore>(FileSystem::GetFileSystem(*db.instance), manager,
	                                        TestCreatePath("native-iterator-cleanup"), 1, StorageOptions {}, backend);
	{
		std::unique_ptr<rocksdb::Iterator> first(core->NewIterator({}));
		REQUIRE(first->status().ok());
		REQUIRE(native->stats().active_iterators == 1);
		std::unique_ptr<rocksdb::Iterator> refused(core->NewIterator({}));
		REQUIRE(refused->status().IsBusy());
		REQUIRE(native->stats().active_iterators == 1);
	}
	REQUIRE(native->stats().active_iterators == 0);
	{
		std::unique_ptr<rocksdb::Iterator> next(core->NewIterator({}));
		REQUIRE(next->status().ok());
		REQUIRE(native->stats().active_iterators == 1);
	}
	REQUIRE(native->stats().active_iterators == 0);
}

TEST_CASE("Production native IO charges the original shared limiter at foreground priority",
          "[rocks_native_consumers]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto core = make_shared_ptr<DomainCore>(FileSystem::GetFileSystem(*db.instance), manager,
	                                        TestCreatePath("native-foreground-io"), 1, StorageOptions {}, backend);
	const auto key = Key(KeyDomain::TABLE_METADATA, 1, 99);
	rocksdb::WriteBatch batch;
	REQUIRE(batch.Put(key, std::string(1024, 'x')).ok());
	SECTION("WAL write") {
		const auto before = native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER);
		REQUIRE(core->Write(batch).ok());
		REQUIRE(native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER) > before);
	}
	SECTION("uncached point read") {
		REQUIRE(core->Write(batch).ok());
		REQUIRE(core->db->Flush(rocksdb::FlushOptions {}).ok());
		native->cache()->EraseUnRefEntries();
		const auto before = native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER);
		REQUIRE(core->Get({}, key).has_value());
		REQUIRE(native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER) > before);
	}
	SECTION("uncached metadata enumeration") {
		REQUIRE(core->Write(batch).ok());
		REQUIRE(core->db->Flush(rocksdb::FlushOptions {}).ok());
		SnapshotCore snapshot(core);
		native->cache()->EraseUnRefEntries();
		const auto before = native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER);
		REQUIRE(snapshot.Tables() == vector<TableId> {99});
		REQUIRE(native->rate_limiter()->GetTotalBytesThrough(rocksdb::Env::IO_USER) > before);
	}
}

TEST_CASE("Catalog bitmap merge adapts only valid owned namespaces and preserves original values",
          "[rocks_bitmap_namespace]") {
	DeleteBitmap bitmap(7, 10);
	const std::array<uint32_t, 1> positions {3};
	REQUIRE(bitmap.AddDeleted(positions).ok());
	const auto encoded = codec::EncodeDeleteBitmap(bitmap);
	const std::deque<rocksdb::Slice> operands {encoded};
	domain_detail::CatalogBitmapMerge merger(1, {});
	std::string output = "unchanged";
	REQUIRE(merger.PartialMergeMulti(domain_detail::BitmapKey(1, 2, 3, 7), operands, &output, nullptr));
	REQUIRE(codec::DecodeDeleteBitmap(output, 7, 10).ok());
	for (const auto &key : {domain_detail::BitmapKey(2, 2, 3, 7), domain_detail::BitmapKey(1, 2, 3, 8),
	                        domain_detail::BitmapKey(1, 2, 3, 7, true), std::string("Vshort"),
	                        EncodeNamespace({KeyDomain::DELTA, 1, 2, 3}) + codec::DeleteBitmapKey(7)}) {
		output = "unchanged";
		REQUIRE_FALSE(merger.PartialMergeMulti(key, operands, &output, nullptr));
		REQUIRE(output == "unchanged");
	}
	REQUIRE_THROWS(domain_detail::BitmapKey(1, 2, 3, uint64_t(UINT32_MAX) + 1));
}

TEST_CASE("Maintenance expansion preserves ordinary admission and returns host charges on refusal",
          "[rocks_maintenance_native_admission]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	const auto used = manager.GetUsedMemory();
	const auto provision = native->stats().reserved_bytes;
	constexpr uint64_t capacity = 1ULL << 30;
	constexpr uint64_t ordinary = 128ULL << 20;
	constexpr uint64_t arena = uint64_t(codec::kColumnFamilyCount) * 2 * (4ULL << 20);
	constexpr uint64_t encoded = (capacity - arena) / 16;
	constexpr uint64_t extra = capacity - ordinary;
	SECTION("exact maintenance limit and ordinary isolation") {
		auto rejected = native->TryAdmitWrite(encoded, 0);
		REQUIRE_FALSE(rejected.ok());
		REQUIRE(rejected.error().code == ErrorCode::kCapacityExceeded);
		{
			auto admitted = native->TryAdmitWrite(encoded, 0, 0, NativeWriteKind::Maintenance);
			REQUIRE(admitted.ok());
			REQUIRE(manager.GetUsedMemory() == used + extra);
			REQUIRE(native->stats().write_headroom_in_use_bytes == ordinary);
			REQUIRE(native->stats().reserved_bytes == provision);
			auto busy = native->TryAdmitWrite(0, 0);
			REQUIRE_FALSE(busy.ok());
			REQUIRE(busy.error().code == ErrorCode::kBackpressure);
		}
		auto excessive = native->TryAdmitWrite(encoded + 1, 0, 0, NativeWriteKind::Maintenance);
		REQUIRE_FALSE(excessive.ok());
		REQUIRE(excessive.error().code == ErrorCode::kCapacityExceeded);
	}
	SECTION("host refusal returns fixed headroom") {
		struct Restore {
			BufferManager &manager;
			idx_t limit;
			~Restore() {
				manager.SetMemoryLimit(limit);
			}
		} restore {manager, manager.GetMaxMemory()};
		manager.SetMemoryLimit(used + extra - 1);
		auto refused = native->TryAdmitWrite(encoded, 0, 0, NativeWriteKind::Maintenance);
		REQUIRE_FALSE(refused.ok());
		REQUIRE(refused.error().code == ErrorCode::kBackpressure);
	}
	SECTION("WBM refusal returns both charges") {
		auto wbm = native->write_buffer_manager();
		const auto fill = 64ULL << 20;
		wbm->ReserveMem(fill);
		auto refused = native->TryAdmitWrite(encoded, 0, 0, NativeWriteKind::Maintenance);
		wbm->ScheduleFreeMem(fill);
		wbm->FreeMem(fill);
		REQUIRE_FALSE(refused.ok());
		REQUIRE(refused.error().code == ErrorCode::kBackpressure);
	}
	REQUIRE(manager.GetUsedMemory() == used);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->TryAdmitWrite(0, 0).ok());
}

TEST_CASE("Original native admission owns one host provision and bounded child write leases",
          "[rocks_native_resources_migration]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	{
		auto native = domain_detail::CreateHostNativeResources(manager);
		const auto provision = native->stats().reserved_bytes;
		REQUIRE(provision == (1024ULL + 64 + 64 + 128 + 16) << 20);
		REQUIRE(manager.GetUsedMemory() == baseline + provision);
		{
			auto first = native->TryAdmitWrite(0, 0);
			auto second = native->TryAdmitWrite(0, 0);
			auto third = native->TryAdmitWrite(0, 0);
			REQUIRE(first.ok());
			REQUIRE(second.ok());
			REQUIRE(third.ok());
			auto fourth = native->TryAdmitWrite(0, 0);
			REQUIRE_FALSE(fourth.ok());
			REQUIRE(fourth.error().code == ErrorCode::kBackpressure);
			REQUIRE(native->stats().write_headroom_in_use_bytes == 120ULL << 20);
			REQUIRE(native->stats().write_gate_refusals == 1);
			REQUIRE(manager.GetUsedMemory() == baseline + provision);
		}
		REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
		REQUIRE(native->TryAdmitWrite(0, 0).ok());
		REQUIRE_FALSE(native->TryAdmitWrite(UINT64_MAX, 1).ok());
		REQUIRE_FALSE(native->TryAdmitWrite(0, UINT64_MAX).ok());
		{
			auto lane = native->AcquireMerge();
			REQUIRE(native->stats().active_merges == 1);
		}
		REQUIRE(native->stats().active_merges == 0);
		for (idx_t index = 0; index < 64; ++index) {
			REQUIRE(native->TryAcquireIterator());
		}
		REQUIRE_FALSE(native->TryAcquireIterator());
		for (idx_t index = 0; index < 64; ++index) {
			native->ReleaseIterator();
		}
		REQUIRE(native->stats().active_iterators == 0);
		const auto environment = std::shared_ptr<rocksdb::Env>(rocksdb::Env::Default(), [](rocksdb::Env *) {});
		REQUIRE(native->SetEnvironmentBeforeOpen(environment).ok());
		REQUIRE(native->environment());
		REQUIRE_FALSE(native->SetEnvironmentBeforeOpen(environment).ok());
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	{
		std::optional<NativeResources::WriteLease> retained;
		auto native = domain_detail::CreateHostNativeResources(manager);
		std::weak_ptr<NativeResources> observer = native;
		auto lease = native->TryAdmitWrite(0, 0);
		REQUIRE(lease.ok());
		retained.emplace(std::move(lease.value()));
		native.reset();
		REQUIRE_FALSE(observer.expired());
		REQUIRE(manager.GetUsedMemory() > baseline);
		retained.reset();
		REQUIRE(observer.expired());
		REQUIRE(manager.GetUsedMemory() == baseline);
	}
}

TEST_CASE("Host rejects original native provision without leaking or changing persistent directories",
          "[rocks_native_resources_migration]") {
	DBConfig config;
	config.SetOptionByName("memory_limit", "64MiB");
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	REQUIRE_THROWS_MATCHES(domain_detail::CreateHostNativeResources(manager), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto path = TestCreatePath("native-owner-denied");
	REQUIRE_THROWS_MATCHES(StorageDomain(fs, manager, path, 1), std::exception,
	                       ExceptionMatches(ExceptionType::OUT_OF_MEMORY, Catch::Contains("")));
	REQUIRE_FALSE(fs.DirectoryExists(path));
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Original bitmap merge preserves durable union and snapshot isolation under a native owner",
          "[rocks_bitmap_merge_migration]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	rocksdb::Options options;
	native->ConfigureDatabase(options);
	native->ConfigureColumnFamily(options);
	options.merge_operator = MakeBitmapMergeOperator({}, native);
	options.create_if_missing = true;
	const auto path = TestCreatePath("original-bitmap-merge");
	const auto key = codec::DeleteBitmapKey(7);
	DeleteBitmap first(7, 65536), second(7, 65536);
	const std::array<uint32_t, 2> first_positions {1, 3}, second_positions {3, 9};
	REQUIRE(first.AddDeleted(first_positions).ok());
	REQUIRE(second.AddDeleted(second_positions).ok());
	{
		std::unique_ptr<rocksdb::DB> db;
		REQUIRE(rocksdb::DB::Open(options, path, &db).ok());
		rocksdb::WriteOptions writes;
		writes.sync = true;
		REQUIRE(db->Merge(writes, key, codec::EncodeDeleteBitmap(first)).ok());
		const auto snapshot = db->GetSnapshot();
		REQUIRE(db->Merge(writes, key, codec::EncodeDeleteBitmap(second)).ok());
		std::string value;
		rocksdb::ReadOptions reads;
		reads.snapshot = snapshot;
		const auto old_status = db->Get(reads, key, &value);
		db->ReleaseSnapshot(snapshot);
		REQUIRE(old_status.ok());
		auto old = codec::DecodeDeleteBitmap(value, 7, 65536);
		REQUIRE(old.ok());
		REQUIRE(old.value().cardinality() == 2);
		REQUIRE_FALSE(old.value().Contains(9));
		REQUIRE(db->Flush(rocksdb::FlushOptions {}).ok());
	}
	std::unique_ptr<rocksdb::DB> db;
	REQUIRE(rocksdb::DB::Open(options, path, &db).ok());
	std::string value;
	REQUIRE(db->Get({}, key, &value).ok());
	auto merged = codec::DecodeDeleteBitmap(value, 7, 65536);
	REQUIRE(merged.ok());
	REQUIRE(merged.value().cardinality() == 3);
	REQUIRE(merged.value().Contains(1));
	REQUIRE(merged.value().Contains(3));
	REQUIRE(merged.value().Contains(9));
	REQUIRE(native->stats().active_merges == 0);
}

TEST_CASE("Original bitmap partial merge and debt retain chain admission and corrupt input rejection",
          "[rocks_bitmap_merge_migration]") {
	DeleteBitmap first(7, 100), second(7, 100);
	const std::array<uint32_t, 2> a {1, 2}, b {2, 3};
	REQUIRE(first.AddDeleted(a).ok());
	REQUIRE(second.AddDeleted(b).ok());
	const auto encoded_a = codec::EncodeDeleteBitmap(first);
	const auto encoded_b = codec::EncodeDeleteBitmap(second);
	const auto key = codec::DeleteBitmapKey(7);
	const std::deque<rocksdb::Slice> operands {encoded_a, encoded_b};
	auto merger = MakeBitmapMergeOperator();
	std::string value = "unchanged";
	REQUIRE(merger->PartialMergeMulti(key, operands, &value, nullptr));
	auto bitmap = codec::DecodeDeleteBitmap(value, 7, 100);
	REQUIRE(bitmap.ok());
	REQUIRE(bitmap.value().cardinality() == 3);
	value = "unchanged";
	REQUIRE_FALSE(merger->PartialMergeMulti(codec::DeleteBitmapKey(8), operands, &value, nullptr));
	REQUIRE(value == "unchanged");
	PositionSetResourceLimits limits;
	limits.max_work_units = 1;
	REQUIRE_FALSE(MakeBitmapMergeOperator(limits)->PartialMergeMulti(key, operands, &value, nullptr));
	REQUIRE(value == "unchanged");
	codec::MergeDebt debt;
	debt.operands = 1;
	debt.bytes = encoded_b.size();
	for (const auto &operand : operands) {
		auto payload = codec::InspectDeleteBitmapEnvelope(operand, 7);
		REQUIRE(payload.ok());
		auto usage = InspectPositionSet(payload.value(), 100);
		REQUIRE(usage.ok());
		REQUIRE(AddPositionSetChainInput(debt.chain_usage, debt.chain_bytes, debt.chain_inputs, usage.value(),
		                                 operand.size()));
	}
	auto encoded = codec::EncodeMergeDebt(7, debt);
	REQUIRE(encoded.size() == 72);
	auto decoded = codec::DecodeMergeDebt(encoded, 7);
	REQUIRE(decoded.ok());
	REQUIRE(decoded.value().chain_inputs == 2);
	REQUIRE(decoded.value().chain_bytes == encoded_a.size() + encoded_b.size());
	REQUIRE_FALSE(codec::DecodeMergeDebt(encoded, 8).ok());
	encoded[32] = 0; // The chain must contain a baseline plus every original operand.
	REQUIRE_FALSE(codec::DecodeMergeDebt(encoded, 7).ok());
}

TEST_CASE("Nonblocking merge admission preserves the original shared lane and owner lifetime",
          "[rocks_base_background_lane]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	auto native = domain_detail::CreateHostNativeResources(manager);
	std::weak_ptr<NativeResources> weak = native;
	auto first = native->TryAcquireMerge();
	REQUIRE(first);
	REQUIRE(native->stats().active_merges == 1);
	REQUIRE_FALSE(native->TryAcquireMerge());
	auto moved = std::move(first);
	first.reset();
	REQUIRE(native->stats().active_merges == 1);
	moved.reset();
	REQUIRE(native->stats().active_merges == 0);
	{
		auto blocking = native->AcquireMerge();
		REQUIRE_FALSE(native->TryAcquireMerge());
	}
	REQUIRE(native->stats().active_merges == 0);
	auto retained = native->TryAcquireMerge();
	native.reset();
	REQUIRE_FALSE(weak.expired());
	retained.reset();
	REQUIRE(weak.expired());
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Background discovery advances past a bounded prefix independently of the bitmap merge lane",
          "[rocks_base_background_discovery]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto domain =
	    make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                   TestCreatePath("base-background-discovery"), 1, StorageOptions {}, backend);
	auto create = domain->Begin();
	create->BeginStatement();
	auto definition = test_support::Definition();
	definition.tablets.clear();
	for (TabletId tablet = 1; tablet <= 69; ++tablet) {
		definition.tablets.push_back(tablet);
	}
	definition.base_storage.flush_wait_ms = 60000;
	const auto young = create->CreateTable(definition);
	auto due_definition = test_support::Definition();
	due_definition.base_storage.flush_wait_ms = 1;
	const auto due = create->CreateTable(due_definition);
	create->FinishStatement();
	REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		for (TabletId tablet = 1; tablet <= 69; ++tablet) {
			DataChunk data;
			test_support::Rows(data, manager.GetBufferAllocator(), {{int64_t(tablet), 10}});
			insert->Stage(young, tablet, MutationKind::INSERT, data, test_support::BOTH);
		}
		DataChunk data;
		test_support::Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(due, 1, MutationKind::INSERT, data, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	const auto baseline = manager.GetUsedMemory();
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	{
		auto lane = native->AcquireMerge();
		auto registration = runtime->Register(domain);
		std::this_thread::sleep_for(std::chrono::milliseconds(1100));
		// Unregister must not wait for the bitmap lane which this caller still holds.
		registration.reset();
		REQUIRE(native->stats().active_merges == 1);
	}
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	bool flushed = false;
	while (std::chrono::steady_clock::now() < deadline) {
		if (!domain->CaptureSnapshot()->BaseFiles(due, 1, 1).empty()) {
			flushed = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(flushed);
	registration.reset();
	runtime.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	const auto released_by = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	while (manager.GetUsedMemory() != baseline && std::chrono::steady_clock::now() < released_by) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	for (TabletId tablet = 1; tablet <= 69; ++tablet) {
		auto view = domain->CaptureSnapshot();
		REQUIRE(view->BaseFiles(young, tablet, 1).empty());
		REQUIRE(view->GetPendingBaseStats(young, tablet, 1).source_count == 1);
	}
}

TEST_CASE("Compaction discovery resumes across tables and tablets and releases bounded native ownership",
          "[rocks_debt_discovery]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions resources;
	resources.max_iterators = 1;
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("debt-discovery"), 1, options,
	                     backend);
	vector<RowGroupCompactionCandidate> expected;
	for (idx_t table_index = 0; table_index < 2; ++table_index) {
		auto create = domain.Begin();
		create->BeginStatement();
		auto definition = test_support::Definition();
		definition.tablets = {1, 255, 256, UINT64_MAX - 1};
		const auto table = create->CreateTable(definition);
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
		int64_t next_key = 0;
		for (const auto tablet : definition.tablets) {
			for (int64_t key = 1; key <= 2; ++key) {
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk row;
				test_support::Rows(row, manager.GetBufferAllocator(), {{++next_key, key * 10}});
				insert->Stage(table, tablet, MutationKind::INSERT, row, test_support::BOTH);
				insert->FinishStatement();
				REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
				expected.push_back({table, tablet, RowGroupId(key)});
			}
		}
	}
	auto view = domain.CaptureSnapshot();
	auto scan = view->OpenRowGroupCompactionScan({65536});
	REQUIRE(native->stats().active_iterators == 1);
	for (const auto &item : expected) {
		auto candidate = scan->Next();
		REQUIRE(candidate);
		REQUIRE(candidate->table_id == item.table_id);
		REQUIRE(candidate->tablet_id == item.tablet_id);
		REQUIRE(candidate->row_group_id == item.row_group_id);
	}
	REQUIRE_FALSE(scan->Next());
	REQUIRE_FALSE(scan->Next());
	REQUIRE(native->stats().active_iterators == 0);
	auto after = view->OpenRowGroupCompactionScan({65536}, expected[7]);
	REQUIRE(after->Next()->table_id == expected[8].table_id);
	after.reset();
	auto skip = expected[0];
	skip.row_group_id = UINT32_MAX - 1;
	auto next_tablet = view->OpenRowGroupCompactionScan({65536}, skip);
	REQUIRE(next_tablet->Next()->tablet_id == 255);
	next_tablet.reset();
	REQUIRE_THROWS(view->OpenRowGroupCompactionScan({65535}));
	for (const RowGroupCompactionCandidate bad :
	     {RowGroupCompactionCandidate {0, 1, 1}, {1, UINT64_MAX, 1}, {1, 1, 0}, {1, 1, UINT32_MAX}}) {
		REQUIRE_THROWS(view->OpenRowGroupCompactionScan({65536}, bad));
	}
	std::stop_source stop;
	auto cancelled = view->OpenRowGroupCompactionScan({65536, stop.get_token()});
	stop.request_stop();
	REQUIRE_THROWS(cancelled->Next());
	REQUIRE_THROWS(cancelled->Next());
	REQUIRE(native->stats().active_iterators == 0);
}

TEST_CASE("Sparse delete waits are scoped, bounded and expire without extending the first deadline",
          "[rocks_sparse_slots]") {
	SparseDeleteWaits waits;
	using Clock = SparseDeleteWaits::Clock;
	const auto start = Clock::now();
	const RowGroupCompactionCandidate key {1, 1, 1};
	REQUIRE_FALSE(waits.Defer(key, 200, 0, start));
	REQUIRE_FALSE(waits.Defer(key, 200, 2, start));
	REQUIRE(waits.Defer(key, 201, 2, start));
	REQUIRE(waits.Defer({2, 1, 1}, 200, 1, start));
	REQUIRE(waits.Defer({1, 2, 1}, 200, 1, start));
	for (idx_t group = 2; group <= SparseDeleteWaits::CAPACITY - 2; ++group) {
		REQUIRE(waits.Defer({1, 1, group}, 200, 1, start));
	}
	const RowGroupCompactionCandidate overflow {1, 1, 100};
	REQUIRE_FALSE(waits.Defer(overflow, 200, 1, start));
	waits.EndPass();
	REQUIRE(waits.Defer(key, 200, 1, start + std::chrono::seconds(9)));
	REQUIRE(waits.NextWake() == start + std::chrono::seconds(10));
	waits.Published({2, 1, 1});
	REQUIRE(waits.Defer(overflow, 200, 1, start + std::chrono::seconds(9)));
	waits.EndPass();
	waits.Expire(start + std::chrono::seconds(10));
	REQUIRE_FALSE(waits.Defer(key, 200, 1, start + std::chrono::seconds(10)));
	REQUIRE(waits.NextWake() == start + std::chrono::seconds(19));
	waits.Expire(Clock::time_point::max());
	REQUIRE_FALSE(waits.Defer(overflow, 200, 1, start + std::chrono::seconds(11)));
	REQUIRE(waits.NextWake() == Clock::time_point::max());
	REQUIRE_FALSE(waits.EndPass());
	SparseDeleteWaits partial_pass;
	REQUIRE(partial_pass.Defer(key, 200, 1, start));
	partial_pass.Expire(start + std::chrono::seconds(10));
	REQUIRE(partial_pass.EndPass());
	REQUIRE_FALSE(partial_pass.Defer(key, 200, 1, start + std::chrono::seconds(11)));
	REQUIRE_FALSE(partial_pass.EndPass());

	SparseDeleteWaits pacing;
	pacing.BeginCandidate(1, start);
	REQUIRE_FALSE(pacing.YieldRewrite());
	pacing.ContendedRewrite(1, start);
	pacing.BeginCandidate(2, start);
	REQUIRE_FALSE(pacing.YieldRewrite());
	pacing.BeginCandidate(1, start + std::chrono::milliseconds(149));
	REQUIRE(pacing.YieldRewrite());
	REQUIRE(pacing.RetryAt() == start + std::chrono::milliseconds(150));
	pacing.BeginCandidate(1, start + std::chrono::milliseconds(150));
	REQUIRE(pacing.RetryAt() == SparseDeleteWaits::Time::max());
	REQUIRE_FALSE(pacing.YieldRewrite());
}

TEST_CASE("Sparse automatic deletes respect deadline, explicit request and node pressure", "[rocks_sparse_auto]") {
	enum class Scenario { DEADLINE, EXPLICIT, PRESSURE, THRESHOLD, CLOSE, STOP, CROSS_THRESHOLD };
	const auto mode = GENERATE(Scenario::DEADLINE, Scenario::EXPLICIT, Scenario::PRESSURE, Scenario::THRESHOLD,
	                           Scenario::CLOSE, Scenario::STOP, Scenario::CROSS_THRESHOLD);
	using Clock = SparseDeleteWaits::Clock;
	const auto root = TestCreatePath("sparse-auto-" + std::to_string(static_cast<uint8_t>(mode)));
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, StorageOptions {}, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto tx = domain->Begin();
		tx->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
		for (auto &column : rows.data) {
			auto writer = FlatVector::Writer<int64_t>(column, 200);
			for (int64_t i = 1; i <= 200; ++i) {
				writer.WriteValue(i);
			}
		}
		tx->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
		tx->FinishStatement();
		REQUIRE(test_support::Commit(*tx).state == CommitState::COMMITTED);
	}
	test_support::FlushBase(*domain, table);
	auto old = domain->CaptureSnapshot();
	{
		auto change = domain->Begin();
		change->BeginStatement();
		DataChunk empty;
		for (int64_t i = 1; i <= (mode == Scenario::THRESHOLD ? 2 : 1); ++i) {
			auto target = old->Lookup(table, 1, EncodePrimaryKey(i)).value();
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
		}
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	shared_ptr<StorageDomain> other;
	std::unique_ptr<BaseMaintenanceRegistration> other_registration;
	if (mode == Scenario::DEADLINE) {
		other =
		    make_shared_ptr<StorageDomain>(fs, manager, TestCreatePath("sparse-peer"), 2, StorageOptions {}, backend);
		other_registration = runtime->Register(other);
	}
	const auto begin = Clock::now();
	auto due = Clock::time_point::max();
	auto registration = runtime->Register(domain);
	auto rewritten = [&]() {
		return domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(200)))->location.row_group_id != 1;
	};
	if (mode != Scenario::THRESHOLD) {
		while ((due = registration->NextRewriteCheck()) == Clock::time_point::max()) {
			REQUIRE(Clock::now() - begin < std::chrono::seconds(9));
			std::this_thread::sleep_for(std::chrono::milliseconds(20));
		}
		REQUIRE(Clock::now() < due);
		REQUIRE_FALSE(rewritten());
	}
	std::optional<NativeResources::PendingAccount> pressure;
	if (mode == Scenario::STOP) {
		registration->StopMaintenance(table, 1);
		REQUIRE_FALSE(rewritten());
	}
	if (mode == Scenario::EXPLICIT || mode == Scenario::STOP) {
		registration->ScheduleMaintenance(table, 1);
		REQUIRE(registration->WaitForMaintenance(table, 1).row_rewrites == 1);
	} else if (mode == Scenario::PRESSURE) {
		pressure.emplace(native, native->pending_node_soft_bytes());
	} else if (mode == Scenario::CROSS_THRESHOLD) {
		auto snapshot = domain->CaptureSnapshot();
		auto change = domain->Begin();
		change->BeginStatement();
		DataChunk empty, value;
		const auto removed = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).value();
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		const auto updated = snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(200))).value();
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(7777);
		change->Stage(table, 1, MutationKind::UPDATE, value, test_support::VALUE_ONLY, {&updated, 1});
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
		REQUIRE(snapshot->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	} else if (mode == Scenario::CLOSE) {
		registration.reset();
		REQUIRE_FALSE(rewritten());
		old.reset();
		domain.reset();
		auto reopened = make_shared_ptr<StorageDomain>(fs, manager, root, 1, StorageOptions {}, backend);
		REQUIRE_FALSE(reopened->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
		REQUIRE(reopened->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(200))));
		return;
	}
	while (!rewritten()) {
		REQUIRE(std::chrono::steady_clock::now() - begin < std::chrono::seconds(21));
		std::this_thread::sleep_for(std::chrono::milliseconds(50));
	}
	if (mode == Scenario::DEADLINE) {
		REQUIRE(Clock::now() >= due);
	} else {
		REQUIRE(Clock::now() < due);
		REQUIRE(Clock::now() - begin < std::chrono::seconds(10));
	}
	REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	REQUIRE_FALSE(domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	if (mode == Scenario::CROSS_THRESHOLD) {
		auto view = domain->CaptureSnapshot();
		REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
		const auto loc = view->Lookup(table, 1, EncodePrimaryKey(int64_t(200)))->location;
		auto row = view->Read(table, 1, loc.row_group_id, loc.ordinal, 1, test_support::BOTH);
		REQUIRE(row.metrics.delta_records == 0);
		REQUIRE(row.data.GetValue(1, 0) == Value::BIGINT(7777));
	}
}

TEST_CASE("Sparse delete slot overflow rewrites the next group without waiting", "[rocks_sparse_overflow]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 200;
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, TestCreatePath("sparse-overflow"), 1, options, backend);
	const auto table = test_support::Seed(*domain);
	constexpr idx_t count = SparseDeleteWaits::CAPACITY + 1;
	for (idx_t group = 0; group < count; ++group) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT});
		for (auto &column : rows.data) {
			auto writer = FlatVector::Writer<int64_t>(column, 200);
			for (idx_t i = 1; i <= 200; ++i) {
				writer.WriteValue(int64_t(group * 200 + i));
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	test_support::FlushBase(*domain, table);
	{
		auto view = domain->CaptureSnapshot();
		auto change = domain->Begin();
		change->BeginStatement();
		DataChunk empty;
		for (idx_t i = 0; i < count; ++i) {
			auto target = view->Lookup(table, 1, EncodePrimaryKey(int64_t(i * 200 + 1))).value();
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
		}
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
	while (domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(count * 200)))->location.row_group_id ==
	       count) {
		REQUIRE(std::chrono::steady_clock::now() < deadline);
		std::this_thread::sleep_for(std::chrono::milliseconds(25));
	}
	auto view = domain->CaptureSnapshot();
	REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2)))->location.row_group_id == 1);
	REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(count * 200 - 199))));
}

TEST_CASE("Original background worker absorbs Delta and bitmap debt beyond a bounded clean prefix",
          "[rocks_debt_background]") {
	const auto remove = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	NativeResourceOptions resources;
	resources.max_iterators = 1;
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	const auto root = TestCreatePath("debt-background-" + std::to_string(remove));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = test_support::Seed(*domain);
	for (int64_t group = 1; group <= 70; ++group) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk rows;
		test_support::Rows(rows, manager.GetBufferAllocator(),
		                   {{group * 2 - 1, group * 20 - 10}, {group * 2, group * 20}});
		insert->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	test_support::FlushBase(*domain, table);
	auto old = domain->CaptureSnapshot();
	const auto clean = old->BaseFiles(table, 1, 1);
	const auto target = old->Lookup(table, 1, EncodePrimaryKey(int64_t(139))).value();
	{
		auto change = domain->Begin();
		change->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(7777);
		change->Stage(table, 1, MutationKind::UPDATE, value, test_support::VALUE_ONLY, {&target, 1});
		if (remove) {
			const auto deleted = old->Lookup(table, 1, EncodePrimaryKey(int64_t(140))).value();
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&deleted, 1});
		}
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	auto debt = domain->CaptureSnapshot();
	REQUIRE(debt->Read(table, 1, 70, 0, 1, test_support::BOTH).metrics.delta_records > 0);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
	bool absorbed = false;
	while (std::chrono::steady_clock::now() < deadline) {
		auto view = domain->CaptureSnapshot();
		const auto now = view->Lookup(table, 1, EncodePrimaryKey(int64_t(139))).value();
		auto row = view->Read(table, 1, now.location.row_group_id, now.location.ordinal, 1, test_support::BOTH);
		if (row.metrics.delta_records == 0 && (!remove || now.location.row_group_id != 70)) {
			absorbed = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	registration.reset();
	runtime.reset();
	REQUIRE(absorbed);
	auto current = domain->CaptureSnapshot();
	const auto now = current->Lookup(table, 1, EncodePrimaryKey(int64_t(139))).value();
	REQUIRE((now.location.row_group_id != 70) == remove);
	REQUIRE(current->BaseFiles(table, 1, 1) == clean);
	REQUIRE(current->Read(table, 1, now.location.row_group_id, now.location.ordinal, 1, test_support::BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == 7777);
	REQUIRE(bool(current->Lookup(table, 1, EncodePrimaryKey(int64_t(140)))) == !remove);
	REQUIRE(old->Read(table, 1, 70, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 1390);
	REQUIRE(debt->Read(table, 1, 70, 0, 1, test_support::BOTH).metrics.delta_records > 0);
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	current.reset();
	debt.reset();
	old.reset();
	domain.reset();
	StorageDomain reopened(fs, manager, root, 1, options, backend);
	auto restored = reopened.CaptureSnapshot();
	const auto position = restored->Lookup(table, 1, EncodePrimaryKey(int64_t(139))).value();
	REQUIRE(position.location == now.location);
	auto row =
	    restored->Read(table, 1, position.location.row_group_id, position.location.ordinal, 1, test_support::BOTH);
	REQUIRE(row.metrics.delta_records == 0);
	REQUIRE(row.data.GetValue(1, 0).GetValue<int64_t>() == 7777);
	REQUIRE(bool(restored->Lookup(table, 1, EncodePrimaryKey(int64_t(140)))) == !remove);
}

TEST_CASE("Node maintenance automatically relocates fragmented Base files and defers GC for old snapshots",
          "[rocks_base_background_fragmentation]") {
	const bool paused = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base_storage.fragmentation_min_bytes = 1;
	const auto root = TestCreatePath("base-background-fragmentation-" + std::to_string(paused));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = test_support::Seed(*domain);
	for (int64_t key = 1; key <= 3; ++key) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		test_support::Rows(data, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	test_support::FlushBase(*domain, table);
	auto old = domain->CaptureSnapshot();
	const auto source = old->BaseFiles(table, 1, 3).at(0);
	const auto location = old->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location;
	{
		auto move = domain->Begin();
		move->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 2;
		const std::array<RowGroupId, 2> selected {1, 2};
		move->StageBaseRelocation(table, 1, selected, limits);
		move->FinishStatement();
		REQUIRE(test_support::Commit(*move).state == CommitState::COMMITTED);
	}
	const auto fragmented = domain->CaptureSnapshot()->GetBaseFileFragmentation(source, 1);
	REQUIRE(fragmented.dead_bytes > source.file_size / 2);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	if (paused) {
		registration->StopMaintenance(table, 1);
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	bool changed = false;
	while (std::chrono::steady_clock::now() < deadline) {
		auto current = domain->CaptureSnapshot();
		if (current->BaseFiles(table, 1, 3).at(0) != source) {
			changed = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(changed);
	{
		auto current = domain->CaptureSnapshot();
		const auto replacement = current->BaseFiles(table, 1, 3).at(0);
		REQUIRE(current->GetBaseFileState(replacement, 1)->level == BaseFileLevel::L1);
		REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))->location == location);
		REQUIRE(current->Read(table, 1, 3, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 30);
		REQUIRE(current->GetBaseFileState(source, 1)->references == 0);
		REQUIRE(current->GetPendingBaseBytes() == 0);
	}
	REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(fs.FileExists(fs.JoinPath(root, source.relative_locator)));
	old.reset();
	const auto reclaimed_by = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (fs.FileExists(fs.JoinPath(root, source.relative_locator)) &&
	       std::chrono::steady_clock::now() < reclaimed_by) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, source.relative_locator)));
	registration.reset();
	runtime.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
}

TEST_CASE("Pending tablet soft water flushes young active data without waiting for age",
          "[rocks_pending_pressure_tablet]") {
	bool below = false;
	SECTION("exactly at the raw146byte soft water") {
	}
	SECTION("one byte below soft water stays pending") {
		below = true;
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions resources;
	resources.pending_tablet_soft_bytes = below ? 147 : 146;
	resources.pending_tablet_resume_bytes = 73;
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base_storage.flush_wait_ms = 60000;
	auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                             TestCreatePath("pending-pressure-tablet"), 1, options, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		test_support::Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, data, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 146);
	REQUIRE((domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) >= resources.pending_tablet_soft_bytes) ==
	        !below);
	REQUIRE_FALSE(domain->CaptureSnapshot()->RowGroup(table, 1, 1).sealed);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	if (below) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1100));
		registration.reset();
		REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 146);
		REQUIRE(domain->CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
		return;
	}
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (domain->CaptureSnapshot()->GetPendingBaseBytes() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	REQUIRE(domain->CaptureSnapshot()->RowGroup(table, 1, 1).sealed);
	REQUIRE_FALSE(domain->CaptureSnapshot()->BaseFiles(table, 1, 1).empty());
}

TEST_CASE("Node pending soft water includes read only observations without scheduling their writes",
          "[rocks_pending_pressure_node]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	NativeResourceOptions resources;
	resources.pending_node_soft_bytes = 292;
	resources.pending_node_hard_bytes = 584;
	resources.pending_node_resume_bytes = 146;
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base_storage.flush_wait_ms = 60000;
	const auto read_root = TestCreatePath("pending-pressure-node-readonly");
	const auto write_root = TestCreatePath("pending-pressure-node-writable");
	const auto insert = [&](StorageDomain &domain, TableId table) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk data;
		test_support::Rows(data, manager.GetBufferAllocator(), {{1, 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, data, test_support::BOTH);
		transaction->FinishStatement();
		REQUIRE(test_support::Commit(*transaction).state == CommitState::COMMITTED);
	};
	TableId read_table;
	{
		StorageDomain seed(fs, manager, read_root, 1, options, backend);
		read_table = test_support::Seed(seed);
		insert(seed, read_table);
	}
	StorageOptions readonly = options;
	readonly.read_only = true;
	auto observed = make_shared_ptr<StorageDomain>(fs, manager, read_root, 1, readonly, backend);
	auto writable = make_shared_ptr<StorageDomain>(fs, manager, write_root, 1, options, backend);
	const auto table = test_support::Seed(*writable);
	insert(*writable, table);
	const auto read_bytes = observed->CaptureSnapshot()->GetPendingBaseBytes();
	const auto write_bytes = writable->CaptureSnapshot()->GetPendingBaseBytes();
	REQUIRE(read_bytes < resources.pending_node_soft_bytes);
	REQUIRE(write_bytes < resources.pending_node_soft_bytes);
	REQUIRE(read_bytes + write_bytes == resources.pending_node_soft_bytes);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(writable);
	auto observation = runtime->Register(observed);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
	while (writable->CaptureSnapshot()->GetPendingBaseBytes() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(writable->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	REQUIRE(observed->CaptureSnapshot()->GetPendingBaseBytes() == read_bytes);
	REQUIRE(observed->Metrics().write_attempts == 0);
	REQUIRE(observed->CaptureSnapshot()->BaseFiles(read_table, 1, 1).empty());
}

TEST_CASE("Pending soft water configuration rejects zero and unaddressable values before provisioning",
          "[rocks_pending_pressure_options]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	for (const auto value : {uint64_t(0), UINT64_MAX}) {
		NativeResourceOptions options;
		options.pending_tablet_soft_bytes = value;
		REQUIRE_THROWS(domain_detail::CreateHostNativeResources(manager, options));
		options = {};
		options.pending_node_soft_bytes = value;
		REQUIRE_THROWS(domain_detail::CreateHostNativeResources(manager, options));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Original maintenance producer merges healthy L0 scopes with no async workers", "[rocks_l0_background]") {
	const auto read_only = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base_storage.l0_merge_min_bytes = 1;
	const auto root = TestCreatePath("l0-background-" + std::to_string(read_only));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = test_support::Seed(*domain, true);
	int64_t value = 0;
	for (TabletId tablet : {1, 2}) {
		for (RowGroupId group : {1, 2}) {
			auto insert = domain->Begin();
			insert->BeginStatement();
			DataChunk rows;
			++value;
			test_support::Rows(rows, manager.GetBufferAllocator(), {{value, value * 10}});
			insert->Stage(table, tablet, MutationKind::INSERT, rows, test_support::BOTH);
			insert->FinishStatement();
			REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
			test_support::FlushBase(*domain, table, tablet, group);
		}
	}
	auto old = domain->CaptureSnapshot();
	const auto file = old->BaseFiles(table, 1, 1).at(0);
	if (read_only) {
		old.reset();
		domain.reset();
		options.read_only = true;
		domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	}
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	if (read_only) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	} else {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while ((domain->CaptureSnapshot()->GetL0BaseFileUsage(table, 1).files ||
		        domain->CaptureSnapshot()->GetL0BaseFileUsage(table, 2).files) &&
		       std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	}
	registration.reset();
	runtime.reset();
	for (TabletId tablet : {1, 2}) {
		auto view = domain->CaptureSnapshot();
		REQUIRE(view->GetL0BaseFileUsage(table, tablet).files == (read_only ? 2 : 0));
		if (!read_only) {
			REQUIRE(view->BaseFiles(table, tablet, 1).at(0) == view->BaseFiles(table, tablet, 2).at(0));
			REQUIRE(view->GetBaseFileState(view->BaseFiles(table, tablet, 1).at(0), tablet)->level ==
			        BaseFileLevel::L1);
		}
	}
	if (!read_only) {
		REQUIRE(old->BaseFiles(table, 1, 1).at(0) == file);
		REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		REQUIRE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
}

TEST_CASE("Original bitmap codec and catalog merge accept the new RG row domain above the debt trigger",
          "[rocks_rg_geometry_bitmap]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	DeleteBitmap bitmap(1, 524288);
	std::vector<uint32_t> deleted;
	for (uint32_t row = 0; row < 524288; row += 2) {
		deleted.push_back(row);
	}
	REQUIRE(bitmap.AddDeleted(deleted).ok());
	const auto encoded = codec::EncodeDeleteBitmap(bitmap);
	REQUIRE(encoded.size() > StorageOptions {}.bitmap_merge_max_bytes);
	const auto root = TestCreatePath("rg-geometry-bitmap");
	{
		DomainCore core(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		rocksdb::WriteBatch batch;
		REQUIRE(batch.Merge(BitmapKey(1, 1, 1, 1), encoded).ok());
		REQUIRE(core.Write(batch).ok());
		const auto merged = core.GetRequired({}, BitmapKey(1, 1, 1, 1));
		auto restored = codec::DecodeDeleteBitmap(merged, 1, 524288);
		REQUIRE(restored.ok());
		REQUIRE(restored.value().cardinality() == 262144);
		REQUIRE(restored.value().Contains(524286));
		REQUIRE_FALSE(restored.value().Contains(524287));
	}
	StorageOptions options;
	options.read_only = true;
	DomainCore reopened(fs, manager, root, 1, options, NativeDeltaOptions {});
	auto restored = codec::DecodeDeleteBitmap(reopened.GetRequired({}, BitmapKey(1, 1, 1, 1)), 1, 524288);
	REQUIRE(restored.ok());
	REQUIRE(restored.value().cardinality() == 262144);
}

TEST_CASE("Tablet hard water releases commit locks preserves hysteresis cancellation and original conflicts",
          "[rocks_pending_pressure_hard]") {
	const auto cancel = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	NativeResourceOptions resources;
	resources.pending_tablet_soft_bytes = 438;
	resources.pending_tablet_hard_bytes = 584;
	resources.pending_tablet_resume_bytes = 146;
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, TestCreatePath("pending-hard-" + std::to_string(cancel)), 1, options, backend);
	const auto table = test_support::Seed(domain);
	auto stage = [&](int64_t key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		insert->FinishStatement();
		return insert;
	};
	for (int64_t key : {1, 2, 3}) {
		auto insert = stage(key);
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 438);
	auto run_waiter = [&](int64_t key, bool cancelled, bool flush, RowGroupId group) {
		auto insert = stage(key);
		auto prepared = insert->PrepareCommit();
		std::stop_source stop;
		std::mutex lock;
		std::condition_variable changed;
		idx_t checks = 0;
		bool done = false;
		std::exception_ptr error;
		CommitOutcome outcome {};
		std::thread writer([&] {
			try {
				outcome = insert->Commit(*prepared, stop.get_token(), [&] {
					if (!domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1)) {
						throw InternalException("Missing pending data while waiting");
					}
					std::lock_guard<std::mutex> guard(lock);
					++checks;
					changed.notify_all();
				});
			} catch (...) {
				error = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(lock);
			done = true;
			changed.notify_all();
		});
		struct Join {
			std::thread &writer;
			std::stop_source &stop;
			~Join() {
				stop.request_stop();
				if (writer.joinable()) {
					writer.join();
				}
			}
		} join {writer, stop};
		{
			std::unique_lock<std::mutex> guard(lock);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= 2; }));
			REQUIRE_FALSE(done);
		}
		REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(key)));
		if (flush) {
			test_support::FlushBase(domain, table, 1, group);
		}
		if (cancelled) {
			stop.request_stop();
		}
		{
			std::unique_lock<std::mutex> guard(lock);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
		}
		writer.join();
		if (cancelled) {
			REQUIRE(error);
		} else {
			if (error) {
				std::rethrow_exception(error);
			}
			REQUIRE(outcome.state == CommitState::REJECTED);
		}
		prepared.reset();
		insert->Rollback();
		REQUIRE_FALSE(domain.NeedsRecovery());
		REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(key)));
	};
	run_waiter(4, cancel, !cancel, 1);
	if (cancel) {
		test_support::FlushBase(domain, table, 1, 1);
	}
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 292);
	run_waiter(4, false, true, 2);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 146);
	auto retry = stage(4);
	REQUIRE(test_support::Commit(*retry).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 292);
	REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
}

TEST_CASE("Tablet hard water rejects self-sized batches and validates configured hysteresis before reservation",
          "[rocks_pending_pressure_hard_guards]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	for (uint32_t mode = 0; mode < 4; ++mode) {
		NativeResourceOptions invalid;
		if (mode == 0) {
			invalid.pending_tablet_hard_bytes = invalid.pending_tablet_soft_bytes;
		}
		if (mode == 1) {
			invalid.pending_tablet_resume_bytes = invalid.pending_tablet_soft_bytes;
		}
		if (mode == 2) {
			invalid.pending_tablet_hard_bytes = UINT64_MAX;
		}
		if (mode == 3) {
			invalid.pending_tablet_hard_bytes = 0;
		}
		REQUIRE_THROWS(domain_detail::CreateHostNativeResources(manager, invalid));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	NativeResourceOptions resources;
	REQUIRE(resources.pending_tablet_hard_bytes == 1ULL << 30);
	REQUIRE(resources.pending_tablet_resume_bytes == 256ULL << 20);
	resources.pending_tablet_soft_bytes = 438;
	resources.pending_tablet_hard_bytes = 584;
	resources.pending_tablet_resume_bytes = 0;
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, resources);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("pending-hard-guards"), 1,
	                     StorageOptions {}, backend);
	const auto table = test_support::Seed(domain);
	for (uint32_t mode = 0; mode < 3; ++mode) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		for (int64_t key = 1; key <= (mode == 0 ? 4 : 1); ++key) {
			DataChunk row;
			test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		}
		insert->FinishStatement();
		auto prepared = insert->PrepareCommit();
		const auto attempts = domain.Metrics().write_attempts;
		if (mode == 0) {
			REQUIRE_THROWS_MATCHES(insert->Commit(*prepared), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("hard limit")));
		} else if (mode == 1) {
			std::stop_source stop;
			stop.request_stop();
			REQUIRE_THROWS_MATCHES(insert->Commit(*prepared, stop.get_token()), std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancelled")));
		} else {
			REQUIRE_THROWS_MATCHES(insert->Commit(*prepared, {}, [] { throw InterruptException("deadline"); }),
			                       std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("deadline")));
		}
		REQUIRE_FALSE(domain.NeedsRecovery());
		REQUIRE(domain.Metrics().write_attempts == attempts);
		prepared.reset();
		insert->Rollback();
		REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes() == 0);
		REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	}
}
TEST_CASE("Memory watermarks preserve exact boundaries and Native write expansion estimates",
          "[rocks_memory_watermarks]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE_FALSE(native->MemoryPressure(69, 100));
	REQUIRE(native->MemoryPressure(70, 100));
	REQUIRE_FALSE(native->MemoryWriteMustWait(89, 100));
	REQUIRE(native->MemoryWriteMustWait(90, 100));
	REQUIRE(native->MemoryWriteMustWait(70, 100));
	REQUIRE(native->MemoryWriteMustWait(51, 100));
	REQUIRE_FALSE(native->MemoryWriteMustWait(50, 100));
	REQUIRE(native->MemoryWriteMustWait(60, 100, 30));
	REQUIRE(native->MemoryCanRecover(50, 100, 39));
	REQUIRE_FALSE(native->MemoryCanRecover(51, 100, 1));
	REQUIRE_FALSE(native->MemoryCanRecover(50, 100, 40));
	REQUIRE_FALSE(native->MemoryWriteMustWait(0, UINT64_MAX));
	REQUIRE(native->MemoryWriteMustWait(UINT64_MAX, UINT64_MAX));
	REQUIRE_FALSE(native->MemoryWriteMustWait(UINT64_MAX / 2, UINT64_MAX));
	REQUIRE(native->MemoryWriteMustWait(0, UINT64_MAX, UINT64_MAX));
	REQUIRE_FALSE(native->MemoryWriteMustWait(0, 101));
	REQUIRE_FALSE(native->MemoryWriteMustWait(90, 101));
	REQUIRE(native->MemoryWriteMustWait(91, 101));
	REQUIRE_FALSE(native->MemoryWriteMustWait(50, 101));
	const auto pending = native->EstimateWrite(1024 + 8ULL * 1024 * 1024, 2, 8ULL << 20);
	REQUIRE(pending.ok());
	REQUIRE(pending.value().host_bytes == 128ULL << 20);
	REQUIRE(pending.value().fixed_bytes == (40ULL << 20) + 1024 * 16 + 2 * 512);
	REQUIRE_FALSE(native->EstimateWrite(UINT64_MAX, 1).ok());
	for (idx_t mode = 0; mode < 3; ++mode) {
		NativeResourceOptions invalid;
		if (mode == 0) {
			invalid.memory_resume_percent = 0;
		}
		if (mode == 1) {
			invalid.memory_soft_percent = invalid.memory_hard_percent;
		}
		if (mode == 2) {
			invalid.memory_hard_percent = 101;
		}
		REQUIRE_THROWS(domain_detail::CreateHostNativeResources(manager, invalid));
	}
}

TEST_CASE("A prepared write cannot wait for its own memory to become recoverable", "[rocks_memory_self_wait]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("memory-self-wait"), 1);
	const auto table = test_support::Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk row;
	test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
	transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	struct Restore {
		BufferManager &manager;
		idx_t limit;
		~Restore() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	manager.SetMemoryLimit(manager.GetUsedMemory());
	const auto attempts = domain.Metrics().write_attempts;
	idx_t checks = 0;
	REQUIRE_THROWS_MATCHES(
	    transaction->Commit(*prepared, {},
	                        [&] {
		                        if (++checks > 2) {
			                        throw InterruptException("unexpected memory self wait");
		                        }
	                        }),
	    std::exception,
	    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("cannot reach memory recovery")));
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(domain.NeedsRecovery());
	prepared.reset();
	transaction->Rollback();
	manager.SetMemoryLimit(restore.limit);
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
}

TEST_CASE("Memory pressure after Native admission releases its lease and pending grant before retrying",
          "[rocks_memory_publication_race][rocks_disk_publication_race]") {
	const auto stale = GENERATE(false, true);
	const auto disk_race = GENERATE(false, true);
	using namespace migration::storage_common;
	class InjectAdmission final : public WorkspaceMemoryAdmission {
	public:
		explicit InjectAdmission(BufferManager &manager) : delegate(manager) {
		}
		StorageStatus reserveWorkspaceMemory(uint64_t bytes, const OperationContext &context) override {
			return tryReserveWorkspaceMemory(bytes, context);
		}
		StorageStatus tryReserveWorkspaceMemory(uint64_t bytes, const OperationContext &context) override {
			auto result = delegate.tryReserveWorkspaceMemory(bytes, context);
			if (result.isOk() && armed) {
				armed = false;
				inject();
			}
			return result;
		}
		StorageStatus releaseWorkspaceMemory(uint64_t bytes) override {
			return delegate.releaseWorkspaceMemory(bytes);
		}
		uint64_t workspaceMemoryBytes() const override {
			return delegate.workspaceMemoryBytes();
		}
		uint64_t peakWorkspaceMemoryBytes() const override {
			return delegate.peakWorkspaceMemoryBytes();
		}
		uint64_t maximumWorkspaceMemoryBytes() const override {
			return delegate.maximumWorkspaceMemoryBytes();
		}
		domain_detail::HostNativeAdmission delegate;
		bool armed = false;
		std::function<void()> inject;
	};
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto admission = std::make_shared<InjectAdmission>(manager);
	auto created = NativeResources::Create(admission);
	REQUIRE(created.ok());
	auto native = created.value();
	NativeDeltaOptions backend;
	backend.native_resources = native;
	ControlledDiskFileSystem disk("publication-volume");
	BoundFileSystem fs(disk, db.instance->GetContext());
	StorageDomain domain(fs, manager,
	                     TestCreatePath("publication-race-" + std::to_string(stale) + "-" + std::to_string(disk_race)),
	                     1, StorageOptions {}, backend);
	const auto table = test_support::Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk row;
	test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
	transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	struct Restore {
		BufferManager &manager;
		idx_t limit;
		~Restore() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	const auto capacity = manager.GetUsedMemory() * 4;
	manager.SetMemoryLimit(capacity);
	std::unique_ptr<StorageReservation> pressure;
	admission->inject = [&] {
		if (disk_race) {
			disk.available = disk.capacity * 9 / 100;
		} else {
			pressure =
			    std::make_unique<StorageReservation>(manager, capacity - capacity / 10 - manager.GetUsedMemory());
		}
	};
	admission->armed = true;
	const auto attempts = domain.Metrics().write_attempts;
	idx_t checks = 0;
	const auto outcome = transaction->Commit(*prepared, {}, [&] {
		if (++checks == 2) {
			REQUIRE(domain.Metrics().write_attempts == attempts);
			REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
			REQUIRE(native->pending_node_bytes() == 0);
			pressure.reset();
			disk.available = disk.capacity / 2;
			if (stale) {
				test_support::Seed(domain);
			}
		}
		if (checks > 3) {
			throw InterruptException("publication pressure failed to recover");
		}
	});
	admission->inject = {};
	REQUIRE(outcome.state == (stale ? CommitState::REJECTED : CommitState::COMMITTED));
	REQUIRE(checks == 2);
	REQUIRE_FALSE(admission->armed);
	REQUIRE(domain.Metrics().write_attempts == attempts + 1);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->pending_node_bytes() == (stale ? 0 : 146));
	REQUIRE(bool(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))) == !stale);
}

TEST_CASE("Host memory hard pressure waits before WAL and retains hysteresis until recovery or cancellation",
          "[rocks_memory_hard_commit]") {
	const auto cancel = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath("memory-hard-commit-" + std::to_string(cancel)), 1, StorageOptions {}, backend);
	const auto table = test_support::Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk row;
	test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
	transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	StorageDomain other(FileSystem::GetFileSystem(*db.instance), manager,
	                    TestCreatePath("memory-hard-other-" + std::to_string(cancel)), 2, StorageOptions {}, backend);
	auto other_transaction = other.Begin();
	other_transaction->BeginStatement();
	other_transaction->SetCatalogRecord(7, "must wait for shared memory recovery");
	other_transaction->FinishStatement();
	auto other_prepared = other_transaction->PrepareCommit();
	const auto base = manager.GetUsedMemory();
	struct Restore {
		BufferManager &manager;
		idx_t limit;
		~Restore() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	const auto capacity = base * 4;
	manager.SetMemoryLimit(capacity);
	StorageReservation pressure(manager, capacity - capacity / 10 - base);
	const auto attempts = domain.Metrics().write_attempts;
	std::stop_source stop;
	std::mutex mutex;
	std::condition_variable changed;
	idx_t checks = 0;
	bool done = false;
	CommitOutcome outcome {};
	std::exception_ptr error;
	std::thread writer([&] {
		try {
			outcome = transaction->Commit(*prepared, stop.get_token(), [&] {
				std::lock_guard<std::mutex> guard(mutex);
				++checks;
				changed.notify_all();
			});
		} catch (...) {
			error = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(mutex);
		done = true;
		changed.notify_all();
	});
	struct Join {
		std::thread &writer;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} join {writer, stop};
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= 3; }));
		REQUIRE_FALSE(done);
	}
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	pressure.Resize(capacity * 7 / 10 - base);
	{
		std::unique_lock<std::mutex> guard(mutex);
		const auto target = checks + 3;
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= target; }));
		REQUIRE_FALSE(done);
	}
	REQUIRE(domain.Metrics().write_attempts == attempts);
	const auto other_attempts = other.Metrics().write_attempts;
	idx_t other_checks = 0;
	REQUIRE_THROWS_MATCHES(
	    other_transaction->Commit(*other_prepared, {},
	                              [&] {
		                              if (++other_checks >= 2) {
			                              throw InterruptException("shared memory hysteresis observed");
		                              }
	                              }),
	    std::exception, ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("shared memory hysteresis")));
	REQUIRE(other.Metrics().write_attempts == other_attempts);
	REQUIRE_FALSE(other.CaptureSnapshot()->CatalogRecord(7));
	other_prepared.reset();
	other_transaction->Rollback();
	if (cancel) {
		stop.request_stop();
	} else {
		pressure.Resize(capacity * 45 / 100 - base);
	}
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done; }));
	}
	writer.join();
	if (cancel) {
		REQUIRE(error);
		REQUIRE(domain.Metrics().write_attempts == attempts);
		prepared.reset();
		transaction->Rollback();
	} else {
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(outcome.state == CommitState::COMMITTED);
		REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
	}
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Memory pressure triggers young pending maintenance with soft and hard host occupancy",
          "[rocks_memory_background]") {
	const auto hard = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base_storage.flush_wait_ms = 60000;
	auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                             TestCreatePath("memory-background-" + std::to_string(hard)), 1,
	                                             options, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain->CaptureSnapshot();
	const auto location = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
	REQUIRE(old->BaseFiles(table, 1, 1).empty());
	REQUIRE_FALSE(old->RowGroup(table, 1).sealed);
	struct Restore {
		BufferManager &manager;
		idx_t limit;
		~Restore() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	const auto base = manager.GetUsedMemory();
	const auto capacity = base * 4;
	manager.SetMemoryLimit(capacity);
	StorageReservation pressure(manager, capacity / 100 * (hard ? 91 : 75) - base);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	registration.reset();
	runtime.reset();
	REQUIRE(native->pending_node_bytes() == 0);
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1, 1).size() == 1);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == location);
	REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->stats().active_merges == 0);
}

TEST_CASE("A blocked growing batch makes original background flush young data below the soft water",
          "[rocks_pending_pressure_hard_background][rocks_pending_node_background]") {
	const auto node = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	NativeResourceOptions resources;
	if (node) {
		resources.pending_node_soft_bytes = 438;
		resources.pending_node_hard_bytes = 584;
		resources.pending_node_resume_bytes = 146;
	} else {
		resources.pending_tablet_soft_bytes = 438;
		resources.pending_tablet_hard_bytes = 584;
		resources.pending_tablet_resume_bytes = 146;
	}
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto domain = make_shared_ptr<StorageDomain>(
	    fs, manager, TestCreatePath("pending-hard-background-" + std::to_string(node)), 1, StorageOptions {}, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	REQUIRE_FALSE(domain->CaptureSnapshot()->RowGroup(table, 1, 1).sealed);
	auto insert = domain->Begin();
	insert->BeginStatement();
	for (int64_t key : {2, 3, 4}) {
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
	}
	insert->FinishStatement();
	auto prepared = insert->PrepareCommit();
	std::stop_source stop;
	std::mutex lock;
	std::condition_variable changed;
	idx_t checks = 0;
	bool done = false;
	CommitOutcome outcome {};
	std::exception_ptr error;
	std::thread writer([&] {
		try {
			outcome = insert->Commit(*prepared, stop.get_token(), [&] {
				std::lock_guard<std::mutex> guard(lock);
				++checks;
				changed.notify_all();
			});
		} catch (...) {
			error = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(lock);
		done = true;
		changed.notify_all();
	});
	struct Join {
		std::thread &writer;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} join {writer, stop};
	{
		std::unique_lock<std::mutex> guard(lock);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= 2; }));
		REQUIRE_FALSE(done);
	}
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	{
		std::unique_lock<std::mutex> guard(lock);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(8), [&] { return done; }));
	}
	writer.join();
	registration.reset();
	runtime.reset();
	if (error) {
		std::rethrow_exception(error);
	}
	REQUIRE(outcome.state == CommitState::REJECTED);
	prepared.reset();
	insert->Rollback();
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 0);
	REQUIRE(domain->CaptureSnapshot()->RowGroup(table, 1, 1).sealed);
	REQUIRE(domain->CaptureSnapshot()->Read(table, 1, 1, 0, 1, test_support::BOTH).data.size() == 1);
	REQUIRE(native->stats().active_merges == 0);
}

TEST_CASE("Base background flush progresses while the bitmap merge lease is occupied",
          "[rocks_base_bitmap_lane_progress]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	auto domain =
	    make_shared_ptr<StorageDomain>(fs, manager, TestCreatePath("base-bitmap-lane-progress"), 1, options, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	auto lane = native->TryAcquireMerge();
	REQUIRE(lane);
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < end) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	const bool progressed = native->pending_node_bytes() == 0;
	const auto held = native->stats().active_merges;
	lane.reset();
	registration.reset();
	runtime.reset();
	REQUIRE(progressed);
	REQUIRE(held == 1);
	REQUIRE(domain->CaptureSnapshot()->BaseFiles(table, 1, 1).size() == 1);
	REQUIRE(native->stats().active_merges == 0);
}

TEST_CASE("Continuous pending producers remain bounded and progress through original background hard backpressure",
          "[rocks_pending_continuous_background]") {
	const auto node = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	NativeResourceOptions resources;
	if (node) {
		resources.pending_node_soft_bytes = 438;
		resources.pending_node_hard_bytes = 584;
		resources.pending_node_resume_bytes = 146;
	} else {
		resources.pending_tablet_soft_bytes = 438;
		resources.pending_tablet_hard_bytes = 584;
		resources.pending_tablet_resume_bytes = 146;
	}
	auto native = domain_detail::CreateHostNativeResources(manager, resources);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	const auto root = TestCreatePath("pending-continuous-" + std::to_string(node));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = test_support::Seed(*domain);
	std::stop_source stop;
	std::mutex mutex;
	std::condition_variable changed;
	int64_t active_key = 0;
	idx_t checks = 0, committed = 0, rejected = 0;
	bool done = false;
	std::exception_ptr error;
	vector<RowLocation> locations;
	std::thread writer([&] {
		try {
			for (int64_t key = 1; key <= 24; ++key) {
				bool published = false;
				for (idx_t attempt = 0; attempt < 128 && !stop.stop_requested(); ++attempt) {
					auto insert = domain->Begin();
					insert->BeginStatement();
					DataChunk row;
					test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
					insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
					insert->FinishStatement();
					const auto location = insert->Lookup(table, 1, EncodePrimaryKey(key))->location;
					auto prepared = insert->PrepareCommit();
					{
						std::lock_guard<std::mutex> guard(mutex);
						active_key = key;
						checks = 0;
					}
					const auto outcome = insert->Commit(*prepared, stop.get_token(), [&] {
						std::lock_guard<std::mutex> guard(mutex);
						++checks;
						changed.notify_all();
					});
					if (outcome.state == CommitState::UNKNOWN) {
						throw InternalException("Continuous producer must not retry UNKNOWN");
					}
					if (outcome.state == CommitState::COMMITTED) {
						locations.push_back(location);
						std::lock_guard<std::mutex> guard(mutex);
						++committed;
						published = true;
						break;
					}
					insert->Rollback();
					std::lock_guard<std::mutex> guard(mutex);
					++rejected;
				}
				if (!published) {
					throw InternalException("Continuous producer exhausted its bounded retries");
				}
			}
		} catch (...) {
			error = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(mutex);
		done = true;
		changed.notify_all();
	});
	struct Join {
		std::thread &writer;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} join {writer, stop};
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(
		    changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || (active_key == 4 && checks >= 2); }));
		REQUIRE_FALSE(done);
		REQUIRE(committed == 3);
	}
	const auto attempts = domain->Metrics().write_attempts;
	REQUIRE(native->pending_node_bytes() == 438);
	REQUIRE_FALSE(domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
	{
		std::unique_lock<std::mutex> guard(mutex);
		const auto target = checks + 2;
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= target; }));
		REQUIRE_FALSE(done);
	}
	REQUIRE(domain->Metrics().write_attempts == attempts);
	auto old = domain->CaptureSnapshot();
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(50);
	{
		std::unique_lock<std::mutex> guard(mutex);
		while (!done && std::chrono::steady_clock::now() < deadline) {
			REQUIRE(native->pending_node_bytes() < 584);
			changed.wait_for(guard, std::chrono::milliseconds(20));
		}
		REQUIRE(done);
		REQUIRE(committed == 24);
		CAPTURE(rejected);
	}
	writer.join();
	if (error) {
		std::rethrow_exception(error);
	}
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < deadline) {
		REQUIRE(native->pending_node_bytes() < 584);
		std::unique_lock<std::mutex> guard(mutex);
		changed.wait_for(guard, std::chrono::milliseconds(20));
	}
	REQUIRE(native->pending_node_bytes() == 0);
	registration.reset();
	runtime.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(old->GetPendingBaseBytes() == 438);
	for (int64_t key = 1; key <= 3; ++key) {
		const auto target = old->Lookup(table, 1, EncodePrimaryKey(key));
		REQUIRE(target);
		REQUIRE(old->BaseFiles(table, 1, target->location.row_group_id).empty());
		REQUIRE(old->Read(table, 1, target->location.row_group_id, target->location.ordinal, 1, test_support::BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<int64_t>() == key * 10);
	}
	REQUIRE_FALSE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(4))));
	old.reset();
	domain.reset();
	StorageDomain reopened(fs, manager, root, 1, options, backend);
	REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes() == 0);
	REQUIRE(locations.size() == 24);
	for (int64_t key = 1; key <= 24; ++key) {
		auto view = reopened.CaptureSnapshot();
		const auto target = view->Lookup(table, 1, EncodePrimaryKey(key));
		REQUIRE(target);
		REQUIRE(target->location.row_group_id == locations[key - 1].row_group_id);
		REQUIRE(target->location.ordinal == locations[key - 1].ordinal);
		REQUIRE(view->BaseFiles(table, 1, target->location.row_group_id).size() == 1);
		REQUIRE(view->Read(table, 1, target->location.row_group_id, target->location.ordinal, 1, test_support::BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<int64_t>() == key * 10);
	}
	REQUIRE_FALSE(reopened.NeedsRecovery());
}

TEST_CASE("Two domains sustain multi tablet writes through combined pressure and shared background admission",
          "[.][rocks_pending_multidomain_overload]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	ControlledDiskFileSystem disk("overload-shared-volume");
	BoundFileSystem fs(disk, host.instance->GetContext());
	NativeResourceOptions resources;
	resources.pending_node_soft_bytes = 4ULL << 20;
	resources.pending_node_hard_bytes = 8ULL << 20;
	resources.pending_node_resume_bytes = 2ULL << 20;
	resources.pending_tablet_soft_bytes = 2ULL << 20;
	resources.pending_tablet_hard_bytes = 4ULL << 20;
	resources.pending_tablet_resume_bytes = 1ULL << 20;
	resources.io_bytes_per_second = 8ULL << 20;
	auto authority = std::make_shared<domain_detail::HostNativeAdmission>(manager);
	auto created = NativeResources::Create(authority, resources);
	REQUIRE(created.ok());
	auto native = std::move(created.value());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base.compress_pages = false;
	constexpr idx_t batch_rows = 1024, scopes = 3, epoch_batches = 96;
	const auto long_mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_OVERLOAD_LONG");
	REQUIRE((long_mode.empty() || long_mode == "1"));
	const idx_t batches = long_mode.empty() ? epoch_batches : epoch_batches * 8;
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_OVERLOAD_PROOF");
	auto value_for = [](int64_t key, idx_t scope) {
		auto prefix = std::to_string(scope) + ":" + std::to_string(key) + ":";
		return prefix + string(256 - prefix.size(), char('a' + scope));
	};
	vector<shared_ptr<StorageDomain>> domains;
	vector<TableId> tables;
	vector<unique_ptr<StorageSnapshot>> old;
	for (idx_t scope = 0; scope < 2; ++scope) {
		auto domain = make_shared_ptr<StorageDomain>(
		    fs, manager, TestCreatePath("multidomain-overload-" + std::to_string(scope)), scope + 1, options, backend);
		auto create = domain->Begin();
		create->BeginStatement();
		const auto table =
		    create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1, 2, 3}});
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
		for (idx_t tablet = 1; tablet <= scopes; ++tablet) {
			auto seed = domain->Begin();
			seed->BeginStatement();
			DataChunk chunk;
			chunk.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, batch_rows);
			{
				auto keys = FlatVector::Writer<int64_t>(chunk.data[0], batch_rows);
				auto values = FlatVector::Writer<string_t>(chunk.data[1], batch_rows);
				for (idx_t row = 0; row < batch_rows; ++row) {
					const auto key = -int64_t(tablet * batch_rows + row);
					keys.WriteValue(key);
					const auto value = value_for(key, scope);
					values.WriteValue(string_t(value));
				}
			}
			seed->Stage(table, tablet, MutationKind::INSERT, chunk, test_support::BOTH);
			seed->FinishStatement();
			REQUIRE(test_support::Commit(*seed).state == CommitState::COMMITTED);
		}
		tables.push_back(table);
		old.push_back(domain->CaptureSnapshot());
		domains.push_back(std::move(domain));
	}
	const auto started = std::chrono::steady_clock::now();
	const auto deadline = started + std::chrono::seconds(90 * batches / epoch_batches);
	const auto pending_before = native->pending_node_bytes();
	REQUIRE(pending_before > 0);
	struct RestoreLimit {
		BufferManager &manager;
		idx_t limit;
		~RestoreLimit() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	StorageReservation pressure(manager, 0);
	std::stop_source stop;
	std::mutex mutex;
	std::condition_variable changed;
	idx_t committed[2] = {}, checks[2] = {}, done = 0, continuous_waits = 0, rejected = 0;
	struct Epoch {
		idx_t waits[2] = {};
		uint64_t pending_peak = 0, host_peak = 0, observed_ms = 0;
	};
	vector<Epoch> epochs(batches / epoch_batches);
	std::exception_ptr errors[2];
	vector<std::thread> writers;
	struct JoinWriters {
		vector<std::thread> &writers;
		std::stop_source &stop;
		~JoinWriters() {
			stop.request_stop();
			for (auto &writer : writers) {
				if (writer.joinable()) {
					writer.join();
				}
			}
		}
	} join {writers, stop};
	disk.available = disk.capacity * 9 / 100;
	for (idx_t scope = 0; scope < 2; ++scope) {
		writers.emplace_back([&, scope] {
			try {
				for (idx_t batch = 0; batch < batches; ++batch) {
					bool published = false;
					for (idx_t attempt = 0; attempt < 128 && !published; ++attempt) {
						if (stop.stop_requested() || std::chrono::steady_clock::now() >= deadline) {
							throw InterruptException("Multidomain overload deadline");
						}
						auto transaction = domains[scope]->Begin();
						transaction->BeginStatement();
						DataChunk chunk;
						chunk.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR},
						                 batch_rows);
						{
							auto keys = FlatVector::Writer<int64_t>(chunk.data[0], batch_rows);
							auto values = FlatVector::Writer<string_t>(chunk.data[1], batch_rows);
							for (idx_t row = 0; row < batch_rows; ++row) {
								const auto key = int64_t(batch * batch_rows + row);
								keys.WriteValue(key);
								const auto value = value_for(key, scope);
								values.WriteValue(string_t(value));
							}
						}
						transaction->Stage(tables[scope], batch % scopes + 1, MutationKind::INSERT, chunk,
						                   test_support::BOTH);
						transaction->FinishStatement();
						auto prepared = transaction->PrepareCommit();
						idx_t local_checks = 0;
						const auto outcome = transaction->Commit(*prepared, stop.get_token(), [&] {
							if (std::chrono::steady_clock::now() >= deadline) {
								throw InterruptException("Multidomain overload commit deadline");
							}
							std::lock_guard<std::mutex> guard(mutex);
							++checks[scope];
							if (++local_checks == 4 && batch > 0) {
								++continuous_waits;
								++epochs[batch / epoch_batches].waits[scope];
							}
							changed.notify_all();
						});
						if (outcome.state == CommitState::UNKNOWN) {
							throw InternalException("Multidomain overload must not retry UNKNOWN");
						}
						published = outcome.state == CommitState::COMMITTED;
						if (!published) {
							transaction->Rollback();
						}
						std::lock_guard<std::mutex> guard(mutex);
						if (published) {
							++committed[scope];
						} else {
							++rejected;
						}
						changed.notify_all();
					}
					if (!published) {
						throw InternalException("Multidomain overload exhausted retries");
					}
				}
			} catch (...) {
				errors[scope] = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(mutex);
			++done;
			changed.notify_all();
		});
	}
	auto wait_blocked = [&] {
		std::unique_lock<std::mutex> guard(mutex);
		const auto first = checks[0] + 3, second = checks[1] + 3;
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3),
		                         [&] { return done || (checks[0] >= first && checks[1] >= second); }));
		REQUIRE(done == 0);
		REQUIRE(committed[0] == 0);
		REQUIRE(committed[1] == 0);
	};
	wait_blocked();
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto first_registration = runtime->Register(domains[0]);
	auto second_registration = runtime->Register(domains[1]);
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < deadline) {
		std::unique_lock<std::mutex> guard(mutex);
		changed.wait_for(guard, std::chrono::milliseconds(20));
	}
	REQUIRE(native->pending_node_bytes() == 0);
	wait_blocked();
	const auto base = manager.GetUsedMemory();
	const auto capacity = base * 4;
	manager.SetMemoryLimit(capacity);
	pressure.Resize(capacity - capacity / 10 - base);
	wait_blocked();
	disk.available = disk.capacity / 4;
	wait_blocked();
	pressure.Resize(0);
	uint64_t peak_pending = 0;
	{
		std::unique_lock<std::mutex> guard(mutex);
		while (done < 2 && std::chrono::steady_clock::now() < deadline) {
			peak_pending = MaxValue(peak_pending, native->pending_node_bytes());
			auto &epoch =
			    epochs[MinValue<idx_t>(epochs.size() - 1, MinValue(committed[0], committed[1]) / epoch_batches)];
			epoch.pending_peak = MaxValue(epoch.pending_peak, native->pending_node_bytes());
			epoch.host_peak = MaxValue<uint64_t>(epoch.host_peak, manager.GetUsedMemory());
			epoch.observed_ms = uint64_t(
			    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started)
			        .count());
			REQUIRE(peak_pending < resources.pending_node_hard_bytes);
			changed.wait_for(guard, std::chrono::milliseconds(10));
		}
		REQUIRE(done == 2);
	}
	for (auto &writer : writers) {
		writer.join();
	}
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
	CAPTURE(rejected, continuous_waits, peak_pending);
	REQUIRE(committed[0] == batches);
	REQUIRE(committed[1] == batches);
	REQUIRE(continuous_waits >= 4);
	for (idx_t epoch = 0; epoch < epochs.size(); ++epoch) {
		CAPTURE(epoch, epochs[epoch].waits[0], epochs[epoch].waits[1]);
		REQUIRE(epochs[epoch].waits[0] + epochs[epoch].waits[1] > 0);
	}
	const auto ingest_done_ms =
	    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
	const auto now_ms = uint64_t(
	    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch())
	        .count());
	uint64_t youngest_pending_age_ms = UINT64_MAX;
	for (idx_t scope = 0; scope < 2; ++scope) {
		auto view = domains[scope]->CaptureSnapshot();
		for (idx_t tablet = 1; tablet <= scopes; ++tablet) {
			for (auto group : view->RowGroups(tables[scope], tablet)) {
				const auto stats = view->GetPendingBaseStats(tables[scope], tablet, group);
				if (stats.bytes) {
					REQUIRE(stats.oldest_commit_ms <= now_ms);
					youngest_pending_age_ms = MinValue(youngest_pending_age_ms, now_ms - stats.oldest_commit_ms);
				}
			}
		}
	}
	CAPTURE(ingest_done_ms, youngest_pending_age_ms);
	const auto drain_deadline = std::chrono::steady_clock::now() +
	                            std::chrono::milliseconds(options.base_storage.flush_wait_ms) +
	                            std::chrono::seconds(30);
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < drain_deadline) {
		REQUIRE(native->pending_node_bytes() < resources.pending_node_hard_bytes);
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(native->pending_node_bytes() == 0);
	first_registration.reset();
	second_registration.reset();
	runtime.reset();
	for (idx_t scope = 0; scope < 2; ++scope) {
		REQUIRE(old[scope]->GetPendingBaseBytes() > 0);
		for (idx_t tablet = 1; tablet <= scopes; ++tablet) {
			const auto key = -int64_t(tablet * batch_rows);
			const auto target = old[scope]->Lookup(tables[scope], tablet, EncodePrimaryKey(key));
			REQUIRE(target);
			REQUIRE(old[scope]
			            ->Read(tables[scope], tablet, target->location.row_group_id, target->location.ordinal, 1,
			                   test_support::BOTH)
			            .data.GetValue(1, 0)
			            .GetValue<string>() == value_for(key, scope));
		}
		REQUIRE_FALSE(old[scope]->Lookup(tables[scope], 1, EncodePrimaryKey(int64_t(0))));
	}
	old.clear();
	domains.clear();
	for (idx_t scope = 0; scope < 2; ++scope) {
		StorageDomain reopened(fs, manager, TestCreatePath("multidomain-overload-" + std::to_string(scope)), scope + 1,
		                       options, backend);
		auto view = reopened.CaptureSnapshot();
		idx_t seen = 0;
		vector<bool> present(batches * batch_rows, false);
		for (idx_t tablet = 1; tablet <= scopes; ++tablet) {
			for (auto group : view->RowGroups(tables[scope], tablet)) {
				const auto info = view->RowGroup(tables[scope], tablet, group);
				for (idx_t first = 0; first < info.row_count; first += batch_rows) {
					auto batch = view->Read(tables[scope], tablet, group, first,
					                        MinValue<idx_t>(batch_rows, info.row_count - first), test_support::BOTH);
					auto keys = batch.data.data[0].Values<int64_t>();
					auto values = batch.data.data[1].Values<string_t>();
					for (auto entry : keys) {
						const auto key = entry.GetValue();
						REQUIRE(values[entry.GetIndex()].GetValue().GetString() == value_for(key, scope));
						if (key >= 0) {
							REQUIRE(uint64_t(key) < present.size());
							REQUIRE_FALSE(present[key]);
							REQUIRE(idx_t(key) / batch_rows % scopes + 1 == tablet);
							present[key] = true;
						}
						++seen;
					}
				}
			}
		}
		REQUIRE(seen == (batches + scopes) * batch_rows);
		for (bool exists : present) {
			REQUIRE(exists);
		}
		REQUIRE_FALSE(reopened.NeedsRecovery());
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	backend.native_resources.reset();
	native.reset();
	REQUIRE(authority->workspaceMemoryBytes() == 0);
	if (!proof.empty()) {
		auto output = fs.OpenFile(proof, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		string text = "epoch,batches_per_writer,waits0,waits1,pending_peak,host_peak,observed_ms,ingest_ms,rejected\n";
		for (idx_t epoch = 0; epoch < epochs.size(); ++epoch) {
			const auto &item = epochs[epoch];
			text += std::to_string(epoch) + "," + std::to_string(batches) + "," + std::to_string(item.waits[0]) + "," +
			        std::to_string(item.waits[1]) + "," + std::to_string(item.pending_peak) + "," +
			        std::to_string(item.host_peak) + "," + std::to_string(item.observed_ms) + "," +
			        std::to_string(ingest_done_ms) + "," + std::to_string(rejected) + "\n";
		}
		fs.Write(*output, text.data(), text.size(), 0);
		output->Sync();
	}
}

TEST_CASE("Tablet hard admission sees positive scoped growth in a net zero multi table batch",
          "[rocks_pending_pressure_hard_scopes]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions resources;
	resources.pending_tablet_soft_bytes = 438;
	resources.pending_tablet_hard_bytes = 584;
	resources.pending_tablet_resume_bytes = 146;
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager, resources);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("pending-hard-scopes"), 1,
	                     options, backend);
	const auto a = test_support::Seed(domain), b = test_support::Seed(domain), c = test_support::Seed(domain);
	auto stage = [&](TableId table, int64_t key) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		insert->FinishStatement();
		return insert;
	};
	{
		auto insert = stage(a, 1);
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	for (int64_t key : {1, 2, 3}) {
		auto insert = stage(b, key);
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	auto mixed = domain.Begin();
	mixed->BeginStatement();
	mixed->DropTable(a);
	DataChunk row;
	test_support::Rows(row, manager.GetBufferAllocator(), {{4, 40}});
	mixed->Stage(b, 1, MutationKind::INSERT, row, test_support::BOTH);
	mixed->FinishStatement();
	auto prepared = mixed->PrepareCommit();
	std::stop_source stop;
	std::mutex lock;
	std::condition_variable changed;
	idx_t checks = 0;
	bool done = false;
	std::exception_ptr error;
	std::thread writer([&] {
		try {
			mixed->Commit(*prepared, stop.get_token(), [&] {
				std::lock_guard<std::mutex> guard(lock);
				++checks;
				changed.notify_all();
			});
		} catch (...) {
			error = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(lock);
		done = true;
		changed.notify_all();
	});
	struct Join {
		std::thread &writer;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} join {writer, stop};
	{
		std::unique_lock<std::mutex> guard(lock);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= 2; }));
		REQUIRE_FALSE(done);
	}
	{
		auto insert = stage(c, 1);
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	{
		std::unique_lock<std::mutex> guard(lock);
		REQUIRE_FALSE(done);
	}
	stop.request_stop();
	{
		std::unique_lock<std::mutex> guard(lock);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
	}
	writer.join();
	REQUIRE(error);
	prepared.reset();
	mixed->Rollback();
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(a, 1) == 146);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(b, 1) == 438);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(c, 1) == 146);
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(b, 1, EncodePrimaryKey(int64_t(4))));
}

TEST_CASE("Held native merge lane blocks bitmap flush and a write admitted before WBM pressure",
          "[rocks_merge_lane_progress_probe]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	auto observed = std::make_shared<test_support::ObservedBitmapMerge>(native);
	rocksdb::Options options;
	native->ConfigureDatabase(options);
	native->ConfigureColumnFamily(options);
	options.merge_operator = observed;
	options.create_if_missing = true;
	std::unique_ptr<rocksdb::DB> db;
	REQUIRE(rocksdb::DB::Open(options, TestCreatePath("merge-lane-progress-probe"), &db).ok());
	DeleteBitmap bitmap(7, 65536);
	const std::array<uint32_t, 2> positions {1, 3};
	REQUIRE(bitmap.AddDeleted(positions).ok());
	const auto key = codec::DeleteBitmapKey(7);
	const auto encoded = codec::EncodeDeleteBitmap(bitmap);
	REQUIRE(db->Merge({}, key, encoded).ok());
	REQUIRE(db->Merge({}, key, encoded).ok());
	REQUIRE(db->Put({}, "payload", std::string(1ULL << 20, 'x')).ok());
	auto admitted = native->TryAdmitWrite(64, 1);
	REQUIRE(admitted.ok());
	auto lane = native->TryAcquireMerge();
	REQUIRE(lane);
	observed->entered.store(false);
	rocksdb::Status flushed, written;
	std::atomic<bool> flush_done {false}, write_done {false};
	std::thread flush([&] {
		flushed = db->Flush(rocksdb::FlushOptions {});
		flush_done.store(true);
	});
	auto wait = [](const std::function<bool()> &ready) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
		while (!ready() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
		return ready();
	};
	const bool callback_entered = wait([&] { return observed->entered.load(); });
	const bool flush_waiting = !flush_done.load();
	auto wbm = native->write_buffer_manager();
	const auto original_limit = wbm->buffer_size();
	// Introduce pressure after admission without fabricating memtable charges.
	const auto pressured_limit = wbm->memory_usage() / 2;
	wbm->SetBufferSize(pressured_limit ? pressured_limit : 1);
	std::thread write([&] {
		written = db->Put(migration::ForegroundWriteOptions(true), "committed", "value");
		write_done.store(true);
	});
	const bool stalled = wait([&] { return wbm->IsStallActive() || write_done.load(); });
	const bool write_waiting = wbm->IsStallActive() && !write_done.load();
	// Always break both waits before assertions or joining the workers.
	lane.reset();
	const bool progressed = wait([&] { return flush_done.load() && write_done.load(); });
	wbm->SetBufferSize(original_limit);
	flush.join();
	write.join();
	REQUIRE(callback_entered);
	REQUIRE(flush_waiting);
	REQUIRE(stalled);
	REQUIRE(write_waiting);
	REQUIRE(progressed);
	REQUIRE(flushed.ok());
	REQUIRE(written.ok());
	std::string value;
	REQUIRE(db->Get({}, key, &value).ok());
	auto result = codec::DecodeDeleteBitmap(value, 7, 65536);
	REQUIRE(result.ok());
	REQUIRE(result.value().cardinality() == 2);
	REQUIRE(db->Get({}, "committed", &value).ok());
	REQUIRE(value == "value");
	REQUIRE(native->stats().active_merges == 0);
}

TEST_CASE("Node pending hard water waits across domains and resumes only below the shared recovery water",
          "[rocks_pending_node_hard]") {
	const auto cancelled = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	NativeResourceOptions limits;
	limits.pending_node_soft_bytes = 292;
	limits.pending_node_hard_bytes = 584;
	limits.pending_node_resume_bytes = 146;
	auto native = domain_detail::CreateHostNativeResources(manager, limits);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	const auto root = TestCreatePath("node-hard-first-" + std::to_string(cancelled));
	auto first = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	StorageDomain second(fs, manager, TestCreatePath("node-hard-second-" + std::to_string(cancelled)), 2, options,
	                     backend);
	const auto a = test_support::Seed(*first), b = test_support::Seed(second);
	auto stage = [&](StorageDomain &domain, TableId table, int64_t key) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		transaction->FinishStatement();
		return transaction;
	};
	for (int64_t key : {1, 2, 3}) {
		auto transaction = stage(*first, a, key);
		REQUIRE(test_support::Commit(*transaction).state == CommitState::COMMITTED);
	}
	REQUIRE(native->pending_node_bytes() == 438);
	auto transaction = stage(second, b, 1);
	auto prepared = transaction->PrepareCommit();
	const auto attempts = second.Metrics().write_attempts;
	std::stop_source stop;
	std::mutex mutex;
	std::condition_variable changed;
	idx_t checks = 0;
	bool done = false;
	std::exception_ptr error;
	CommitOutcome outcome {};
	std::thread writer([&] {
		try {
			outcome = transaction->Commit(*prepared, stop.get_token(), [&] {
				std::lock_guard<std::mutex> guard(mutex);
				++checks;
				changed.notify_all();
			});
		} catch (...) {
			error = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(mutex);
		done = true;
		changed.notify_all();
	});
	struct Join {
		std::thread &writer;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} join {writer, stop};
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= 2; }));
		REQUIRE_FALSE(done);
	}
	REQUIRE(native->PendingNodeStalled());
	REQUIRE(second.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(second.CaptureSnapshot()->Lookup(b, 1, EncodePrimaryKey(int64_t(1))));
	if (cancelled) {
		stop.request_stop();
	} else {
		test_support::FlushBase(*first, a, 1, 1);
		REQUIRE(native->pending_node_bytes() == 292);
		std::unique_lock<std::mutex> guard(mutex);
		const auto target = checks + 2;
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done || checks >= target; }));
		REQUIRE_FALSE(done);
		guard.unlock();
		test_support::FlushBase(*first, a, 1, 2);
	}
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(2), [&] { return done; }));
	}
	writer.join();
	if (cancelled) {
		REQUIRE(error);
		REQUIRE(second.Metrics().write_attempts == attempts);
		REQUIRE(native->pending_node_bytes() == 438);
		test_support::FlushBase(*first, a, 1, 1);
		test_support::FlushBase(*first, a, 1, 2);
	} else {
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(outcome.state == CommitState::COMMITTED);
		REQUIRE(native->pending_node_bytes() == 292);
	}
	prepared.reset();
	transaction.reset();
	first.reset();
	REQUIRE(native->pending_node_bytes() == (cancelled ? 0 : 146));
	first = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	REQUIRE(native->pending_node_bytes() == (cancelled ? 146 : 292));
	REQUIRE(first->CaptureSnapshot()->GetPendingBaseBytes() == 146);
}

TEST_CASE("Node pending accounts reserve concurrent growth and release failed admission without another authority",
          "[rocks_pending_node_accounts]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions limits;
	limits.pending_node_soft_bytes = 300;
	limits.pending_node_hard_bytes = 400;
	limits.pending_node_resume_bytes = 100;
	auto native = domain_detail::CreateHostNativeResources(manager, limits);
	{
		NativeResources::PendingAccount first(native, 200), second(native, 0);
		REQUIRE(first.TryAdmit(300));
		REQUIRE_FALSE(second.TryAdmit(100));
		REQUIRE(native->pending_node_bytes() == 300);
		first.Set(200);
		REQUIRE_FALSE(second.TryAdmit(100));
		first.Set(100);
		REQUIRE(second.TryAdmit(100));
		REQUIRE(native->pending_node_bytes() == 200);
	}
	REQUIRE(native->pending_node_bytes() == 0);
	for (idx_t mode = 0; mode < 3; ++mode) {
		auto invalid = limits;
		if (mode == 0) {
			invalid.pending_node_hard_bytes = invalid.pending_node_soft_bytes;
		}
		if (mode == 1) {
			invalid.pending_node_resume_bytes = invalid.pending_node_soft_bytes;
		}
		if (mode == 2) {
			invalid.pending_node_hard_bytes = UINT64_MAX;
		}
		REQUIRE_THROWS(domain_detail::CreateHostNativeResources(manager, invalid));
	}
}

TEST_CASE("Node growth releases its pre-WAL reservation on native refusal and rejects self-sized batches",
          "[rocks_pending_node_rollback]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	NativeResourceOptions limits;
	limits.pending_node_soft_bytes = 292;
	limits.pending_node_hard_bytes = 584;
	limits.pending_node_resume_bytes = 146;
	auto native = domain_detail::CreateHostNativeResources(manager, limits);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("node-rollback"), 1, options,
	                     backend);
	const auto table = test_support::Seed(domain);
	for (const auto self_sized : {true, false}) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		for (int64_t key = 1; key <= (self_sized ? 4 : 1); ++key) {
			DataChunk row;
			test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
			transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		}
		transaction->FinishStatement();
		auto prepared = transaction->PrepareCommit();
		const auto attempts = domain.Metrics().write_attempts;
		if (self_sized) {
			REQUIRE_THROWS_MATCHES(transaction->Commit(*prepared), std::exception,
			                       ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("One node")));
		} else {
			auto occupying = native->TryAdmitWrite(5ULL << 20, 0);
			REQUIRE(occupying.ok());
			REQUIRE_THROWS(transaction->Commit(*prepared));
		}
		REQUIRE(native->pending_node_bytes() == 0);
		REQUIRE(domain.Metrics().write_attempts == attempts);
		REQUIRE_FALSE(domain.NeedsRecovery());
		if (!self_sized) {
			REQUIRE(transaction->Commit(*prepared).state == CommitState::COMMITTED);
			REQUIRE(native->pending_node_bytes() == 146);
		}
	}
}

TEST_CASE("Native disk accounts share hysteresis and charge only live volume state", "[rocks_disk_volume_accounts]") {
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto authority = std::make_shared<domain_detail::HostNativeAdmission>(manager);
	auto created = NativeResources::Create(authority);
	REQUIRE(created.ok());
	auto native = std::move(created.value());
	const auto provision = authority->workspaceMemoryBytes();
	REQUIRE(native->tracked_disk_volumes() == 0);
	{
		auto first = native->AcquireDiskVolume("volume-A");
		REQUIRE(first.ok());
		const auto charge = first.value().reserved_bytes();
		REQUIRE(authority->workspaceMemoryBytes() == provision + charge);
		auto same = native->AcquireDiskVolume("volume-A");
		REQUIRE(same.ok());
		REQUIRE(authority->workspaceMemoryBytes() == provision + charge);
		REQUIRE(native->tracked_disk_volumes() == 1);
		REQUIRE_FALSE(first.value().Pressure(20, 100));
		REQUIRE(first.value().Pressure(19, 100));
		REQUIRE_FALSE(first.value().MustWait(10, 100));
		REQUIRE(first.value().MustWait(9, 100));
		REQUIRE(same.value().MustWait(15, 100));
		auto healthy = native->AcquireDiskVolume("volume-B");
		REQUIRE(healthy.ok());
		REQUIRE_FALSE(healthy.value().MustWait(50, 100));
		REQUIRE(native->tracked_disk_volumes() == 2);
		REQUIRE_FALSE(same.value().MustWait(25, 100));
		REQUIRE_FALSE(first.value().MustWait(10, 100));
		REQUIRE(first.value().MustWait(10, 101));
		REQUIRE(first.value().MustWait(25, 101));
		REQUIRE_FALSE(first.value().MustWait(26, 101));
		REQUIRE(first.value().MustWait(0, UINT64_MAX));
		REQUIRE_FALSE(first.value().MustWait(UINT64_MAX, UINT64_MAX));
	}
	REQUIRE(native->tracked_disk_volumes() == 0);
	REQUIRE(authority->workspaceMemoryBytes() == provision);
	{
		struct Restore {
			BufferManager &manager;
			idx_t limit;
			~Restore() {
				manager.SetMemoryLimit(limit);
			}
		} restore {manager, manager.GetMaxMemory()};
		manager.SetMemoryLimit(manager.GetUsedMemory());
		const auto refused = native->AcquireDiskVolume("no-host-capacity");
		REQUIRE_FALSE(refused.ok());
		REQUIRE(native->tracked_disk_volumes() == 0);
		REQUIRE(authority->workspaceMemoryBytes() == provision);
	}
	std::optional<NativeResources::DiskAccount> retained;
	{
		auto acquired = native->AcquireDiskVolume("volume-A");
		REQUIRE(acquired.ok());
		retained.emplace(std::move(acquired.value()));
	}
	std::weak_ptr<NativeResources> weak = native;
	native.reset();
	REQUIRE_FALSE(weak.expired());
	retained.reset();
	REQUIRE(weak.expired());
	REQUIRE(authority->workspaceMemoryBytes() == 0);
}

TEST_CASE("Disk hard pressure waits across domains on one volume while another volume progresses",
          "[rocks_disk_hard_commit]") {
	const auto cancel = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	ControlledDiskFileSystem disk("controlled-volume-A"), healthy_disk("controlled-volume-B");
	BoundFileSystem fs(disk, host.instance->GetContext()), healthy_fs(healthy_disk, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageDomain domain(fs, manager, TestCreatePath("disk-hard-" + std::to_string(cancel)), 1, StorageOptions {},
	                     backend);
	StorageDomain other(fs, manager, TestCreatePath("disk-hard-other-" + std::to_string(cancel)), 2, StorageOptions {},
	                    backend);
	StorageDomain healthy(healthy_fs, manager, TestCreatePath("disk-healthy-" + std::to_string(cancel)), 3,
	                      StorageOptions {}, backend);
	const auto table = test_support::Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk row;
	test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
	transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	auto second = other.Begin();
	second->BeginStatement();
	second->SetCatalogRecord(7, "blocked volume");
	second->FinishStatement();
	auto second_prepared = second->PrepareCommit();
	const auto attempts = domain.Metrics().write_attempts;
	struct Restore {
		BufferManager &manager;
		idx_t limit;
		~Restore() {
			manager.SetMemoryLimit(limit);
		}
	} restore {manager, manager.GetMaxMemory()};
	StorageReservation memory_pressure(manager, 0);
	disk.available = disk.capacity * 9 / 100;
	std::stop_source stop;
	std::mutex mutex;
	std::condition_variable changed;
	idx_t checks = 0;
	bool done = false;
	std::exception_ptr error;
	CommitOutcome result {};
	std::thread writer([&] {
		try {
			result = transaction->Commit(*prepared, stop.get_token(), [&] {
				std::lock_guard<std::mutex> guard(mutex);
				++checks;
				changed.notify_all();
			});
		} catch (...) {
			error = std::current_exception();
		}
		std::lock_guard<std::mutex> guard(mutex);
		done = true;
		changed.notify_all();
	});
	struct Join {
		std::thread &writer;
		std::stop_source &stop;
		~Join() {
			stop.request_stop();
			if (writer.joinable()) {
				writer.join();
			}
		}
	} join {writer, stop};
	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= 3; }));
		REQUIRE_FALSE(done);
	}
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	disk.available = disk.capacity * 15 / 100;
	idx_t second_checks = 0;
	REQUIRE_THROWS_MATCHES(second->Commit(*second_prepared, {},
	                                      [&] {
		                                      if (++second_checks >= 2) {
			                                      throw InterruptException("same volume hysteresis");
		                                      }
	                                      }),
	                       std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("same volume hysteresis")));
	REQUIRE_FALSE(other.CaptureSnapshot()->CatalogRecord(7));
	auto allowed = healthy.Begin();
	allowed->BeginStatement();
	allowed->SetCatalogRecord(7, "healthy volume");
	allowed->FinishStatement();
	auto healthy_prepared = allowed->PrepareCommit();
	idx_t healthy_checks = 0;
	REQUIRE(allowed
	            ->Commit(*healthy_prepared, {},
	                     [&] {
		                     if (++healthy_checks > 2) {
			                     throw InterruptException("healthy volume must progress");
		                     }
	                     })
	            .state == CommitState::COMMITTED);
	REQUIRE(healthy.CaptureSnapshot()->CatalogRecord(7) == string("healthy volume"));
	const auto base = manager.GetUsedMemory();
	const auto capacity = base * 4;
	manager.SetMemoryLimit(capacity);
	auto wait_again = [&] {
		std::unique_lock<std::mutex> guard(mutex);
		const auto target = checks + 3;
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= target; }));
		REQUIRE_FALSE(done);
		REQUIRE(domain.Metrics().write_attempts == attempts);
	};
	memory_pressure.Resize(capacity - capacity / 10 - base);
	wait_again();
	memory_pressure.Resize(capacity * 45 / 100 - base);
	wait_again();
	memory_pressure.Resize(capacity - capacity / 10 - base);
	wait_again();
	disk.available = disk.capacity / 4;
	wait_again();
	if (cancel) {
		stop.request_stop();
	} else {
		memory_pressure.Resize(0);
	}

	{
		std::unique_lock<std::mutex> guard(mutex);
		REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done; }));
	}
	writer.join();
	if (cancel) {
		REQUIRE(error);
		REQUIRE(domain.Metrics().write_attempts == attempts);
	} else {
		if (error) {
			std::rethrow_exception(error);
		}
		REQUIRE(result.state == CommitState::COMMITTED);
	}
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Unknown disk capacity rejects foreground publication without submitting its WAL",
          "[rocks_disk_query_failure]") {
	const auto mode = GENERATE(1, 2, 3, 4, 5, 6);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	ControlledDiskFileSystem disk("controlled-volume");
	BoundFileSystem fs(disk, host.instance->GetContext());
	StorageDomain domain(fs, manager, TestCreatePath("disk-query-failure-" + std::to_string(mode)), 1);
	const auto table = test_support::Seed(domain);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	DataChunk row;
	test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
	transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	const auto attempts = domain.Metrics().write_attempts;
	disk.failure = mode;
	REQUIRE_THROWS_MATCHES(transaction->Commit(*prepared), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Contains("disk capacity")));
	REQUIRE(domain.Metrics().write_attempts == attempts);
	REQUIRE_FALSE(domain.NeedsRecovery());
	REQUIRE_FALSE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
}

TEST_CASE("Disk pressure and missing capacity still allow young maintenance with absolute space proof",
          "[rocks_disk_background]") {
	const auto available_percent = GENERATE(15, 9, 0);
	class ControlledSpaceEnv final : public rocksdb::EnvWrapper {
	public:
		explicit ControlledSpaceEnv(ControlledDiskFileSystem &disk) : EnvWrapper(rocksdb::Env::Default()), disk(disk) {
		}
		rocksdb::Status GetFreeSpace(const std::string &, uint64_t *bytes) override {
			*bytes = disk.available.load();
			return rocksdb::Status::OK();
		}
		ControlledDiskFileSystem &disk;
	};
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	ControlledDiskFileSystem disk("background-volume");
	BoundFileSystem fs(disk, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	REQUIRE(native->SetEnvironmentBeforeOpen(std::make_shared<ControlledSpaceEnv>(disk)).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base_storage.flush_wait_ms = 60000;
	auto domain = make_shared_ptr<StorageDomain>(
	    fs, manager, TestCreatePath("disk-background-" + std::to_string(available_percent)), 1, options, backend);
	const auto table = test_support::Seed(*domain);
	{
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	auto old = domain->CaptureSnapshot();
	const auto location = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
	REQUIRE_FALSE(old->RowGroup(table, 1).sealed);
	if (available_percent) {
		disk.available = disk.capacity / 100 * available_percent;
	} else {
		disk.failure = 1;
	}
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
	while (native->pending_node_bytes() && std::chrono::steady_clock::now() < deadline) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	registration.reset();
	runtime.reset();
	REQUIRE(native->pending_node_bytes() == 0);
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1, 1).size() == 1);
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == location);
	REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->stats().active_merges == 0);
}

TEST_CASE("Local disk space reports capacity and caller availability for existing UTF8 directories",
          "[rocks_disk_space_info]") {
	DuckDB host(nullptr);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	const auto root = TestCreatePath("disk-space-容量 with spaces");
	fs.CreateDirectory(root);
	const auto nested = fs.JoinPath(root, "子目录");
	fs.CreateDirectory(nested);
	const auto info = GetLocalDiskSpace(root);
	REQUIRE(info);
	REQUIRE(info->capacity_bytes > 0);
	REQUIRE(info->available_bytes <= info->capacity_bytes);
	REQUIRE(info->available_bytes <= info->free_bytes);
	const auto child = GetLocalDiskSpace(nested);
	REQUIRE(child);
	REQUIRE(child->capacity_bytes == info->capacity_bytes);
	REQUIRE_FALSE(info->volume_id.empty());
	REQUIRE(child->volume_id == info->volume_id);
	REQUIRE(fs.GetDiskSpace(root)->volume_id == info->volume_id);
	REQUIRE(FileSystem::GetAvailableDiskSpace(root).IsValid());
	const auto missing = fs.JoinPath(root, "missing-directory");
	REQUIRE_FALSE(GetLocalDiskSpace(missing));
	REQUIRE_FALSE(FileSystem::GetAvailableDiskSpace(missing).IsValid());
	REQUIRE_FALSE(GetLocalDiskSpace(string()));
#ifdef _WIN32
	auto long_path = nested;
	while (long_path.size() < 340) {
		long_path = fs.JoinPath(long_path, string(64, 'x'));
		fs.CreateDirectory(long_path);
	}
	const auto long_info = GetLocalDiskSpace(long_path);
	REQUIRE(long_info);
	REQUIRE(long_info->capacity_bytes == info->capacity_bytes);
	REQUIRE(long_info->volume_id == info->volume_id);
	REQUIRE(fs.GetDiskSpace(long_path)->volume_id == info->volume_id);
	REQUIRE(FileSystem::GetAvailableDiskSpace(long_path).IsValid());
	const auto long_missing = fs.JoinPath(long_path, "missing-directory");
	REQUIRE_FALSE(GetLocalDiskSpace(long_missing));
	REQUIRE_FALSE(FileSystem::GetAvailableDiskSpace(long_missing).IsValid());
	// A path beyond the handle buffer must resolve to the same volume through the mount point.
	while (long_path.size() < 1200) {
		long_path = fs.JoinPath(long_path, string(128, 'x'));
		fs.CreateDirectory(long_path);
	}
	const auto fallback = GetLocalDiskSpace(long_path);
	REQUIRE(fallback);
	REQUIRE(fallback->volume_id == info->volume_id);
	REQUIRE(fallback->capacity_bytes == info->capacity_bytes);
#endif
}

TEST_CASE("Original maintenance aggregates healthy L1 files only at the tablet size target", "[rocks_l1_background]") {
	const auto mode = GENERATE(0, 1, 2, 3);
	CAPTURE(mode);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	const auto root = TestCreatePath("l1-background-" + std::to_string(mode));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	const auto table = test_support::Seed(*domain, true);
	const RowGroupId groups = mode == 2 ? 1 : 2;
	uint64_t bytes = 0;
	int64_t key = 0;
	for (TabletId tablet : {1, 2}) {
		for (RowGroupId group = 1; group <= groups; ++group) {
			auto insert = domain->Begin();
			insert->BeginStatement();
			DataChunk rows;
			++key;
			test_support::Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, tablet, MutationKind::INSERT, rows, test_support::BOTH);
			insert->FinishStatement();
			REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
			test_support::FlushBase(*domain, table, tablet, group);
			auto relocation = domain->Begin();
			relocation->BeginStatement();
			const std::array<RowGroupId, 1> selected {group};
			REQUIRE(relocation->StageBaseRelocation(table, tablet, selected).files == 1);
			relocation->FinishStatement();
			REQUIRE(test_support::Commit(*relocation).state == CommitState::COMMITTED);
			const auto file = domain->CaptureSnapshot()->BaseFiles(table, tablet, group).at(0);
			if (tablet == 1) {
				bytes += file.file_size;
			}
			REQUIRE(domain->CaptureSnapshot()->GetBaseFileFragmentation(file, tablet).dead_bytes == 0);
		}
	}
	{
		auto configure = domain->Begin();
		configure->BeginStatement();
		BaseStorageOverrides policy;
		policy.l0_target_bytes = 112;
		policy.l1_target_bytes = mode == 1 ? bytes + 1 : mode == 2 ? bytes * 2 : mode == 3 ? bytes / 2 : bytes;
		configure->SetBaseStoragePolicy(table, policy);
		configure->FinishStatement();
		REQUIRE(test_support::Commit(*configure).state == CommitState::COMMITTED);
	}
	auto old = domain->CaptureSnapshot();
	auto joined = [&] {
		auto view = domain->CaptureSnapshot();
		return view->BaseFiles(table, 1, 1).at(0) == view->BaseFiles(table, 1, groups).at(0) &&
		       view->BaseFiles(table, 2, 1).at(0) == view->BaseFiles(table, 2, groups).at(0);
	};
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	if (mode == 0) {
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (!joined() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
	} else {
		std::this_thread::sleep_for(std::chrono::milliseconds(1100));
	}
	registration.reset();
	runtime.reset();
	if (mode == 0) {
		REQUIRE(joined());
	}
	for (TabletId tablet : {1, 2}) {
		for (RowGroupId group = 1; group <= groups; ++group) {
			auto view = domain->CaptureSnapshot();
			const auto file = view->BaseFiles(table, tablet, group).at(0);
			REQUIRE((file == old->BaseFiles(table, tablet, group).at(0)) == (mode != 0));
			const auto result = view->Read(table, tablet, group, 0, 1, test_support::BOTH);
			const auto key = result.data.GetValue(0, 0).GetValue<int64_t>();
			REQUIRE(result.data.GetValue(1, 0).GetValue<int64_t>() == key * 10);
			REQUIRE(view->Lookup(table, tablet, EncodePrimaryKey(key))->location ==
			        old->Lookup(table, tablet, EncodePrimaryKey(key))->location);
			REQUIRE(old->Read(table, tablet, group, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
			        key * 10);
		}
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
}

namespace {
BaseFileRef CreateCountedBaseOutput(shared_ptr<domain_detail::DomainCore> core, TableId table, TabletId tablet,
                                    bool maintenance = false, uint32_t groups = 1) {
	using namespace domain_detail;
	TransactionCore transaction(core);
	if (maintenance) {
		transaction.compaction_options = CompactionOptions {};
	}
	auto options = core->BaseOptions();
	transaction.TrackBaseCreation(options, tablet, BaseFileLevel::L0);
	const vector<BaseColumnSpec> columns {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}};
	BaseSegmentWriter writer(core->fs, core->manager, core->root,
	                         {core->catalog, table, core->Allocate(false), transaction.Table(table).schema_version, 1},
	                         columns, options);
	for (RowGroupId group = 1; group <= groups; ++group) {
		if (group > 1) {
			writer.StartRowGroup(group, columns);
		}
		DataChunk data;
		test_support::Rows(data, core->manager.GetBufferAllocator(), {{int64_t(group), int64_t(group * 10)}});
		writer.Append(data);
	}
	auto prepared = writer.Finish();
	const auto result = prepared.Reference();
	prepared.Retain();
	return result;
}
} // namespace

TEST_CASE("Optional Base file admission counts physical files per tablet and permits pending and maintenance",
          "[rocks_base_file_limit]") {
	const auto limited = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.base_storage.max_files = limited ? 1 : 0;
	const auto root = TestCreatePath("base-file-limit-tablets-" + std::to_string(limited));
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = test_support::Seed(domain, true);
	}
	{
		auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
		const auto file = CreateCountedBaseOutput(core, table, 1, false, 3);
		BaseSegmentReader reader(fs, manager, root, file, {3, 1}, {{1, LogicalType::BIGINT}});
		DataChunk data;
		reader.ReadRange(0, 1, data);
		REQUIRE(data.GetValue(0, 0).GetValue<int64_t>() == 3);
		if (limited) {
			REQUIRE_THROWS(CreateCountedBaseOutput(core, table, 1));
		} else {
			REQUIRE_NOTHROW(CreateCountedBaseOutput(core, table, 1));
		}
		REQUIRE_NOTHROW(CreateCountedBaseOutput(core, table, 2));
	}
	StorageDomain domain(fs, manager, root, 1, options);
	auto insert = domain.Begin();
	insert->BeginStatement();
	DataChunk rows;
	test_support::Rows(rows, manager.GetBufferAllocator(), {{5, 50}});
	insert->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
	insert->FinishStatement();
	REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) > 0);
	test_support::FlushBase(domain, table, 1);
	REQUIRE(domain.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 0);
	REQUIRE(domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(5))));
}

TEST_CASE("Base file hard admission retains registered private outputs until safe reclaim and sixty percent recovery",
          "[rocks_base_file_limit]") {
	using namespace domain_detail;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("base-file-limit-recovery");
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = test_support::Seed(domain);
		auto configure = domain.Begin();
		configure->BeginStatement();
		BaseStorageOverrides policy;
		policy.max_files = 5;
		configure->SetBaseStoragePolicy(table, policy);
		configure->FinishStatement();
		REQUIRE(test_support::Commit(*configure).state == CommitState::COMMITTED);
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		for (uint32_t i = 0; i < 6; ++i) {
			CreateCountedBaseOutput(core, table, 1, true);
		}
	}
	{
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		REQUIRE_THROWS(CreateCountedBaseOutput(core, table, 1));
		REQUIRE(ReclaimFiles(core, 2) == 2);
		REQUIRE_THROWS(CreateCountedBaseOutput(core, table, 1));
		REQUIRE(ReclaimFiles(core, 1) == 1);
		REQUIRE_NOTHROW(CreateCountedBaseOutput(core, table, 1));
	}
}

TEST_CASE("Managed Base counts retain retired physical files across snapshots GC and reopen",
          "[rocks_base_file_count_lifecycle]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base_storage.max_files = 5;
	const auto root = TestCreatePath("base-file-count-lifecycle");
	TableId table;
	BaseFileRef live;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = test_support::Seed(domain);
		for (int64_t key = 1; key <= 5; ++key) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk rows;
			test_support::Rows(rows, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
			insert->FinishStatement();
			REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
			test_support::FlushBase(domain, table, 1, RowGroupId(key));
			REQUIRE(domain.ManagedBaseFileCount(table, 1) == uint64_t(key));
			REQUIRE(domain.HasBaseFilePressure(table, 1) == (key >= 4));
		}
		auto old = domain.CaptureSnapshot();
		{
			auto move = domain.Begin();
			move->BeginStatement();
			const std::array<RowGroupId, 5> groups {1, 2, 3, 4, 5};
			CompactionOptions limits;
			limits.max_groups = 5;
			REQUIRE(move->StageBaseRelocation(table, 1, groups, limits).files == 1);
			move->FinishStatement();
			REQUIRE(test_support::Commit(*move).state == CommitState::COMMITTED);
		}
		live = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == 6);
		REQUIRE(domain.Reclaim() == 0);
		REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
		old.reset();
		REQUIRE(domain.Reclaim(2) == 2);
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == 4);
		REQUIRE(domain.HasBaseFilePressure(table, 1));
		REQUIRE(domain.Reclaim(1) == 1);
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == 3);
		REQUIRE_FALSE(domain.HasBaseFilePressure(table, 1));
		REQUIRE(domain.Reclaim() == 2);
		REQUIRE(domain.ManagedBaseFileCount(table, 1) == 1);
	}
	{
		StorageDomain reopened(fs, manager, root, 1, options);
		REQUIRE(reopened.ManagedBaseFileCount(table, 1) == 1);
		REQUIRE_FALSE(reopened.HasBaseFilePressure(table, 1));
		REQUIRE(reopened.CaptureSnapshot()
		            ->Read(table, 1, 5, 0, 1, test_support::BOTH)
		            .data.GetValue(1, 0)
		            .GetValue<int64_t>() == 50);
	}
	{
		auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, options, NativeDeltaOptions {});
		rocksdb::WriteBatch damage;
		REQUIRE(damage.Delete(domain_detail::BaseFileCountFormatKey(1)).ok());
		REQUIRE(core->Write(damage).ok());
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1, options));
	REQUIRE(fs.FileExists(fs.JoinPath(root, live.relative_locator)));
	BaseSegmentReader raw(fs, manager, root, live, {1, 1}, {{1, LogicalType::BIGINT}, {2, LogicalType::BIGINT}});
	DataChunk data;
	raw.ReadRange(0, 1, data);
	REQUIRE(data.GetValue(1, 0).GetValue<int64_t>() == 10);
}

TEST_CASE("File disk and memory pressure preserve maintenance pending commits and cancellation",
          "[rocks_file_disk_memory_combination]") {
	const auto cancel = GENERATE(false, true);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	ControlledDiskFileSystem disk("file-disk-memory-" + std::to_string(cancel));
	BoundFileSystem fs(disk, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base_storage.max_files = 5;
	options.base_storage.l0_merge_min_bytes = 1;
	const auto root = TestCreatePath("file-disk-memory-" + std::to_string(cancel));
	TableId table;
	{
		auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
		table = test_support::Seed(*domain);
		for (int64_t key = 1; key <= 5; ++key) {
			auto insert = domain->Begin();
			insert->BeginStatement();
			DataChunk row;
			test_support::Rows(row, manager.GetBufferAllocator(), {{key, key * 10}});
			insert->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
			insert->FinishStatement();
			REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
			test_support::FlushBase(*domain, table, 1, RowGroupId(key));
		}
		auto old = domain->CaptureSnapshot();
		REQUIRE(domain->ManagedBaseFileCount(table, 1) == 5);
		REQUIRE(domain->HasBaseFilePressure(table, 1));
		struct Restore {
			BufferManager &manager;
			idx_t limit;
			~Restore() {
				manager.SetMemoryLimit(limit);
			}
		} restore {manager, manager.GetMaxMemory()};
		StorageReservation pressure(manager, 0);
		auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
		const auto base = manager.GetUsedMemory();
		const auto capacity = base * 4;
		manager.SetMemoryLimit(capacity);
		pressure.Resize(capacity - capacity / 10 - base);
		disk.available = disk.capacity * 9 / 100;
		auto registration = runtime->Register(domain);
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
		while (domain->CaptureSnapshot()->GetL0BaseFileUsage(table, 1).files &&
		       std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		REQUIRE(domain->CaptureSnapshot()->GetL0BaseFileUsage(table, 1).files == 0);
		REQUIRE(domain->ManagedBaseFileCount(table, 1) == 6);
		REQUIRE(domain->HasBaseFilePressure(table, 1));
		REQUIRE(domain->HasDiskWritePressure());
		REQUIRE(native->MemoryWriteMustWait(manager.GetUsedMemory(), manager.GetMaxMemory()));
		auto transaction = domain->Begin();
		transaction->BeginStatement();
		DataChunk row;
		test_support::Rows(row, manager.GetBufferAllocator(), {{6, 60}});
		transaction->Stage(table, 1, MutationKind::INSERT, row, test_support::BOTH);
		transaction->FinishStatement();
		auto prepared = transaction->PrepareCommit();
		const auto attempts = domain->Metrics().write_attempts;
		std::stop_source stop;
		std::mutex mutex;
		std::condition_variable changed;
		idx_t checks = 0;
		bool done = false;
		std::exception_ptr error;
		CommitOutcome result {};
		std::thread writer([&] {
			try {
				result = transaction->Commit(*prepared, stop.get_token(), [&] {
					std::lock_guard<std::mutex> guard(mutex);
					++checks;
					changed.notify_all();
				});
			} catch (...) {
				error = std::current_exception();
			}
			std::lock_guard<std::mutex> guard(mutex);
			done = true;
			changed.notify_all();
		});
		struct Join {
			std::thread &writer;
			std::stop_source &stop;
			~Join() {
				stop.request_stop();
				if (writer.joinable()) {
					writer.join();
				}
			}
		} join {writer, stop};
		auto wait_blocked = [&] {
			std::unique_lock<std::mutex> guard(mutex);
			const auto target = checks + 3;
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(3), [&] { return done || checks >= target; }));
			REQUIRE_FALSE(done);
			REQUIRE(domain->Metrics().write_attempts == attempts);
		};
		wait_blocked();
		REQUIRE_FALSE(domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(6))));
		disk.available = disk.capacity / 4;
		wait_blocked();
		REQUIRE_FALSE(domain->HasDiskWritePressure());
		REQUIRE(domain->HasBaseFilePressure(table, 1));
		if (cancel) {
			stop.request_stop();
		} else {
			pressure.Resize(0);
		}
		{
			std::unique_lock<std::mutex> guard(mutex);
			REQUIRE(changed.wait_for(guard, std::chrono::seconds(5), [&] { return done; }));
		}
		writer.join();
		if (cancel) {
			REQUIRE(error);
			REQUIRE_THROWS_MATCHES(std::rethrow_exception(error), std::exception,
			                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Contains("cancel")));
			REQUIRE(domain->Metrics().write_attempts == attempts);
			transaction->Rollback();
			pressure.Resize(0);
		} else {
			if (error) {
				std::rethrow_exception(error);
			}
			REQUIRE(result.state == CommitState::COMMITTED);
			const auto flush_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(12);
			while (domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) &&
			       std::chrono::steady_clock::now() < flush_deadline) {
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
			REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 0);
		}
		prepared.reset();
		transaction.reset();
		registration.reset();
		runtime.reset();
		REQUIRE(domain->ManagedBaseFileCount(table, 1) == (cancel ? 6 : 7));
		for (int64_t key = 1; key <= 5; ++key) {
			const auto target = *old->Lookup(table, 1, EncodePrimaryKey(key));
			REQUIRE(domain->CaptureSnapshot()->Lookup(table, 1, target.identity.encoded_primary_key)->location ==
			        target.location);
			REQUIRE(old->Read(table, 1, RowGroupId(key), 0, 1, test_support::BOTH)
			            .data.GetValue(1, 0)
			            .GetValue<int64_t>() == key * 10);
		}
		REQUIRE_FALSE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(6))));
		old.reset();
		idx_t reclaimed = 0;
		for (idx_t pass = 0; pass < 3 && reclaimed < 5; ++pass) {
			reclaimed += domain->Reclaim(64);
		}
		REQUIRE(reclaimed == 5);
		REQUIRE(domain->ManagedBaseFileCount(table, 1) == (cancel ? 1 : 2));
		REQUIRE_FALSE(domain->HasBaseFilePressure(table, 1));
		REQUIRE_FALSE(domain->NeedsRecovery());
	}
	{
		StorageDomain reopened(fs, manager, root, 1, options, backend);
		REQUIRE(reopened.ManagedBaseFileCount(table, 1) == (cancel ? 1 : 2));
		REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes(table, 1) == 0);
		auto view = reopened.CaptureSnapshot();
		for (int64_t key = 1; key <= 5; ++key) {
			const auto rows = view->Read(table, 1, RowGroupId(key), 0, 1, test_support::BOTH);
			REQUIRE(rows.data.GetValue(0, 0).GetValue<int64_t>() == key);
			REQUIRE(rows.data.GetValue(1, 0).GetValue<int64_t>() == key * 10);
		}
		const auto added = view->Lookup(table, 1, EncodePrimaryKey(int64_t(6)));
		REQUIRE(added.has_value() == !cancel);
		if (added) {
			const auto rows = reopened.CaptureSnapshot()->Read(table, 1, added->location.row_group_id,
			                                                   added->location.ordinal, 1, test_support::BOTH);
			REQUIRE(rows.data.GetValue(1, 0).GetValue<int64_t>() == 60);
		}
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->pending_node_bytes() == 0);
}

TEST_CASE("Base file maintenance separates RG counts and retains original snapshot metadata limits",
          "[rocks_l1_group_budget]") {
	const idx_t groups_per_file = GENERATE(32, 128, 64);
	const idx_t group_count = groups_per_file == 64 ? 4096 : 256;
	CAPTURE(groups_per_file, group_count);
	DBConfig config;
	config.SetOptionByName("allow_unsigned_extensions", true);
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	options.base.compress_pages = false;
	const auto root = TestCreatePath("l1-count-cap-audit-" + std::to_string(groups_per_file));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	TableId table;
	{
		auto create = domain->Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1}});
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	}
	for (idx_t key = 0; key < group_count; ++key) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk rows;
		rows.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
		FlatVector::Writer<int64_t>(rows.data[0], 1).WriteValue(int64_t(key));
		const auto value = std::to_string(key) + string(1024 - std::to_string(key).size(), 'x');
		FlatVector::Writer<string_t>(rows.data[1], 1).WriteValue(string_t(value));
		insert->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	if (group_count == 4096) {
		for (RowGroupId first = 1; first <= group_count; first += 64) {
			vector<RowGroupId> batch;
			for (RowGroupId group = first; group < first + 64; ++group) {
				batch.push_back(group);
			}
			auto flush = domain->Begin();
			flush->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = 64;
			flush->StageBaseFlush(table, 1, batch, limits);
			flush->FinishStatement();
			REQUIRE(test_support::Commit(*flush).state == CommitState::COMMITTED);
		}
	} else {
		test_support::FlushBase(*domain, table);
	}
	INFO("Source flush completed");
	const auto groups = domain->CaptureSnapshot()->RowGroups(table, 1);
	REQUIRE(groups.size() == group_count);
	for (idx_t first = 0; first < groups.size(); first += groups_per_file) {
		auto move = domain->Begin();
		move->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = uint32_t(groups_per_file);
		REQUIRE(move->StageBaseRelocation(table, 1, {groups.data() + first, groups_per_file}, limits).files == 1);
		move->FinishStatement();
		REQUIRE(test_support::Commit(*move).state == CommitState::COMMITTED);
	}
	{
		auto configure = domain->Begin();
		configure->BeginStatement();
		BaseStorageOverrides policy;
		policy.l0_target_bytes = 112;
		policy.l1_target_bytes = 256ULL << 10;
		configure->SetBaseStoragePolicy(table, policy);
		configure->FinishStatement();
		REQUIRE(test_support::Commit(*configure).state == CommitState::COMMITTED);
	}
	INFO("Source L1 relocation and policy completed");
	auto old = domain->CaptureSnapshot();
	auto live_files = [&] {
		auto view = domain->CaptureSnapshot();
		auto cursor = view->OpenBaseFileScan();
		idx_t count = 0;
		while (const auto file = cursor->Next()) {
			if (file->references) {
				REQUIRE(file->level == BaseFileLevel::L1);
				++count;
			}
		}
		return count;
	};
	REQUIRE(live_files() == group_count / groups_per_file);
	uint64_t source_bytes = 0;
	{
		auto cursor = old->OpenBaseFileScan();
		while (const auto file = cursor->Next()) {
			if (file->references) {
				REQUIRE(file->reference.file_size < 256ULL << 10);
				StatsOptions verification;
				verification.max_groups = 256;
				REQUIRE(old->GetBaseFileFragmentation(file->reference, 1, verification).dead_bytes == 0);
				source_bytes += file->reference.file_size;
			}
		}
	}
	REQUIRE(source_bytes >= 256ULL << 10);
	if (groups_per_file == 128) {
		for (uint8_t guard = 0; guard < 4; ++guard) {
			CAPTURE(guard);
			auto limited = domain->Begin();
			limited->BeginStatement();
			CompactionOptions limits;
			limits.max_groups = guard == 0 ? 64 : 4096;
			limits.max_file_groups_examined = guard == 1 ? 64 : guard == 3 ? 0 : 4096;
			if (guard == 2) {
				limits.max_groups_examined = 1;
				REQUIRE(limited->StageDueBaseRelocation(table, 1, limits, BaseFileLevel::L1).row_groups == 0);
			} else {
				REQUIRE_THROWS(limited->StageDueBaseRelocation(table, 1, limits, BaseFileLevel::L1));
			}
			limited->Rollback();
		}
	}
	Connection connection(host);
	auto load = connection.Query("LOAD '" + TestBuildDirectory() + "/extension/rocksdb/rocksdb.duckdb_extension'");
	REQUIRE_FALSE(load->HasError());
	REQUIRE_FALSE(connection.Query("SET enable_logging=true")->HasError());
	const auto key = groups_per_file != 128 ? "base_maintenance_max_groups" : "base_maintenance_max_file_groups";
	auto configure = connection.Query(string("SET GLOBAL rocksdb_base_policy = MAP {'") + key + "':64}");
	REQUIRE_FALSE(configure->HasError());
	if (group_count == 4096) {
		auto policy = domain->Begin();
		policy->BeginStatement();
		BaseStorageOverrides exact;
		exact.l0_target_bytes = 112;
		exact.l1_target_bytes = source_bytes;
		policy->SetBaseStoragePolicy(table, exact);
		policy->FinishStatement();
		REQUIRE(test_support::Commit(*policy).state == CommitState::COMMITTED);
	}
	const auto source = old->BaseFiles(table, 1, 1).at(0);
	auto changed = [&] {
		return domain->CaptureSnapshot()->BaseFiles(table, 1, 1).at(0) != source;
	};
	if (group_count == 4096) {
		auto probe = domain->CaptureSnapshot();
		idx_t loaded = 0;
		REQUIRE_THROWS_MATCHES(
		    ([&] {
			    for (auto group : groups) {
				    probe->RowGroup(table, 1, group);
				    ++loaded;
			    }
		    }()),
		    std::exception, ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Storage resource budget")));
		REQUIRE(loaded > 64);
		REQUIRE(loaded < group_count);
		probe.reset();
		auto limited = domain->Begin();
		limited->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = 4096;
		limits.max_file_groups_examined = 4096;
		REQUIRE_THROWS_MATCHES(
		    limited->StageDueBaseRelocation(table, 1, limits, BaseFileLevel::L1), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Contains("Storage resource budget")));
		limited->Rollback();
		REQUIRE_FALSE(changed());
	} else {
		auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
		auto registration = runtime->Register(domain);
		std::this_thread::sleep_for(std::chrono::milliseconds(1100));
		REQUIRE_FALSE(changed());
		auto reset = connection.Query("RESET GLOBAL rocksdb_base_policy");
		REQUIRE_FALSE(reset->HasError());
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
		while (!changed() && std::chrono::steady_clock::now() < deadline) {
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		registration.reset();
		runtime.reset();
		if (!changed()) {
			INFO(connection.Query("SELECT message FROM duckdb_logs() WHERE message LIKE '%Base%'")->ToString());
			REQUIRE(changed());
		}
	}
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->RowGroups(table, 1) == groups);
	for (idx_t key = 0; key < group_count; ++key) {
		CAPTURE(key);
		if (group_count == 4096 && key % 64 == 0) {
			current = domain->CaptureSnapshot();
		}
		const auto target = current->Lookup(table, 1, EncodePrimaryKey(int64_t(key)));
		REQUIRE(target);
		if (group_count == 4096) {
			REQUIRE(target->location.row_group_id == key + 1);
			REQUIRE(target->location.ordinal == 0);
		} else {
			REQUIRE(target->location == old->Lookup(table, 1, EncodePrimaryKey(int64_t(key)))->location);
		}
		const auto row =
		    current->Read(table, 1, target->location.row_group_id, target->location.ordinal, 1, test_support::BOTH);
		REQUIRE(row.data.GetValue(1, 0).GetValue<string>() ==
		        std::to_string(key) + string(1024 - std::to_string(key).size(), 'x'));
	}
	REQUIRE(changed() == (group_count != 4096));
	REQUIRE(live_files() <= (group_count == 4096 ? 64 : 4));
	REQUIRE(old->BaseFiles(table, 1, 1).at(0) == source);
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
}

TEST_CASE("Explicit maintenance pause keeps landing and safe Base GC running", "[rocks_explicit_maintenance]") {
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB db(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	const auto root = TestCreatePath("explicit-maintenance-stop-boundary");
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	auto create = domain->Begin();
	create->BeginStatement();
	auto definition = test_support::Definition();
	definition.base_storage.flush_wait_ms = 1;
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	create.reset();
	auto append = [&](int64_t first) {
		auto transaction = domain->Begin();
		transaction->BeginStatement();
		DataChunk rows;
		test_support::Rows(rows, manager.GetBufferAllocator(), {{first, first * 10}, {first + 1, (first + 1) * 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, rows, test_support::BOTH);
		transaction->FinishStatement();
		REQUIRE(test_support::Commit(*transaction).state == CommitState::COMMITTED);
	};
	append(1);
	test_support::FlushBase(*domain, table);
	auto old = domain->CaptureSnapshot();
	const auto reference = old->BaseFiles(table, 1, 1).front();
	const auto target = old->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	registration->StopMaintenance(table, 1);
	registration->StopMaintenance(table, 1);
	REQUIRE(registration->WaitForMaintenance(table, 1).groups_compacted == 0);
	{
		auto transaction = domain->Begin();
		transaction->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(777);
		transaction->Stage(table, 1, MutationKind::UPDATE, value, test_support::VALUE_ONLY, {&target, 1});
		transaction->FinishStatement();
		REQUIRE(test_support::Commit(*transaction).state == CommitState::COMMITTED);
	}
	append(3);
	const auto landed_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	bool landed = false;
	while (std::chrono::steady_clock::now() < landed_by) {
		if (!domain->CaptureSnapshot()->BaseFiles(table, 1, 2).empty()) {
			landed = true;
			break;
		}
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE(landed);
	REQUIRE(domain->CaptureSnapshot()->Read(table, 1, 1, 0, 1, test_support::BOTH).metrics.delta_records > 0);
	registration->ScheduleMaintenance(table, 1);
	const auto stats = registration->WaitForMaintenance(table, 1);
	REQUIRE(stats.groups_compacted >= 1);
	REQUIRE(stats.column_folds >= 1);
	registration->StopMaintenance(table, 1);
	{
		auto row = domain->CaptureSnapshot()->Read(table, 1, 1, 0, 1, test_support::BOTH);
		REQUIRE(row.metrics.delta_records == 0);
		REQUIRE(row.data.GetValue(1, 0).GetValue<int64_t>() == 777);
	}
	const auto old_path = fs.JoinPath(root, reference.relative_locator);
	REQUIRE(fs.FileExists(old_path));
	REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
	old.reset();
	const auto reclaimed_by = std::chrono::steady_clock::now() + std::chrono::seconds(10);
	while (fs.FileExists(old_path) && std::chrono::steady_clock::now() < reclaimed_by) {
		std::this_thread::sleep_for(std::chrono::milliseconds(10));
	}
	REQUIRE_FALSE(fs.FileExists(old_path));
	registration.reset();
	runtime.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Explicit maintenance reports cancellation and resumes on the existing owner",
          "[rocks_explicit_maintenance_cancel]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	auto domain =
	    make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                   TestCreatePath("explicit-maintenance-cancel"), 1, StorageOptions {}, backend);
	const auto table = test_support::Seed(*domain);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	REQUIRE_THROWS(registration->ScheduleMaintenance(table, 2));
	REQUIRE_THROWS(registration->WaitForMaintenance(table, 2));
	REQUIRE_THROWS(registration->StopMaintenance(table, 2));
	CompactionOptions invalid;
	invalid.max_input_bytes = 0;
	REQUIRE_THROWS(registration->ScheduleMaintenance(table, 1, invalid));
	std::stop_source stop;
	stop.request_stop();
	CompactionOptions cancelled;
	cancelled.stop_token = stop.get_token();
	registration->ScheduleMaintenance(table, 1, cancelled);
	REQUIRE_THROWS_MATCHES(registration->WaitForMaintenance(table, 1), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Matchers::Contains("cancel")));
	registration->ScheduleMaintenance(table, 1);
	REQUIRE(registration->WaitForMaintenance(table, 1).groups_compacted == 0);
	registration->StopMaintenance(table, 1);
	{
		auto drop = domain->Begin();
		drop->BeginStatement();
		drop->DropTable(table);
		drop->FinishStatement();
		REQUIRE(test_support::Commit(*drop).state == CommitState::COMMITTED);
	}
	REQUIRE_THROWS(registration->ScheduleMaintenance(table, 1));
	registration->StopMaintenance(table, 1);
}

TEST_CASE("Explicit maintenance control admission is bounded and released with its registration",
          "[rocks_explicit_maintenance_memory]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	auto domain = make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                             TestCreatePath("explicit-maintenance-memory"), 1, options, backend);
	auto create = domain->Begin();
	create->BeginStatement();
	auto definition = test_support::Definition();
	definition.tablets = {1, 2, 3, 4, 5, 6, 7};
	const auto table = create->CreateTable(definition);
	create->FinishStatement();
	REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	create.reset();
	const auto baseline = manager.GetUsedMemory();
	{
		auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
		auto registration = runtime->Register(domain);
		uint32_t admitted = 0;
		for (auto tablet : definition.tablets) {
			try {
				registration->StopMaintenance(table, tablet);
				++admitted;
			} catch (const InvalidInputException &) {
				REQUIRE(registration->WaitForMaintenance(table, tablet).groups_compacted == 0);
				break;
			}
		}
		REQUIRE(admitted > 0);
		REQUIRE(admitted < definition.tablets.size());
		REQUIRE(manager.GetUsedMemory() > baseline);
	}
	const auto released_by = std::chrono::steady_clock::now() + std::chrono::seconds(1);
	while (manager.GetUsedMemory() != baseline && std::chrono::steady_clock::now() < released_by) {
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(native->stats().active_iterators == 0);
}

TEST_CASE("Dropped tablets release explicit maintenance controls while the catalog stays registered",
          "[rocks_explicit_maintenance_drop_lifetime]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	auto domain =
	    make_shared_ptr<StorageDomain>(FileSystem::GetFileSystem(*db.instance), manager,
	                                   TestCreatePath("maintenance-drop-control-lifetime"), 1, options, backend);
	const auto anchor = test_support::Seed(*domain);
	auto runtime = std::make_shared<BaseMaintenance>(*db.instance, native);
	auto registration = runtime->Register(domain);
	registration->StopMaintenance(anchor, 1);
	for (uint32_t iteration = 0; iteration < 8; ++iteration) {
		const auto table = test_support::Seed(*domain);
		bool admitted = false;
		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
		while (std::chrono::steady_clock::now() < deadline) {
			try {
				registration->StopMaintenance(table, 1);
				admitted = true;
				break;
			} catch (const InvalidInputException &ex) {
				if (string(ex.what()).find("Explicit maintenance controls exceed metadata budget") == string::npos) {
					throw;
				}
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		INFO("iteration=" << iteration);
		REQUIRE(admitted);
		auto drop = domain->Begin();
		drop->BeginStatement();
		drop->DropTable(table);
		drop->FinishStatement();
		REQUIRE(test_support::Commit(*drop).state == CommitState::COMMITTED);
		drop.reset();
		registration->StopMaintenance(table, 1);
	}
	REQUIRE(domain->CaptureSnapshot()->Tables() == vector<TableId> {anchor});
	registration->ScheduleMaintenance(anchor, 1);
	REQUIRE(registration->WaitForMaintenance(anchor, 1).groups_compacted == 0);
	registration->StopMaintenance(anchor, 1);
	registration.reset();
	runtime.reset();
	REQUIRE(native->stats().active_iterators == 0);
}
