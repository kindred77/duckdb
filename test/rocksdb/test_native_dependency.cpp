#include "catch.hpp"
#include "test_helpers.hpp"
#include "duckdb.hpp"
#include "duckdb/main/database.hpp"
#include "duckdb/rocksdb/storage_contracts.hpp"
#include "rocksdb/convenience.h"
#include "rocksdb/db.h"
#include "rocksdb/file_system.h"
#include "rocksdb/write_batch.h"
#include "test_crypto_provider.hpp"

#include <algorithm>
#include <memory>

#ifdef _WIN32
#include "duckdb/common/dl.hpp"
#include "mbedtls_wrapper.hpp"
#include <bcrypt.h>
#include <array>
#include <chrono>
#endif

using namespace duckdb::rocks_storage;

#ifdef _WIN32
namespace {
class WindowsSha256Probe {
public:
	explicit WindowsSha256Probe(bool reusable) : reusable(reusable) {
		try {
			std::array<wchar_t, MAX_PATH> directory {};
			const auto length = GetSystemDirectoryW(directory.data(), UINT(directory.size()));
			if (!length || length >= directory.size()) {
				throw duckdb::InvalidInputException("Cannot locate the Windows crypto library");
			}
			auto path = duckdb::WindowsUtil::UnicodeToUTF8(directory.data()) + "\\bcrypt.dll";
			module = duckdb::dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
			if (!module) {
				throw duckdb::InvalidInputException("Cannot load the Windows crypto library");
			}
			open = Symbol<decltype(open)>("BCryptOpenAlgorithmProvider");
			close = Symbol<decltype(close)>("BCryptCloseAlgorithmProvider");
			property = Symbol<decltype(property)>("BCryptGetProperty");
			create = Symbol<decltype(create)>("BCryptCreateHash");
			destroy = Symbol<decltype(destroy)>("BCryptDestroyHash");
			update = Symbol<decltype(update)>("BCryptHashData");
			finish = Symbol<decltype(finish)>("BCryptFinishHash");
			Check(open(&algorithm, BCRYPT_SHA256_ALGORITHM, MS_PRIMITIVE_PROVIDER, 0));
			ULONG bytes = 0, actual = 0;
			Check(
			    property(algorithm, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&bytes), sizeof(bytes), &actual, 0));
			if (actual != sizeof(bytes) || !bytes || bytes > 65536) {
				throw duckdb::InvalidInputException("Unexpected Windows SHA256 object size");
			}
			object.resize(bytes);
			Check(property(algorithm, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&bytes), sizeof(bytes), &actual, 0));
			if (actual != sizeof(bytes) || bytes != 32) {
				throw duckdb::InvalidInputException("Unexpected Windows SHA256 digest size");
			}
			if (reusable) {
				Check(create(algorithm, &hash, object.data(), ULONG(object.size()), nullptr, 0,
				             BCRYPT_HASH_REUSABLE_FLAG));
			}
		} catch (...) {
			Release();
			throw;
		}
	}
	~WindowsSha256Probe() {
		Release();
	}
	WindowsSha256Probe(const WindowsSha256Probe &) = delete;
	WindowsSha256Probe &operator=(const WindowsSha256Probe &) = delete;

	void Hash(duckdb::data_ptr_t input, duckdb::idx_t size, std::array<uint8_t, 32> &digest) {
		if (size > UINT32_MAX) {
			throw duckdb::InvalidInputException("Crypto probe input exceeds its byte limit");
		}
		if (!reusable) {
			Check(create(algorithm, &hash, object.data(), ULONG(object.size()), nullptr, 0, 0));
		}
		Check(update(hash, input, ULONG(size), 0));
		Check(finish(hash, digest.data(), ULONG(digest.size()), 0));
		if (!reusable) {
			Check(destroy(hash));
			hash = nullptr;
		}
	}
	duckdb::idx_t ObjectBytes() const {
		return object.size();
	}
	void HashIndependent(duckdb::const_data_ptr_t input, duckdb::idx_t size, duckdb::data_ptr_t output,
	                     bool pseudo = false) const {
		alignas(uint64_t) std::array<UCHAR, 4096> state;
		std::array<UCHAR, 4096> source;
		if (object.size() > state.size()) {
			throw duckdb::InvalidInputException("Windows SHA256 object exceeds the probe stack limit");
		}
		BCRYPT_HASH_HANDLE local = nullptr;
		try {
			Check(create(pseudo ? BCRYPT_SHA256_ALG_HANDLE : algorithm, &local, state.data(), ULONG(state.size()),
			             nullptr, 0, 0));
			while (size) {
				const auto count = duckdb::MinValue<duckdb::idx_t>(size, source.size());
				memcpy(source.data(), input, count);
				Check(update(local, source.data(), ULONG(count), 0));
				input += count;
				size -= count;
			}
			Check(finish(local, output, 32, 0));
			const auto status = destroy(local);
			local = nullptr;
			Check(status);
		} catch (...) {
			if (local) {
				destroy(local);
			}
			throw;
		}
	}

