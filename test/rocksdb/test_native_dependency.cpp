#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb.hpp"
#include "duckdb/rocksdb/storage_contracts.hpp"
#include "rocksdb/convenience.h"
#include "rocksdb/db.h"
#include "rocksdb/file_system.h"
#include "rocksdb/write_batch.h"

#include <algorithm>
#include <memory>

using namespace duckdb::rocks_storage;

#ifdef _WIN32
TEST_CASE("Rocks Windows filesystem supports long UTF8 paths across creation flush and reopen",
          "[rocks_dependency][rocks_windows]") {
	duckdb::DuckDB host(nullptr);
	auto &fs = duckdb::FileSystem::GetFileSystem(*host.instance);
	auto path = duckdb::TestCreatePath("long-native");
	fs.CreateDirectory(path);
	for (uint32_t index = 0; index < 3; ++index) {
		path = fs.JoinPath(path, std::string(80, char('a' + index)) + "-\xE4\xB8\xAD\xE6\x96\x87");
		fs.CreateDirectory(path);
	}
	path = fs.JoinPath(path, "db");
	REQUIRE(path.size() > 260);
	rocksdb::Options options;
	options.create_if_missing = true;
	{
		std::unique_ptr<rocksdb::DB> db;
		const auto status = rocksdb::DB::Open(options, path, &db);
		const auto detail = status.ToString();
		INFO(duckdb::Value::BLOB(reinterpret_cast<const uint8_t *>(detail.data()), detail.size()).ToString());
		REQUIRE(status.ok());
		rocksdb::WriteOptions write;
		write.sync = true;
		REQUIRE(db->Put(write, "key", "value").ok());
		REQUIRE(db->Flush(rocksdb::FlushOptions {}).ok());
	}
	std::unique_ptr<rocksdb::DB> db;
	const auto status = rocksdb::DB::Open(options, path, &db);
	const auto detail = status.ToString();
	INFO(duckdb::Value::BLOB(reinterpret_cast<const uint8_t *>(detail.data()), detail.size()).ToString());
	REQUIRE(status.ok());
	std::string value;
	REQUIRE(db->Get({}, "key", &value).ok());
	REQUIRE(value == "value");
}

TEST_CASE("Rocks Windows system errors produce valid UTF8 independently of the active code page",
          "[rocks_dependency][rocks_windows]") {
	const auto missing = duckdb::TestCreatePath("missing-native-error");
	std::unique_ptr<rocksdb::FSSequentialFile> file;
	const auto status = rocksdb::Env::Default()->GetFileSystem()->NewSequentialFile(missing, {}, &file, nullptr);
	REQUIRE_FALSE(status.ok());
	REQUIRE_NOTHROW(duckdb::Value(status.ToString()));
}
#endif

namespace {
std::unique_ptr<rocksdb::DB> OpenDependency(const std::string &path) {
	rocksdb::Options options;
	options.create_if_missing = true;
	options.compression = rocksdb::kLZ4Compression;
	std::unique_ptr<rocksdb::DB> result;
	auto status = rocksdb::DB::Open(options, path, &result);
	REQUIRE(status.ok());
	return result;
}

struct NativeSnapshot {
	explicit NativeSnapshot(rocksdb::DB &owner) : owner(owner), value(owner.GetSnapshot()) {
	}
	~NativeSnapshot() {
		owner.ReleaseSnapshot(value);
	}
	rocksdb::DB &owner;
	const rocksdb::Snapshot *value; // borrowed from the external owner, never a serialized identity
};
} // namespace

