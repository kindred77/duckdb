#include "storage_test_helpers.hpp"
#include "test_exception_matcher.hpp"
#include "../../extension/rocksdb/storage/host_native_resources.hpp"
#include "../../extension/rocksdb/storage/bitmap_codec.h"
#include "../../extension/rocksdb/storage/bitmap_merge.h"
#include "../../extension/rocksdb/storage/bitmap_namespace.hpp"
#include "duckdb/main/config.hpp"

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::migration;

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