private:
	template <class T>
	T Symbol(const char *name) {
		auto symbol = duckdb::dlsym(module, name);
		if (!symbol) {
			throw duckdb::InvalidInputException("Missing Windows crypto function: %s", name);
		}
		return reinterpret_cast<T>(symbol);
	}
	static void Check(NTSTATUS status) {
		if (status < 0) {
			throw duckdb::InvalidInputException("Windows SHA256 diagnostic failed: %d", status);
		}
	}
	void Release() {
		if (hash && destroy) {
			destroy(hash);
		}
		if (algorithm && close) {
			close(algorithm, 0);
		}
		if (module) {
			duckdb::dlclose(module);
		}
	}

	void *module = nullptr;
	BCRYPT_ALG_HANDLE algorithm = nullptr;
	BCRYPT_HASH_HANDLE hash = nullptr;
	decltype(&BCryptOpenAlgorithmProvider) open = nullptr;
	decltype(&BCryptCloseAlgorithmProvider) close = nullptr;
	decltype(&BCryptGetProperty) property = nullptr;
	decltype(&BCryptCreateHash) create = nullptr;
	decltype(&BCryptDestroyHash) destroy = nullptr;
	decltype(&BCryptHashData) update = nullptr;
	decltype(&BCryptFinishHash) finish = nullptr;
	std::vector<UCHAR> object;
	bool reusable;
};
} // namespace

namespace duckdb::rocks_storage::test_support {
class WindowsSHA256TestProvider final : public duckdb_mbedtls::MbedTlsWrapper::AESStateMBEDTLSFactory {
public:
	explicit WindowsSHA256TestProvider(shared_ptr<SHA256ProbeCounters> counters)
	    : probe(false), counters(std::move(counters)) {
	}
	void Hash(CryptoHashFunction function, const_data_ptr_t input, idx_t size, data_ptr_t output) const override {
		if (function != CryptoHashFunction::SHA256) {
			AESStateMBEDTLSFactory::Hash(function, input, size, output);
			return;
		}
		probe.HashIndependent(input, size, output);
		++counters->calls;
		counters->bytes += size;
	}
	unique_ptr<CryptoHashState> CreateHashState(CryptoHashFunction function) const override {
		return function == CryptoHashFunction::SHA256 ? EncryptionUtil::CreateHashState(function)
		                                              : AESStateMBEDTLSFactory::CreateHashState(function);
	}

private:
	WindowsSha256Probe probe;
	shared_ptr<SHA256ProbeCounters> counters;
};
shared_ptr<EncryptionUtil> CreateWindowsSHA256Probe(shared_ptr<SHA256ProbeCounters> counters) {
	return make_shared_ptr<WindowsSHA256TestProvider>(std::move(counters));
}
} // namespace duckdb::rocks_storage::test_support