TEST_CASE("Rocks native dependency supports atomic CF writes snapshot ranges and reopen", "[rocks_dependency]") {
	const auto path = duckdb::TestCreatePath("rocks-atomic");
	const KeyNamespace primary {KeyDomain::PRIMARY_KEY, 1, 2, 3};
	const auto key = EncodePrimaryIndexKey(primary, EncodePrimaryKey(int64_t(42)));
	const auto foreign = EncodePrimaryIndexKey({KeyDomain::PRIMARY_KEY, 1, 2, 4}, EncodePrimaryKey(int64_t(43)));
	const auto meta = EncodeNamespace({KeyDomain::CATALOG, 1, 0, 0}) + "head";
	{
		auto db = OpenDependency(path);
		rocksdb::ColumnFamilyHandle *handle = nullptr;
		REQUIRE(db->CreateColumnFamily(rocksdb::ColumnFamilyOptions {}, "delta", &handle).ok());
		std::unique_ptr<rocksdb::ColumnFamilyHandle> delta(handle); // handle must be destroyed before DB
		{
			NativeSnapshot old(*db);
			REQUIRE(old.value != nullptr);
			rocksdb::WriteBatch batch;
			batch.Put(meta, "manifest-1");
			batch.Put(delta.get(), key, "value-42");
			batch.Put(delta.get(), foreign, "foreign");
			rocksdb::WriteOptions writes;
			writes.sync = true;
			REQUIRE_FALSE(writes.disableWAL);
			REQUIRE(db->Write(writes, &batch).ok());
			std::string value;
			rocksdb::ReadOptions previous;
			previous.snapshot = old.value;
			REQUIRE(db->Get(previous, meta, &value).IsNotFound());
			REQUIRE(db->Get(previous, delta.get(), key, &value).IsNotFound());
			NativeSnapshot current(*db);
			rocksdb::ReadOptions reads;
			reads.snapshot = current.value;
			REQUIRE(db->Get(reads, meta, &value).ok());
			REQUIRE(value == "manifest-1");
			REQUIRE(db->Get(reads, delta.get(), key, &value).ok());
			REQUIRE(value == "value-42");
			auto bounds = NamespaceRange(primary);
			rocksdb::Slice lower(bounds.lower), upper(bounds.upper);
			reads.iterate_lower_bound = &lower;
			reads.iterate_upper_bound = &upper;
			std::unique_ptr<rocksdb::Iterator> iterator(db->NewIterator(reads, delta.get()));
			iterator->SeekToFirst();
			REQUIRE(iterator->Valid());
			REQUIRE(iterator->key().ToString() == key);
			iterator->Next();
			REQUIRE_FALSE(iterator->Valid());
			REQUIRE(iterator->status().ok());
		}
		REQUIRE(db->DestroyColumnFamilyHandle(delta.release()).ok());
	}
	// Reopen all existing CFs, checking that the durable batch is still coherent.
	std::unique_ptr<rocksdb::DB> db;
	std::vector<rocksdb::ColumnFamilyDescriptor> columns {{rocksdb::kDefaultColumnFamilyName, {}}, {"delta", {}}};
	std::vector<rocksdb::ColumnFamilyHandle *> handles;
	auto status = rocksdb::DB::Open(rocksdb::DBOptions {}, path, columns, &handles, &db);
	std::vector<std::unique_ptr<rocksdb::ColumnFamilyHandle>> owners;
	for (auto handle : handles)
		owners.emplace_back(handle);
	REQUIRE(status.ok());
	REQUIRE(handles.size() == 2);
	std::string value;
	REQUIRE(db->Get({}, handles[0], meta, &value).ok());
	REQUIRE(value == "manifest-1");
	REQUIRE(db->Get({}, handles[1], key, &value).ok());
	REQUIRE(value == "value-42");
	for (auto &owner : owners)
		REQUIRE(db->DestroyColumnFamilyHandle(owner.release()).ok());
}

