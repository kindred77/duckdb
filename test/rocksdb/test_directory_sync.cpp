#include "catch.hpp"
#include "bound_file_system.hpp"
#include "duckdb.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "duckdb/rocksdb/base_file.hpp"
#include "duckdb/rocksdb/storage_domain.hpp"
#include "test_helpers.hpp"

#include <atomic>

using namespace duckdb;
using namespace duckdb::rocks_storage;

namespace {
class ObservedFileSystem : public LocalFileSystem {
public:
	bool reject_file = false;
	bool reject_directory = false;
	string rejected_directory;
	vector<string> events;

	void FileSync(FileHandle &handle) override {
		events.push_back("file");
		if (reject_file) {
			throw IOException("Injected file sync failure");
		}
		LocalFileSystem::FileSync(handle);
	}
	void DirectorySync(Context &context, const string &path) override {
		events.push_back("directory:" + path);
		if (reject_directory || path == rejected_directory) {
			throw IOException("Injected directory sync failure");
		}
		LocalFileSystem::DirectorySync(context, path);
	}
};

class UnsupportedFileSystem : public BaseFileSystem {
public:
	string GetName() const override {
		return "unsupported-directory-sync";
	}
};

class DomainFileSystem : public LocalFileSystem {
public:
	std::atomic<uint64_t> delta_syncs {0};
	std::atomic<bool> reject_delta {false};
	void DirectorySync(Context &context, const string &path) override {
		if (path.ends_with("/delta") || path.ends_with("\\delta")) {
			++delta_syncs;
			if (reject_delta.load()) {
				throw IOException("Injected host Delta directory sync failure");
			}
		}
		LocalFileSystem::DirectorySync(context, path);
	}
};
} // namespace

TEST_CASE("Directory durability supports native directories and rejects files missing paths and disabled sync",
          "[rocks_durability]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("directory-sync");
	fs.CreateDirectory(root);
	REQUIRE_NOTHROW(fs.DirectorySync(root));
	REQUIRE_THROWS(fs.DirectorySync(fs.JoinPath(root, "missing")));
	const auto file = fs.JoinPath(root, "regular");
	fs.OpenFile(file, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
	                      FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
	REQUIRE_THROWS(fs.DirectorySync(file));
	UnsupportedFileSystem unsupported;
	BoundFileSystem bound(unsupported, db.instance->GetContext());
	REQUIRE_THROWS(bound.DirectorySync(root));
	Connection con(db);
	REQUIRE_FALSE(con.Query("SET GLOBAL fsync_mode='NONE'")->HasError());
	REQUIRE_THROWS(fs.DirectorySync(root));
}

TEST_CASE("Base preparation synchronizes file then directories and rejects durability failures", "[rocks_durability]") {
	DuckDB db(nullptr);
	ObservedFileSystem observed;
	BoundFileSystem fs(observed, db.instance->GetContext());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	for (idx_t variant = 0; variant < 3; ++variant) {
		CAPTURE(variant);
		const auto root = TestCreatePath("base-sync-" + std::to_string(variant));
		fs.CreateDirectory(root);
		observed.events.clear();
		observed.reject_file = variant == 1;
		observed.reject_directory = variant == 2;
		string path;
		{
			BaseSegmentWriter writer(fs, manager, root, {1, 2, 3, 1, 7, 1}, {{1, LogicalType::BIGINT}});
			path = fs.JoinPath(root, "base/0000000000000003.yhb");
			if (variant == 0) {
				auto prepared = writer.Finish();
				REQUIRE(prepared.Reference().file_size == 112);
				REQUIRE(observed.events.size() == 3);
				REQUIRE(observed.events[0] == "file");
				REQUIRE(observed.events[1] == "directory:" + fs.JoinPath(root, "base"));
				REQUIRE(observed.events[2] == "directory:" + root);
			} else {
				REQUIRE_THROWS(writer.Finish());
				REQUIRE_THROWS(writer.Finish());
			}
		}
		REQUIRE_FALSE(fs.FileExists(path));
	}
}

TEST_CASE("Base finish durably publishes a directory created by an unfinished writer", "[rocks_base_parent_sync]") {
	DuckDB db(nullptr);
	ObservedFileSystem observed;
	BoundFileSystem fs(observed, db.instance->GetContext());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	for (idx_t variant = 0; variant < 3; ++variant) {
		CAPTURE(variant);
		const auto root = TestCreatePath("base-parent-sync-" + std::to_string(variant));
		fs.CreateDirectory(root);
		auto first = make_uniq<BaseSegmentWriter>(fs, manager, root, BaseFileLayout {1, 2, 3, 1, 7, 1},
		                                          vector<BaseColumnSpec> {{1, LogicalType::BIGINT}});
		if (variant != 1) {
			first.reset();
		}
		observed.events.clear();
		observed.rejected_directory = variant == 2 ? root : string();
		const auto path = fs.JoinPath(root, BaseObjectLocator(4));
		{
			BaseSegmentWriter second(fs, manager, root, {1, 2, 4, 1, 7, 1}, {{1, LogicalType::BIGINT}});
			if (variant == 2) {
				REQUIRE_THROWS(second.Finish());
				REQUIRE_THROWS(second.Finish());
			} else {
				auto prepared = second.Finish();
				REQUIRE(prepared.Reference().object_id == 4);
			}
			REQUIRE(observed.events.size() == 3);
			REQUIRE(observed.events[0] == "file");
			REQUIRE(observed.events[1] == "directory:" + fs.JoinPath(root, "base"));
			REQUIRE(observed.events[2] == "directory:" + root);
		}
		REQUIRE_FALSE(fs.FileExists(path));
		if (first) {
			REQUIRE(fs.FileExists(fs.JoinPath(root, BaseObjectLocator(3))));
		}
	}
}

TEST_CASE("Storage native WAL and manifest directory sync uses the host durability contract",
          "[rocks_durability][rocks_native_durability]") {
	DuckDB db(nullptr);
	DomainFileSystem observed;
	BoundFileSystem fs(observed, db.instance->GetContext());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("native-dir"), 1);
	REQUIRE(observed.delta_syncs.load() > 0);
	const auto initial = observed.delta_syncs.load();
	domain.Flush();
	REQUIRE(observed.delta_syncs.load() >= initial);
}

TEST_CASE("Storage refuses native initialization when the host cannot durably publish Delta filenames",
          "[rocks_durability][rocks_native_durability]") {
	DuckDB db(nullptr);
	DomainFileSystem observed;
	BoundFileSystem fs(observed, db.instance->GetContext());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("native-dir-reject");
	observed.reject_delta = true;
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	REQUIRE(observed.delta_syncs.load() > 0);
	REQUIRE(fs.FileExists(fs.JoinPath(root, "catalog.identity")));
}

TEST_CASE("Storage fences a native flush directory durability failure without changing its known receipt",
          "[rocks_durability][rocks_native_durability]") {
	DuckDB db(nullptr);
	DomainFileSystem observed;
	BoundFileSystem fs(observed, db.instance->GetContext());
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("native-dir-flush"), 1);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	transaction->SetCatalogRecord(1, string("durable WAL"));
	transaction->FinishStatement();
	auto prepared = transaction->PrepareCommit();
	const auto outcome = transaction->Commit(*prepared);
	REQUIRE(outcome.state == CommitState::COMMITTED);
	observed.reject_delta = true;
	REQUIRE_THROWS(domain.Flush());
	REQUIRE(domain.NeedsRecovery());
	REQUIRE_THROWS(domain.Begin());
	REQUIRE(domain.ResolveCommit(outcome.transaction_id).state == CommitState::COMMITTED);
}