TEST_CASE("Windows SHA256 native components preserve digests and measure per-page authentication cost",
          "[.][rocks_sha256_kernel]") {
	using namespace duckdb;
	DuckDB db(nullptr);
	WindowsSha256Probe fresh(false), reusable(true);
	auto selected = db.instance->GetHashUtil(CryptoHashFunction::SHA256);
	auto portable = db.instance->GetMbedTLSUtil(true);
	auto portable_state = portable->CreateHashState(CryptoHashFunction::SHA256);
	auto selected_state = selected->CreateHashState(CryptoHashFunction::SHA256);
	auto digest = [&](idx_t backend, data_ptr_t input, idx_t size, std::array<uint8_t, 32> &output) {
		if (backend == 0) {
			duckdb_mbedtls::MbedTlsWrapper::ComputeSha256Hash(reinterpret_cast<const char *>(input), size,
			                                                  reinterpret_cast<char *>(output.data()));
		} else if (backend == 1) {
			fresh.Hash(input, size, output);
		} else if (backend == 2) {
			reusable.Hash(input, size, output);
		} else if (backend < 5) {
			fresh.HashIndependent(input, size, output.data(), backend == 4);
		} else if (backend == 5) {
			selected->Hash(CryptoHashFunction::SHA256, input, size, output.data());
		} else if (backend == 6) {
			portable_state->Hash(input, size, output.data());
		} else {
			selected_state->Hash(input, size, output.data());
		}
	};
	for (idx_t size : {0, 1, 55, 56, 63, 64, 65, 127, 128, 129, 4096, 16384, 65536, 1048576}) {
		std::vector<uint8_t> input(size + 8);
		for (idx_t index = 0; index < input.size(); ++index) {
			input[index] = uint8_t(index * 131 + 17);
		}
		const auto original = input;
		for (idx_t offset = 0; offset < 8; ++offset) {
			std::array<uint8_t, 32> expected, actual;
			digest(0, input.data() + offset, size, expected);
			for (idx_t backend : {1, 2, 3, 4, 5, 6, 7}) {
				digest(backend, input.data() + offset, size, actual);
				REQUIRE(actual == expected);
				REQUIRE(input == original);
			}
		}
	}
	for (auto value : {string(), string("abc")}) {
		std::array<uint8_t, 32> expected, actual;
		std::array<char, 64> hex;
		digest(0, reinterpret_cast<data_ptr_t>(&value[0]), value.size(), expected);
		for (idx_t backend : {1, 2, 3, 4, 5, 6, 7}) {
			digest(backend, reinterpret_cast<data_ptr_t>(&value[0]), value.size(), actual);
			REQUIRE(actual == expected);
		}
		duckdb_mbedtls::MbedTlsWrapper::ToBase16(reinterpret_cast<char *>(expected.data()), hex.data(),
		                                         expected.size());
		REQUIRE(string(hex.data(), hex.size()) ==
		        (value.empty() ? "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"
		                       : "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
	}
	const auto path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(path.empty());
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto output =
	    fs.OpenFile(path + ".sha256_kernel.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header = "bytes,calls,window,backend,wall_ns,guard,object_bytes\n";
	fs.Write(*output, header.data(), header.size(), 0);
	const std::array<idx_t, 16> schedule {0, 1, 2, 3, 4, 5, 6, 7, 7, 6, 5, 4, 3, 2, 1, 0};
	const std::array<const char *, 8> names {"mbedtls",    "cng_fresh", "cng_reusable",   "cng_copy",
	                                         "cng_pseudo", "selected",  "portable_state", "selected_state"};
	for (idx_t bytes : {1, 32, 64, 128, 256, 512, 1024, 4096, 16384, 65536}) {
		std::vector<uint8_t> input(bytes);
		for (idx_t index = 0; index < bytes; ++index) {
			input[index] = uint8_t(index * 131 + 17);
		}
		std::array<uint8_t, 32> expected, actual;
		digest(0, input.data(), bytes, expected);
		for (idx_t warmup = 0; warmup < 128; ++warmup) {
			for (idx_t backend : {0, 1, 2, 3, 4, 5, 6, 7}) {
				digest(backend, input.data(), bytes, actual);
				REQUIRE(actual == expected);
			}
		}
		const auto calls = MinValue<idx_t>(16384, (16ULL << 20) / bytes);
		uint64_t expected_guard = 0;
		for (idx_t call = 0; call < calls; ++call) {
			expected_guard += expected[call % expected.size()];
		}
		for (idx_t window = 0; window < 32; ++window) {
			const auto backend = schedule[window % schedule.size()];
			uint64_t guard = 0;
			const auto begin = std::chrono::steady_clock::now();
			for (idx_t call = 0; call < calls; ++call) {
				digest(backend, input.data(), bytes, actual);
				guard += actual[call % actual.size()];
			}
			const auto wall =
			    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - begin).count();
			REQUIRE(actual == expected);
			REQUIRE(guard == expected_guard);
			auto line = std::to_string(bytes) + "," + std::to_string(calls) + "," + std::to_string(window) + "," +
			            names[backend] + "," + std::to_string(wall) + "," + std::to_string(guard) + "," +
			            (backend == 0 || backend == 6 ? string("0")
			             : backend < 5                ? std::to_string(fresh.ObjectBytes())
			                                          : string()) +
			            "\n";
			fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
		}
	}
	output->Sync();
}
#endif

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

TEST_CASE("Rocks forward iteration honors a changed exclusive bound after reseek", "[rocks_dependency]") {
	auto db = OpenDependency(duckdb::TestCreatePath("rocks-reseek"));
	rocksdb::WriteBatch batch;
	for (auto key : {"a", "b", "c", "d", "e"}) {
		REQUIRE(batch.Put(key, key).ok());
	}
	REQUIRE(db->Write({}, &batch).ok());
	REQUIRE(db->Flush(rocksdb::FlushOptions {}).ok());
	NativeSnapshot old(*db);
	REQUIRE(old.value != nullptr);
	REQUIRE(db->Delete({}, "c").ok());
	REQUIRE(db->Flush(rocksdb::FlushOptions {}).ok());

	for (bool previous : {false, true}) {
		rocksdb::Slice upper("e");
		rocksdb::ReadOptions reads;
		reads.snapshot = previous ? old.value : nullptr;
		reads.iterate_upper_bound = &upper;
		std::unique_ptr<rocksdb::Iterator> it(db->NewIterator(reads));
		it->Seek("b");
		REQUIRE(it->Valid());
		it->Next();
		REQUIRE(it->Valid());
		REQUIRE(it->key().ToString() == (previous ? "c" : "d"));
		it->Prev();
		REQUIRE(it->Valid());
		REQUIRE(it->key().ToString() == "b");
		it->Next();
		REQUIRE(it->Valid());
		REQUIRE(it->key().ToString() == (previous ? "c" : "d"));

		upper = rocksdb::Slice("c");
		it->Seek("a");
		REQUIRE(it->Valid());
		it->Next();
		REQUIRE(it->Valid());
		REQUIRE(it->key().ToString() == "b");
		it->Next();
		REQUIRE_FALSE(it->Valid());
		REQUIRE(it->status().ok());
	}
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