TEST_CASE("Rocks shares native LZ4 and flushes compressed data with UTF8 paths", "[rocks_dependency]") {
	const auto &supported = rocksdb::GetSupportedCompressions();
	REQUIRE(std::find(supported.begin(), supported.end(), rocksdb::kLZ4Compression) != supported.end());
	REQUIRE(std::find(supported.begin(), supported.end(), rocksdb::kLZ4HCCompression) == supported.end());
	const auto path = duckdb::TestCreatePath("rocks-\xE4\xB8\xAD\xE6\x96\x87");
	const std::string value(16384, 'x');
	{
		auto db = OpenDependency(path);
		rocksdb::WriteBatch batch;
		for (int i = 0; i < 100; ++i)
			batch.Put(std::to_string(i), value);
		rocksdb::WriteOptions writes;
		writes.sync = true;
		REQUIRE(db->Write(writes, &batch).ok());
		rocksdb::FlushOptions flush;
		flush.wait = true;
		REQUIRE(db->Flush(flush).ok());
		uint64_t disk_bytes = 0;
		REQUIRE(db->GetIntProperty("rocksdb.total-sst-files-size", &disk_bytes));
		REQUIRE(disk_bytes > 0);
		REQUIRE(disk_bytes < value.size() * 100 / 4); // Confirms actual compression, not a supported-codec label.
	}
	auto db = OpenDependency(path);
	std::string actual;
	REQUIRE(db->Get({}, "42", &actual).ok());
	REQUIRE(actual == value);
}

TEST_CASE("Rocks rejects unavailable HC encoder and positive LZ4 levels instead of silently losing compression",
          "[rocks_dependency]") {
	for (int variant = 0; variant < 5; ++variant) {
		CAPTURE(variant);
		rocksdb::Options options;
		options.create_if_missing = true;
		options.compression = rocksdb::kLZ4Compression;
		if (variant == 0)
			options.compression = rocksdb::kLZ4HCCompression;
		if (variant == 1)
			options.compression_opts.level = 9;
		if (variant == 2) {
			options.compression_per_level = {rocksdb::kNoCompression, rocksdb::kLZ4Compression};
			options.compression_opts.level = 9;
		}
		if (variant == 3) {
			options.bottommost_compression = rocksdb::kLZ4Compression;
			options.bottommost_compression_opts.enabled = true;
			options.bottommost_compression_opts.level = 9;
		}
		if (variant == 4)
			options.bottommost_compression = rocksdb::kLZ4HCCompression;
		std::unique_ptr<rocksdb::DB> db;
		auto status = rocksdb::DB::Open(options, duckdb::TestCreatePath("hc-" + std::to_string(variant)), &db);
		REQUIRE_FALSE(status.ok());
		REQUIRE(db == nullptr);
	}
	for (auto level : {-1, 0, rocksdb::CompressionOptions::kDefaultCompressionLevel}) {
		rocksdb::Options options;
		options.create_if_missing = true;
		options.compression = rocksdb::kLZ4Compression;
		options.compression_opts.level = level;
		std::unique_ptr<rocksdb::DB> db;
		REQUIRE(rocksdb::DB::Open(options, duckdb::TestCreatePath("fast-" + std::to_string(level)), &db).ok());
	}
}

TEST_CASE("Rocks blob compression validates encoder levels and preserves fast LZ4", "[rocks_dependency]") {
	for (auto level : {9, -1, 0, rocksdb::CompressionOptions::kDefaultCompressionLevel}) {
		CAPTURE(level);
		rocksdb::Options options;
		options.create_if_missing = true;
		options.enable_blob_files = true;
		options.min_blob_size = 0;
		options.blob_compression_type = rocksdb::kLZ4Compression;
		options.blob_compression_opts.level = level;
		std::unique_ptr<rocksdb::DB> db;
		auto status = rocksdb::DB::Open(options, duckdb::TestCreatePath("blob-level-" + std::to_string(level)), &db);
		if (level == 9) {
			REQUIRE_FALSE(status.ok());
			REQUIRE(db == nullptr);
			continue;
		}
		REQUIRE(status.ok());
		const std::string value(16384, 'b');
		REQUIRE(db->Put({}, "key", value).ok());
		rocksdb::FlushOptions flush;
		flush.wait = true;
		REQUIRE(db->Flush(flush).ok());
		uint64_t blob_bytes = 0;
		REQUIRE(db->GetIntProperty("rocksdb.total-blob-file-size", &blob_bytes));
		REQUIRE(blob_bytes > 0);
		REQUIRE(blob_bytes < value.size() / 4);
		std::string actual;
		REQUIRE(db->Get({}, "key", &actual).ok());
		REQUIRE(actual == value);
	}
}
