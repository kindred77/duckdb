#include "storage_test_helpers.hpp"
#include "storage_file_observation.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "../../extension/rocksdb/storage/reclaim_policy.h"
#include "../../extension/rocksdb/io/verified_synopsis.hpp"
#include "test_exception_matcher.hpp"
#include "rocksdb/bounded_compaction.h"
#include "rocksdb/utilities/stackable_db.h"
#include "rocksdb/file_system.h"
#include "bound_file_system.hpp"
#include "duckdb/common/local_file_system.hpp"
#include <algorithm>
#include <chrono>
#include <future>

using namespace duckdb;
using namespace duckdb::rocks_storage;
using namespace duckdb::rocks_storage::test_support;

namespace {
struct SynopsisCacheObserver final : rocksdb::StackableDB {
	explicit SynopsisCacheObserver(std::unique_ptr<rocksdb::DB> db) : StackableDB(std::move(db)) {
	}
	rocksdb::Status Get(const rocksdb::ReadOptions &options, rocksdb::ColumnFamilyHandle *column,
	                    const rocksdb::Slice &key, rocksdb::PinnableSlice *value, std::string *timestamp) override {
		++calls;
		if (options.snapshot != expected_snapshot.get() || options.rate_limiter_priority != rocksdb::Env::IO_USER) {
			return rocksdb::Status::Corruption("changed snapshot or priority");
		}
		if (options.fill_cache || fault == 3) {
			value->PinSelf(rocksdb::Slice("partial"));
			if (fault == 1) {
				return rocksdb::Status::Busy("controlled cache busy");
			}
			if (fault == 2) {
				return rocksdb::Status::Corruption("controlled corrupt metadata");
			}
			return rocksdb::Status::MemoryLimit("controlled block cache capacity");
		}
		uncached_empty = value->empty();
		if (fault == 4 || fault == 5) {
			value->PinSlice(
			    rocksdb::Slice(synopsis_bytes),
			    [](void *data, void *) {
				    auto &source = *static_cast<SynopsisCacheObserver *>(data);
				    ++source.released;
				    std::fill(source.synopsis_bytes.begin(), source.synopsis_bytes.end(), '\0');
			    },
			    this, nullptr);
			return rocksdb::Status::OK();
		}
		return StackableDB::Get(options, column, key, value, timestamp);
	}
	optional_ptr<const rocksdb::Snapshot> expected_snapshot;
	idx_t calls = 0;
	uint32_t fault = 0;
	bool uncached_empty = false;
	string synopsis_bytes;
	idx_t released = 0;
};
} // namespace

TEST_CASE("Packed synopsis verification checks each payload and releases all blocks", "[rocks_synopsis_pressure]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	{
		auto cache = CreateVerifiedBasePages(manager);
		for (idx_t i = 0; i < 8193; ++i) {
			auto bytes = std::to_string(i);
			bytes.resize(i % 2 ? 96 : 480, 'x');
			auto digest = synopsis::Digest(bytes);
			REQUIRE(synopsis::VerifyPayload(*cache, bytes, digest));
			REQUIRE(synopsis::VerifyPayload(*cache, bytes, digest));
			bytes.back() ^= 1;
			REQUIRE_FALSE(synopsis::VerifyPayload(*cache, bytes, digest));
			bytes.pop_back();
			REQUIRE_FALSE(synopsis::VerifyPayload(*cache, bytes, digest));
		}
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Synopsis verification releases its blocks and falls back under pressure", "[rocks_synopsis_pressure]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const StorageColumn column {1, LogicalType::BIGINT, false};
	synopsis::ColumnSynopsis summary {1, 0, synopsis::GROUP_PAGE, 1, synopsis::Coverage::SUPPORTED, false, true};
	summary.minimum = summary.maximum = Value::BIGINT(17);
	auto bytes = synopsis::Encode(column, summary, manager.GetBufferAllocator());
	const auto baseline = manager.GetUsedMemory();
	const auto limit = manager.GetMaxMemory();
	{
		auto cache = CreateVerifiedBasePages(manager);
		auto read = [&] {
			return synopsis::Decode(column, bytes, 1, 0, synopsis::GROUP_PAGE, 1, manager.GetBufferAllocator(), nullptr,
			                        {}, cache.get());
		};
		SECTION("evicted") {
			REQUIRE(read().minimum == summary.minimum);
			const auto used = manager.GetUsedMemory();
			REQUIRE(used > baseline);
			manager.SetMemoryLimit(used - 1);
			manager.SetMemoryLimit(limit);
			REQUIRE(manager.GetUsedMemory() < used);
		}
		SECTION("no metadata admission") {
			manager.SetMemoryLimit(baseline + 1024 * 1024);
			REQUIRE(read().minimum == summary.minimum);
			manager.SetMemoryLimit(limit);
			REQUIRE(manager.GetUsedMemory() == baseline);
		}
		bytes.back() ^= 1;
		REQUIRE_THROWS(read());
		bytes.back() ^= 1;
		REQUIRE(read().maximum == summary.maximum);
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
}

TEST_CASE("Synopsis cache capacity fallback preserves snapshot and error boundaries",
          "[rocks_synopsis_cache_capacity]") {
	uint32_t fault = 0;
	SECTION("cache capacity falls back to the original uncached read") {
	}
	SECTION("busy remains backpressure") {
		fault = 1;
	}
	SECTION("corruption remains an error") {
		fault = 2;
	}
	SECTION("uncached capacity failure does not loop") {
		fault = 3;
	}
	SECTION("decoded value survives pin release") {
		fault = 4;
	}
	SECTION("invalid checksum releases the pin") {
		fault = 5;
	}
	SECTION("warm synopsis verification still checks current payload and checksum") {
		fault = 6;
	}
	std::optional<rocksdb::Status> iterator_error;
	SECTION("failed iterator releases its slot before the first point read") {
		iterator_error = rocksdb::Status::MemoryLimit("controlled iterator pressure");
	}
	SECTION("no iterator slot uses point reads directly") {
		iterator_error = rocksdb::Status::Busy("controlled iterator slots");
	}
	SECTION("iterator corruption does not become a point read") {
		iterator_error = rocksdb::Status::Corruption("controlled iterator corruption");
	}
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto core = make_shared_ptr<domain_detail::DomainCore>(FileSystem::GetFileSystem(*db.instance), manager,
	                                                       TestCreatePath("synopsis-cache-capacity"), 1,
	                                                       StorageOptions {}, NativeDeltaOptions {});
	const auto original = fault >= 4 ? Value(string(100, 'a')) : Value::BIGINT(17);
	const StorageColumn column {1, original.type(), false};
	synopsis::ColumnSynopsis summary {1, 0, synopsis::GROUP_PAGE, 1, synopsis::Coverage::SUPPORTED, false, true};
	summary.minimum = summary.maximum = original;
	const auto key = domain_detail::SynopsisKey(1, 1, 1, 1, 0, synopsis::GROUP_PAGE);
	auto bytes = synopsis::Encode(column, summary, manager.GetBufferAllocator());
	REQUIRE(core->db->Put(rocksdb::WriteOptions {}, key, bytes).ok());
	domain_detail::SnapshotCore snapshot(core);
	auto snapshot_bytes = std::move(bytes);
	if (fault == 6) {
		auto cache = core->options.base.verified_pages.get();
		auto decode = [&](const string &record) {
			return synopsis::Decode(column, record, 1, 0, synopsis::GROUP_PAGE, 1, manager.GetBufferAllocator(),
			                        nullptr, {}, cache);
		};
		REQUIRE(snapshot_bytes.size() <= 512);
		REQUIRE(decode(snapshot_bytes).minimum == original);
		REQUIRE(decode(snapshot_bytes).maximum == original);
		auto damaged = snapshot_bytes;
		damaged[damaged.size() - 33] ^= 1;
		REQUIRE_THROWS(decode(damaged));
		damaged = snapshot_bytes;
		damaged.back() ^= 1;
		REQUIRE_THROWS(decode(damaged));
		REQUIRE(decode(snapshot_bytes).minimum == original);
		domain_detail::SnapshotCore next(core);
		summary.minimum = summary.maximum = Value(string(100, 'b'));
		const auto updated = synopsis::Encode(column, summary, manager.GetBufferAllocator());
		REQUIRE(core->db->Put(rocksdb::WriteOptions {}, key, updated).ok());
		domain_detail::SnapshotCore latest(core);
		auto read = [&](const domain_detail::SnapshotCore &view) {
			return domain_detail::ReadSynopsis(view, nullptr, nullptr, column, 1, 1, 1, 0, synopsis::GROUP_PAGE, 1);
		};
		REQUIRE(read(latest).maximum == summary.maximum);
		REQUIRE(read(next).minimum == original);
		return;
	}
	summary.minimum = summary.maximum = fault >= 4 ? Value(string(100, 'b')) : Value::BIGINT(29);
	bytes = synopsis::Encode(column, summary, manager.GetBufferAllocator());
	REQUIRE(core->db->Put(rocksdb::WriteOptions {}, key, bytes).ok());
	core->db = std::make_unique<SynopsisCacheObserver>(std::move(core->db));
	auto &observer = static_cast<SynopsisCacheObserver &>(*core->db);
	observer.fault = fault;
	observer.expected_snapshot = snapshot.snapshot;
	if (iterator_error) {
		idx_t calls_at_release = NumericLimits<idx_t>::Maximum();
		std::unique_ptr<rocksdb::Iterator> pages(rocksdb::NewErrorIterator(*iterator_error));
		pages->RegisterCleanup(
		    [](void *count, void *source) {
			    *static_cast<idx_t *>(count) = static_cast<SynopsisCacheObserver *>(source)->calls;
		    },
		    &calls_at_release, &observer);
		domain_detail::SynopsisStream stream;
		stream.Open(std::move(pages));
		ScanReadMetrics metrics;
		auto read = [&] {
			return domain_detail::ReadSynopsis(snapshot, nullptr, nullptr, column, 1, 1, 1, 0, synopsis::GROUP_PAGE, 1,
			                                   &metrics, nullptr, true, nullptr, {}, &stream);
		};
		if (iterator_error->IsCorruption()) {
			REQUIRE_THROWS_MATCHES(
			    read(), std::exception,
			    ExceptionMatches(ExceptionType::IO, Catch::Matchers::Contains("controlled iterator corruption")));
			REQUIRE(observer.calls == 0);
			return;
		}
		for (idx_t i = 0; i < 2; ++i) {
			REQUIRE(read().minimum == original);
			REQUIRE(calls_at_release == 0);
		}
		REQUIRE(metrics.synopsis_iterator_attempts == (iterator_error->IsBusy() ? 0 : 1));
		REQUIRE(metrics.synopsis_pinned_gets == 2);
		REQUIRE(observer.calls == 4);
		return;
	}
	if (fault >= 4) {
		observer.synopsis_bytes = std::move(snapshot_bytes);
		if (fault == 5) {
			observer.synopsis_bytes.back() ^= 1;
		}
	}
	auto read = [&]() {
		return domain_detail::ReadSynopsis(snapshot, nullptr, nullptr, column, 1, 1, 1, 0, synopsis::GROUP_PAGE, 1);
	};
	if (fault == 5) {
		REQUIRE_THROWS_MATCHES(
		    read(), std::exception,
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Matchers::Contains("Invalid synopsis checksum")));
	} else if (fault == 0 || fault == 4) {
		const auto result = read();
		REQUIRE(result.minimum == original);
		REQUIRE(result.maximum == original);
		REQUIRE(observer.uncached_empty);
	} else if (fault == 2) {
		REQUIRE_THROWS_MATCHES(
		    read(), std::exception,
		    ExceptionMatches(ExceptionType::IO, Catch::Matchers::Contains("controlled corrupt metadata")));
	} else {
		REQUIRE_THROWS_MATCHES(read(), std::exception,
		                       ExceptionMatches(ExceptionType::TRANSACTION, Catch::Matchers::Contains("backpressure")));
	}
	REQUIRE(observer.released == (fault >= 4 ? 1 : 0));
	REQUIRE(observer.calls == (fault == 1 || fault == 2 ? 1 : 2));
}

TEST_CASE("Native SST reclaim retains its original bounded entry separately from Base GC", "[rocks_native_reclaim]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("native-reclaim-api"), 1, {});
	const auto table = Seed(domain);
	domain.Flush();
	NativeReclaimOptions options;
	REQUIRE(options.max_closures == (migration::ReclaimNoopProbeEnabled() ? 1 : 64));
	options.max_closures = 1;
	const auto result = domain.ReclaimNative(options);
	REQUIRE(result.closures_compacted <= 1);
	REQUIRE(result.input_bytes <= options.max_input_bytes);
	REQUIRE(domain.CaptureSnapshot()->Table(table).table_id == table);
	options.max_input_bytes = 0;
	REQUIRE_THROWS(domain.ReclaimNative(options));
	options.max_input_bytes = 128ULL << 20;
	std::stop_source stop;
	stop.request_stop();
	options.stop_token = stop.get_token();
	REQUIRE_THROWS_MATCHES(domain.ReclaimNative(options), std::exception,
	                       ExceptionMatches(ExceptionType::INTERRUPT, Catch::Matchers::Contains("cancelled")));
	options = {};
	options.start_column_family = 1;
	REQUIRE(domain.ReclaimNative(options).column_families_examined == 0);
	options.start_column_family = 2;
	REQUIRE_THROWS(domain.ReclaimNative(options));
	options = {};
	options.max_column_families = 0;
	REQUIRE_THROWS(domain.ReclaimNative(options));
}

TEST_CASE("Real table Native reclaim preserves PK Delta bitmap and old snapshots", "[.][rocks_native_reclaim_cost]") {
	const auto mode = FileSystem::GetEnvVariable("DUCKDB_ROCKS_TUNING_NATIVE_RECLAIM");
	REQUIRE((mode == "smoke" || mode == "default" || mode == "retired_smoke" || mode == "retired_default"));
	const bool retire = StringUtil::StartsWith(mode, "retired_");
	const idx_t rows = mode == "smoke" || mode == "retired_smoke" ? 1024 : 65536;
	constexpr idx_t batch_rows = 2048, rounds = 6;
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	const auto root = TestCreatePath("real-table-native-reclaim");
	NativeDeltaOptions backend;
	backend.native_resources = domain_detail::CreateHostNativeResources(manager);
	auto native = backend.native_resources;
	auto domain = make_uniq<StorageDomain>(fs, manager, root, 1, StorageOptions {}, backend);
	const auto table = Seed(*domain);
	RowGroupId current_group = 1;
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	REQUIRE_FALSE(proof.empty());
	auto output =
	    fs.OpenFile(proof + ".native_reclaim.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	string header = "phase,pass,status,input_bytes,closures,has_more,clean_skipped,duration_ns,sequence\n";
	fs.Write(*output, header.data(), header.size(), 0);
	auto state_output = fs.OpenFile(proof + ".native_reclaim_state.csv",
	                                FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	header = "phase,rows,sequence,sst_files,sst_bytes,wal_bytes,base_files,base_bytes,host_reserved,native_reserved\n";
	fs.Write(*state_output, header.data(), header.size(), 0);
	auto observe = [&](const string &phase, idx_t count) {
		const auto sizes = ObserveStorageFiles(fs, root);
		const auto sst_files = sizes.sst_files, sst_bytes = sizes.sst_bytes, wal_bytes = sizes.wal_bytes;
		const auto base_files = sizes.base_files, base_bytes = sizes.base_bytes;
		REQUIRE(base_files == (retire && current_group != 1 ? 2 : 1));
		const auto metrics = domain->Metrics();
		auto line = phase + "," + std::to_string(count) + "," + std::to_string(metrics.native_sequence) + "," +
		            std::to_string(sst_files) + "," + std::to_string(sst_bytes) + "," + std::to_string(wal_bytes) +
		            "," + std::to_string(base_files) + "," + std::to_string(base_bytes) + "," +
		            std::to_string(manager.GetUsedMemory()) + "," + std::to_string(metrics.native_reserved_bytes) +
		            "\n";
		fs.Write(*state_output, line.data(), line.size(), fs.GetFileSize(*state_output));
		state_output->Sync();
	};
	for (idx_t first = 0; first < rows; first += batch_rows) {
		const auto count = MinValue(batch_rows, rows - first);
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, count);
		{
			auto keys = FlatVector::Writer<int64_t>(input.data[0], count);
			auto values = FlatVector::Writer<int64_t>(input.data[1], count);
			for (idx_t row = first; row < first + count; ++row) {
				keys.WriteValue(int64_t(row));
				if (row % 19 == 0) {
					values.WriteNull();
				} else {
					values.WriteValue(int64_t(row * 10));
				}
			}
		}
		auto transaction = domain->Begin();
		transaction->BeginStatement();
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	FlushBase(*domain, table);
	domain->Flush();
	auto old = domain->CaptureSnapshot();
	const auto original_base = old->BaseFiles(table, 1, 1).at(0);
	observe("seeded", rows);
	for (idx_t round = 1; round <= rounds; ++round) {
		auto view = domain->CaptureSnapshot();
		ScanReadPlan plan;
		plan.batch_rows = batch_rows;
		auto cursor = view->OpenColumnScan(table, 1, plan, {}, true);
		while (auto batch = cursor->Next()) {
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, batch->data.size());
			{
				auto values = FlatVector::Writer<int64_t>(input.data[0], batch->data.size());
				for (auto entry : batch->data.data[0].Values<int64_t>()) {
					const auto key = entry.GetValue();
					if (key % 19 == 0) {
						values.WriteNull();
					} else {
						values.WriteValue(key * 10 + int64_t(round));
					}
				}
			}
			auto transaction = domain->Begin();
			transaction->BeginStatement();
			transaction->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, batch->targets);
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		domain->Flush();
	}
	{
		auto view = domain->CaptureSnapshot();
		ScanReadPlan plan;
		plan.batch_rows = batch_rows;
		auto cursor = view->OpenColumnScan(table, 1, plan, {}, true);
		while (auto batch = cursor->Next()) {
			vector<RowTarget> targets;
			idx_t row = 0;
			for (auto entry : batch->data.data[0].Values<int64_t>()) {
				if (entry.GetValue() % 16 == 0) {
					targets.push_back(batch->targets[row]);
				}
				++row;
			}
			auto transaction = domain->Begin();
			transaction->BeginStatement();
			DataChunk empty;
			transaction->Stage(table, 1, MutationKind::DELETE, empty, {}, targets);
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
	}
	domain->Flush();
	const auto verify = [&](StorageSnapshot &view, bool changed, RowGroupId group = 1) {
		ScanReadPlan plan;
		plan.batch_rows = batch_rows;
		auto cursor = view.OpenColumnScan(table, 1, plan, {}, retire);
		idx_t expected = 0, count = 0;
		while (auto batch = cursor->Next()) {
			auto keys = batch->data.data[0].Values<int64_t>();
			auto values = batch->data.data[1].Values<int64_t>();
			for (idx_t row = 0; row < batch->data.size(); ++row) {
				while (changed && expected % 16 == 0) {
					++expected;
				}
				REQUIRE(expected < rows);
				REQUIRE(keys[row].IsValid());
				REQUIRE(keys[row].GetValue() == int64_t(expected));
				if (retire) {
					const auto &target = batch->targets[row];
					REQUIRE(target.location.row_group_id == group);
					REQUIRE(target.location.ordinal == (group == 1 ? expected : count));
					if (row == 0 || row + 1 == batch->data.size()) {
						const auto indexed = view.Lookup(table, 1, EncodePrimaryKey(int64_t(expected)));
						REQUIRE(indexed);
						REQUIRE(indexed->location == target.location);
					}
				}
				REQUIRE(values[row].IsValid() == (expected % 19 != 0));
				if (values[row].IsValid()) {
					REQUIRE(values[row].GetValue() == int64_t(expected * 10 + (changed ? rounds : 0)));
				}
				++expected;
				++count;
			}
		}
		REQUIRE(count == (changed ? rows - rows / 16 : rows));
		for (idx_t row = 0; row < rows; row += 16) {
			REQUIRE(bool(view.Lookup(table, 1, EncodePrimaryKey(int64_t(row)))) == !changed);
		}
	};
	verify(*old, false);
	verify(*domain->CaptureSnapshot(), true);
	observe("changed", rows - rows / 16);
	unique_ptr<StorageSnapshot> before_rewrite;
	if (retire) {
		before_rewrite = domain->CaptureSnapshot();
		REQUIRE(before_rewrite->Read(table, 1, 1, 0, MinValue(batch_rows, rows), BOTH).metrics.delta_records > 0);
		auto rewrite = domain->Begin();
		rewrite->BeginStatement();
		CompactionOptions compact;
		compact.mode = CompactionMode::kRewriteRows;
		REQUIRE(rewrite->StageCompaction(table, 1, 1, compact).row_rewrites == 1);
		rewrite->FinishStatement();
		REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		rewrite.reset();
		domain->Flush();
		auto current = domain->CaptureSnapshot();
		const auto groups = current->RowGroups(table, 1);
		REQUIRE(groups.size() == 1);
		current_group = groups[0];
		REQUIRE(current_group != 1);
		REQUIRE(current->RowGroup(table, 1, current_group).row_count == rows - rows / 16);
		REQUIRE(current->Read(table, 1, current_group, 0, MinValue(batch_rows, rows - rows / 16), BOTH)
		            .metrics.delta_records == 0);
		verify(*old, false);
		verify(*before_rewrite, true);
		verify(*current, true, current_group);
		REQUIRE(fs.FileExists(fs.JoinPath(root, original_base.relative_locator)));
		observe("rewritten", rows - rows / 16);
	}
	auto errors = fs.OpenFile(proof + ".native_reclaim_errors.txt",
	                          FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	uint32_t total_closures = 0;
	const auto reclaim = [&](const string &phase) {
		NativeReclaimOptions options;
		options.max_closures = 1;
		for (idx_t pass = 0; pass < 64; ++pass) {
			const auto sequence = domain->Metrics().native_sequence;
			const auto begin = std::chrono::steady_clock::now();
			NativeReclaimStats result;
			bool denied = false;
			auto end = begin;
			string message;
			try {
				result = domain->ReclaimNative(options);
				end = std::chrono::steady_clock::now();
			} catch (const OutOfMemoryException &error) {
				end = std::chrono::steady_clock::now();
				REQUIRE_FALSE(domain->NeedsRecovery());
				REQUIRE(domain->Metrics().native_sequence == sequence);
				denied = true;
				message = phase + ",pass=" + std::to_string(pass) + "\n" + error.what() + "\n";
				fs.Write(*errors, message.data(), message.size(), fs.GetFileSize(*errors));
				errors->Sync();
			}
			const auto duration = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
			REQUIRE(result.closures_compacted <= 1);
			REQUIRE(result.input_bytes <= options.max_input_bytes);
			REQUIRE(domain->Metrics().native_sequence == sequence);
			total_closures += result.closures_compacted;
			auto line = phase + "," + std::to_string(pass) + (denied ? ",denied," : ",accepted,") +
			            std::to_string(result.input_bytes) + "," + std::to_string(result.closures_compacted) + "," +
			            (denied ? "" : std::to_string(result.has_more)) + "," +
			            (denied ? "" : std::to_string(result.clean_seed_candidates_skipped)) + "," +
			            std::to_string(duration) + "," + std::to_string(sequence) + "\n";
			fs.Write(*output, line.data(), line.size(), fs.GetFileSize(*output));
			output->Sync();
			if (denied || !result.has_more) {
				return !denied;
			}
			REQUIRE(result.continuation);
			options.continuation = result.continuation;
		}
		FAIL("Native reclaim continuation exceeded its fixed pass budget");
		return false;
	};
	reclaim("held");
	verify(*old, false);
	verify(*domain->CaptureSnapshot(), true, current_group);
	if (retire) {
		verify(*before_rewrite, true);
		REQUIRE(before_rewrite->Read(table, 1, 1, 0, MinValue(batch_rows, rows), BOTH).metrics.delta_records > 0);
		REQUIRE(fs.FileExists(fs.JoinPath(root, original_base.relative_locator)));
	}
	observe("held_after", rows - rows / 16);
	old.reset();
	before_rewrite.reset();
	const auto released_complete = reclaim("released");
	verify(*domain->CaptureSnapshot(), true, current_group);
	observe("released_after", rows - rows / 16);
	REQUIRE(total_closures > 0);
	domain.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	if (retire) {
		using namespace domain_detail;
		StorageOptions audit_options;
		audit_options.read_only = true;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, audit_options, backend);
		auto reads = migration::ForegroundReadOptions();
		const auto range = DeltaGroupRange(1, table, 1, 1);
		rocksdb::Slice lower(range.lower), upper(range.upper);
		reads.iterate_lower_bound = &lower;
		reads.iterate_upper_bound = &upper;
		auto iterator = core->NewIterator(reads);
		iterator->Seek(range.lower);
		REQUIRE_FALSE(iterator->Valid());
		CheckRead(iterator->status());
		REQUIRE_FALSE(core->Get(migration::ForegroundReadOptions(), BitmapKey(1, table, 1, 1)));
		REQUIRE_FALSE(core->Get(migration::ForegroundReadOptions(), BitmapKey(1, table, 1, 1, true)));
		REQUIRE_FALSE(core->Get(migration::ForegroundReadOptions(), RowGroupKey(1, table, 1, 1)));
		REQUIRE(fs.FileExists(fs.JoinPath(root, original_base.relative_locator)));
		auto audit = fs.OpenFile(proof + ".native_reclaim_retirement.csv",
		                         FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto line = "old_group,new_group,old_delta_keys,old_bitmap_key,old_bitmap_debt_key,old_base_exists\n1," +
		            std::to_string(current_group) + ",0,0,0,1\n";
		fs.Write(*audit, line.data(), line.size(), 0);
		audit->Sync();
	}
	domain = make_uniq<StorageDomain>(fs, manager, root, 1, StorageOptions {}, backend);
	verify(*domain->CaptureSnapshot(), true, current_group);
	observe("reopened", rows - rows / 16);
	REQUIRE(released_complete);
}

namespace {
class ReclaimSstFailure final : public rocksdb::FileSystemWrapper {
public:
	ReclaimSstFailure()
	    : FileSystemWrapper(rocksdb::Env::Default()->GetFileSystem()), allowed(release.get_future().share()) {
	}
	const char *Name() const override {
		return "ReclaimSstFailure";
	}
	rocksdb::IOStatus NewWritableFile(const std::string &path, const rocksdb::FileOptions &options,
	                                  std::unique_ptr<rocksdb::FSWritableFile> *file,
	                                  rocksdb::IODebugContext *debug) override {
		if (StringUtil::EndsWith(path, ".sst") && armed.exchange(false)) {
			entered.set_value();
			if (allowed.wait_for(std::chrono::seconds(10)) != std::future_status::ready) {
				return rocksdb::IOStatus::IOError("Controlled SST failure was not released");
			}
			++failures;
			return rocksdb::IOStatus::IOError("Controlled submitted SST output failure");
		}
		return target()->NewWritableFile(path, options, file, debug);
	}
	void Release() {
		if (!released.exchange(true)) {
			release.set_value();
		}
	}
	std::atomic<bool> armed {false}, released {false};
	std::atomic<uint32_t> failures {0};
	std::promise<void> entered, release;
	std::shared_future<void> allowed;
};

class CommitDiskCallback final : public LocalFileSystem {
public:
	optional<DiskSpaceInfo> GetDiskSpace(Context &context, const string &path) override {
		if (on_query && --queries_until_callback == 0) {
			auto callback = std::exchange(on_query, {});
			callback();
		}
		auto result = LocalFileSystem::GetDiskSpace(context, path);
		if (force_pressure && result) {
			result->available_bytes = MinValue<uint64_t>(result->available_bytes, result->capacity_bytes / 20);
		}
		return result;
	}
	std::function<void()> on_query;
	uint32_t queries_until_callback = 1;
	bool force_pressure = false;
};

struct ReclaimObserver final : rocksdb::StackableDB {
	explicit ReclaimObserver(std::unique_ptr<rocksdb::DB> db, domain_detail::DomainCore &owner)
	    : StackableDB(std::move(db)), owner(owner) {
	}
	rocksdb::Status Write(const rocksdb::WriteOptions &options, rocksdb::WriteBatch *batch) override {
		if (before_write) {
			before_write();
		}
		if (fail_write) {
			return rocksdb::Status::IOError("controlled concurrent native write failure");
		}
		return StackableDB::Write(options, batch);
	}
	rocksdb::Status CompactFiles(const rocksdb::CompactionOptions &options, rocksdb::ColumnFamilyHandle *cf,
	                             const std::vector<std::string> &files, int level, int path = -1,
	                             std::vector<std::string> *outputs = nullptr,
	                             rocksdb::CompactionJobInfo *info = nullptr) override {
		++calls;
		charged = owner.read_workspace->workspaceMemoryBytes();
		if (options.bounded_request) {
			capacity = options.bounded_request->metadata_capacity_bytes;
		}
		if (fault == 1) {
			return rocksdb::Status::IOError("before native entry");
		}
		if (fault == 2) {
			throw std::bad_alloc();
		}
		if (fault == 5 || fault == 6) {
			if (options.bounded_request) {
				options.bounded_request->decision = rocksdb::BoundedCompactionDecision::preflight_only;
			}
			if (fault == 6) {
				throw OutOfMemoryException("throwing wrapper after preflight");
			}
			return rocksdb::Status::MemoryLimit("safe preflight denial");
		}
		auto status = StackableDB::CompactFiles(options, cf, files, level, path, outputs, info);
		if (fault == 3) {
			return rocksdb::Status::IOError("after native success");
		}
		if (fault == 4) {
			throw InterruptException("throwing wrapper after native success");
		}
		if (stop_after_closure && status.ok()) {
			stop_after_closure->request_stop();
		}
		if (after_native) {
			after_native();
		}
		return status;
	}
	rocksdb::Status PauseBackgroundWork() override {
		++pauses;
		auto status = StackableDB::PauseBackgroundWork();
		if (fault == 7) {
			return rocksdb::Status::IOError("after pause");
		}
		if (fault == 8) {
			throw std::bad_alloc();
		}
		return status;
	}
	rocksdb::Status ContinueBackgroundWork() override {
		++resumes;
		auto status = StackableDB::ContinueBackgroundWork();
		return fault == 9 ? rocksdb::Status::IOError("after resume") : status;
	}
	domain_detail::DomainCore &owner;
	uint32_t fault = 0, calls = 0, pauses = 0, resumes = 0;
	uint64_t charged = 0, capacity = 0;
	std::stop_source *stop_after_closure = nullptr;
	std::function<void()> after_native;
	std::function<void()> before_write;
	bool fail_write = false;
};

shared_ptr<domain_detail::DomainCore> ReclaimFixture(DuckDB &db, const string &name) {
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, TestCreatePath(name), 1, StorageOptions {},
	                                                       NativeDeltaOptions {});
	REQUIRE(core->db->SetOptions({{"disable_auto_compactions", "true"}}).ok());
	for (uint32_t version = 0; version < 4; ++version) {
		REQUIRE(core->db->Put(rocksdb::WriteOptions {}, "native-reclaim-fixture", std::to_string(version)).ok());
		rocksdb::FlushOptions flush;
		flush.wait = true;
		REQUIRE(core->db->Flush(flush).ok());
	}
	core->db = std::make_unique<ReclaimObserver>(std::move(core->db), *core);
	return core;
}
} // namespace

TEST_CASE("Native reclaim bounds real SST closures and pins snapshot versions", "[rocks_native_reclaim]") {
	DuckDB db(nullptr);
	auto core = ReclaimFixture(db, "native-reclaim-closure");
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	const auto old = core->db->GetSnapshot();
	REQUIRE(core->db->Put(rocksdb::WriteOptions {}, "native-reclaim-fixture", "current").ok());
	rocksdb::FlushOptions flush;
	flush.wait = true;
	REQUIRE(core->db->Flush(flush).ok());
	NativeReclaimOptions options;
	options.max_closures = 1;
	auto result = domain_detail::ReclaimNative(core, options);
	REQUIRE(result.closures_compacted == 1);
	REQUIRE(result.input_bytes > 0);
	REQUIRE(result.input_bytes <= options.max_input_bytes);
	REQUIRE(result.has_more);
	REQUIRE(result.continuation.has_value());
	REQUIRE(result.continuation->initial_max_file_number >= result.continuation->last_seed_file_number);
	REQUIRE(result.continuation->last_seed_file_number > 0);
	REQUIRE(observer.charged > 0);
	if (migration::AtomicReclaimEnabled()) {
		REQUIRE(observer.capacity > 0);
		REQUIRE(observer.pauses == 0);
	} else {
		REQUIRE(observer.pauses == 1);
		REQUIRE(observer.resumes == 1);
	}
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
	rocksdb::ReadOptions reads;
	reads.snapshot = old;
	std::string value;
	REQUIRE(core->db->Get(reads, "native-reclaim-fixture", &value).ok());
	REQUIRE(value == "3");
	REQUIRE(core->db->Get(rocksdb::ReadOptions {}, "native-reclaim-fixture", &value).ok());
	REQUIRE(value == "current");
	core->db->ReleaseSnapshot(old);
	options.continuation = result.continuation;
	for (uint32_t pass = 0; result.has_more && pass < 16; ++pass) {
		result = domain_detail::ReclaimNative(core, options);
		options.continuation = result.continuation;
	}
	REQUIRE_FALSE(result.has_more);
	REQUIRE_FALSE(core->recovery);
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
	options.continuation = NativeReclaimCursor {"wrong-session", 0, 0, 0};
	REQUIRE_THROWS(domain_detail::ReclaimNative(core, options));
	std::string session;
	REQUIRE(core->db->GetDbSessionId(session).ok());
	options.continuation = NativeReclaimCursor {session, 1, 0, 0};
	REQUIRE_THROWS(domain_detail::ReclaimNative(core, options));
	options.continuation = NativeReclaimCursor {session, 0, 1, 2};
	REQUIRE_THROWS(domain_detail::ReclaimNative(core, options));
	REQUIRE_FALSE(core->recovery);
}

TEST_CASE("Native reclaim preflight failures retain writer usability and workspace credit", "[rocks_native_reclaim]") {
	DuckDB db(nullptr);
	auto core = ReclaimFixture(db, "native-reclaim-bounds");
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	NativeReclaimOptions options;
	SECTION("input budget cannot split a closure") {
		options.max_input_bytes = 1;
	}
	SECTION("workspace is admitted before native submission") {
		options.max_workspace_bytes = 1;
	}
	SECTION("cancellation before native submission") {
		std::stop_source stop;
		stop.request_stop();
		options.stop_token = stop.get_token();
	}
	SECTION("ordinary explicitly safe preflight status") {
		if (!migration::AtomicReclaimEnabled()) {
			return;
		}
		observer.fault = 5;
	}
	REQUIRE_THROWS(domain_detail::ReclaimNative(core, options));
	REQUIRE_FALSE(core->recovery);
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
	observer.fault = 0;
	options = {};
	options.max_closures = 1;
	REQUIRE(domain_detail::ReclaimNative(core, options).closures_compacted == 1);
}

TEST_CASE("Native reclaim fences failed or throwing virtual submission and scheduler restoration",
          "[rocks_native_reclaim_fault]") {
	uint32_t fault = 0;
	SECTION("before submission status") {
		fault = 1;
	}
	SECTION("before submission exception") {
		fault = 2;
	}
	SECTION("after submission status") {
		fault = 3;
	}
	SECTION("after submission exception") {
		fault = 4;
	}
	SECTION("exception despite preflight decision") {
		fault = 6;
	}
	SECTION("pause failed after mutation") {
		fault = 7;
	}
	SECTION("pause threw after mutation") {
		fault = 8;
	}
	SECTION("resume failed after restoration") {
		fault = 9;
	}
	const bool atomic = migration::AtomicReclaimEnabled();
	if ((atomic && fault >= 7) || (!atomic && fault == 6)) {
		return;
	}
	DuckDB db(nullptr);
	auto core = ReclaimFixture(db, "native-reclaim-fault-" + std::to_string(fault));
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	observer.fault = fault;
	REQUIRE_THROWS_MATCHES(domain_detail::ReclaimNative(core, {}), std::exception,
	                       ExceptionMatches(ExceptionType::IO, Catch::Matchers::Contains("outcome unknown")));
	REQUIRE(core->recovery);
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
	REQUIRE_THROWS(domain_detail::ReclaimNative(core, {}));
	if (!atomic) {
		REQUIRE(observer.resumes == 1);
	}
	std::string value;
	REQUIRE(core->db->Get(rocksdb::ReadOptions {}, "native-reclaim-fixture", &value).ok());
	REQUIRE(value == "3");
	const auto root = core->root;
	core.reset();
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto reopened =
	    make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	REQUIRE_FALSE(reopened->recovery);
	REQUIRE(reopened->db->Get(rocksdb::ReadOptions {}, "native-reclaim-fixture", &value).ok());
	REQUIRE(value == "3");
}

TEST_CASE("Native reclaim no-op observation neither flushes nor changes logical sequence", "[rocks_native_reclaim]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, TestCreatePath("native-reclaim-noop"), 1,
	                                                       StorageOptions {}, NativeDeltaOptions {});
	core->db = std::make_unique<ReclaimObserver>(std::move(core->db), *core);
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	const auto sequence = core->db->GetLatestSequenceNumber();
	std::vector<rocksdb::LiveFileMetaData> before, after;
	core->db->GetLiveFilesMetaData(&before);
	const auto result = domain_detail::ReclaimNative(core, {});
	core->db->GetLiveFilesMetaData(&after);
	REQUIRE(result.closures_compacted == 0);
	REQUIRE(result.column_families_examined == 1);
	REQUIRE_FALSE(result.has_more);
	REQUIRE(after.size() == before.size());
	REQUIRE(core->db->GetLatestSequenceNumber() == sequence);
	if (migration::ReclaimNoopProbeEnabled()) {
		REQUIRE(observer.calls == 0);
		REQUIRE(observer.pauses == 0);
	}
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
}

TEST_CASE("Concurrent Native reclaim retains failure fencing after a logical write",
          "[rocks_native_reclaim_concurrent]") {
	if (!migration::ConcurrentReclaimEnabled()) {
		return;
	}
	DuckDB db(nullptr);
	auto core = ReclaimFixture(db, "native-reclaim-concurrent");
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	bool wrote = false;
	observer.after_native = [&] {
		std::lock_guard<std::mutex> guard(core->gate);
		rocksdb::WriteBatch batch;
		batch.Put("concurrent-reclaim-write", "committed");
		REQUIRE(core->Write(batch).ok());
		wrote = true;
		throw IOException("wrapper failure after overlapping logical write");
	};
	REQUIRE_THROWS(domain_detail::ReclaimNative(core, {}));
	REQUIRE(wrote);
	REQUIRE(core->recovery);
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
}

TEST_CASE("Concurrent Native maintenance publishes uncertainty without waiting for an in-flight writer",
          "[rocks_native_reclaim_fault_order]") {
	if (!migration::ConcurrentReclaimEnabled()) {
		return;
	}
	bool fail_maintenance = false, fail_write = false, writer_first = false;
	SECTION("both succeed") {
	}
	SECTION("write succeeds after maintenance fails") {
		fail_maintenance = true;
	}
	SECTION("write fails after maintenance succeeds") {
		fail_write = true;
	}
	SECTION("both fail with maintenance returning first") {
		fail_maintenance = fail_write = true;
	}
	SECTION("both fail with writer returning first") {
		fail_maintenance = fail_write = writer_first = true;
	}
	DuckDB db(nullptr);
	auto core = ReclaimFixture(db, "native-reclaim-fault-order-" + std::to_string(fail_maintenance) +
	                                   std::to_string(fail_write) + std::to_string(writer_first));
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	observer.fail_write = fail_write;
	std::promise<void> native_ready, write_ready, release_write, write_finished;
	auto native_entered = native_ready.get_future();
	auto write_entered = write_ready.get_future().share();
	auto write_release = release_write.get_future().share();
	auto write_complete = write_finished.get_future().share();
	observer.after_native = [&] {
		native_ready.set_value();
		if (write_entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
			throw IOException("Controlled native writer did not enter");
		}
		if (writer_first && write_complete.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
			throw IOException("Controlled native writer did not complete");
		}
		if (fail_maintenance) {
			throw IOException("Controlled native maintenance failure while writer is pending");
		}
	};
	observer.before_write = [&] {
		write_ready.set_value();
		if (write_release.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
			throw IOException("Controlled native writer was not released");
		}
	};
	auto maintenance = std::async(std::launch::async, [&]() -> std::exception_ptr {
		try {
			domain_detail::ReclaimNative(core, {});
			return nullptr;
		} catch (...) {
			return std::current_exception();
		}
	});
	REQUIRE(native_entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
	auto writer = std::async(std::launch::async, [&] {
		std::lock_guard<std::mutex> guard(core->gate);
		rocksdb::WriteBatch batch;
		batch.Put("concurrent-reclaim-write", "committed");
		const auto result = core->Write(batch).ok();
		write_finished.set_value();
		return result;
	});
	const auto entered = write_entered.wait_for(std::chrono::seconds(5));
	if (writer_first) {
		release_write.set_value();
	}
	const auto returned = maintenance.wait_for(std::chrono::seconds(1));
	if (!writer_first) {
		release_write.set_value();
	}
	const auto wrote = writer.get();
	const auto failure = maintenance.get();
	REQUIRE(entered == std::future_status::ready);
	REQUIRE(returned == std::future_status::ready);
	REQUIRE(wrote == !fail_write);
	REQUIRE(bool(failure) == fail_maintenance);
	REQUIRE(bool(core->recovery) == (fail_write || fail_maintenance));
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
	if (fail_write || fail_maintenance) {
		REQUIRE_THROWS(domain_detail::ReclaimNative(core, {}));
	}
	observer.before_write = {};
	observer.after_native = {};
	const auto root = core->root;
	core.reset();
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto reopened =
	    make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
	REQUIRE_FALSE(reopened->recovery);
	std::string value;
	const auto status = reopened->db->Get(rocksdb::ReadOptions {}, "concurrent-reclaim-write", &value);
	REQUIRE(status.ok() == !fail_write);
	if (!fail_write) {
		REQUIRE(value == "committed");
	} else {
		REQUIRE(status.IsNotFound());
	}
}

TEST_CASE("Native atomic reclaim returns only completed closures at cancellation boundary", "[rocks_native_reclaim]") {
	if (!migration::AtomicReclaimEnabled()) {
		return;
	}
	DuckDB db(nullptr);
	auto core = ReclaimFixture(db, "native-reclaim-partial");
	auto &observer = static_cast<ReclaimObserver &>(*core->db);
	std::stop_source stop;
	observer.stop_after_closure = &stop;
	NativeReclaimOptions options;
	options.max_closures = 4;
	options.stop_token = stop.get_token();
	const auto result = domain_detail::ReclaimNative(core, options);
	REQUIRE(result.closures_compacted == 1);
	REQUIRE(result.has_more);
	REQUIRE(result.continuation.has_value());
	REQUIRE_FALSE(core->recovery);
	REQUIRE(core->read_workspace->workspaceMemoryBytes() == 0);
}

TEST_CASE("Native reclaim rejects readonly owners and continuation from an earlier DB session",
          "[rocks_native_reclaim]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("native-reclaim-reopen");
	NativeReclaimOptions options;
	{
		auto core =
		    make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		std::string session;
		REQUIRE(core->db->GetDbSessionId(session).ok());
		options.continuation = NativeReclaimCursor {session, 0, 0, 0};
	}
	{
		StorageDomain reopened(fs, manager, root, 1, {});
		REQUIRE_THROWS(reopened.ReclaimNative(options));
		REQUIRE_FALSE(reopened.NeedsRecovery());
	}
	StorageOptions readonly;
	readonly.read_only = true;
	StorageDomain reader(fs, manager, root, 1, readonly);
	REQUIRE_THROWS(reader.ReclaimNative());
	REQUIRE_FALSE(reader.NeedsRecovery());
}

TEST_CASE("A maintenance fault before this batch submits rejects without retaining its pending grant",
          "[rocks_native_reclaim_precommit]") {
	if (!migration::ConcurrentReclaimEnabled() || migration::CleanReclaimEnabled()) {
		return;
	}
	const auto direct_base = GENERATE(false, true);
	const auto publication_pressure = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	CommitDiskCallback disk;
	BoundFileSystem fs(disk, db.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	auto failure_fs = std::make_shared<ReclaimSstFailure>();
	std::shared_ptr<rocksdb::Env> environment = rocksdb::NewCompositeEnv(failure_fs);
	REQUIRE(native->SetEnvironmentBeforeOpen(environment).ok());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.rowgroup_max_bytes = 256ULL << 20;
	const auto root = TestCreatePath("native-reclaim-precommit-" + std::to_string(direct_base) +
	                                 std::to_string(publication_pressure));
	TableId table;
	uint64_t transaction_id;
	vector<BaseFileRef> private_files;
	{
		StorageDomain domain(fs, manager, root, 1, options, backend);
		{
			auto seed = domain.Begin();
			seed->BeginStatement();
			table = seed->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1}});
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 1);
			FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(1);
			FlatVector::Writer<string_t>(input.data[1], 1).WriteValue(string_t("seed"));
			seed->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			seed->FinishStatement();
			REQUIRE(Commit(*seed).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		domain.Flush();
		const auto original = domain.CaptureSnapshot()->BaseFiles(table, 1, 1).at(0);
		auto change = domain.Begin();
		change->BeginStatement();
		{
			const idx_t count = direct_base ? 129 : 1;
			const string value(direct_base ? 1ULL << 20 : 16, 'v');
			for (idx_t first = 0; first < count; first += 3) {
				const auto batch_rows = MinValue<idx_t>(3, count - first);
				DataChunk input;
				input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, batch_rows);
				{
					auto keys = FlatVector::Writer<int64_t>(input.data[0], batch_rows);
					auto values = FlatVector::Writer<string_t>(input.data[1], batch_rows);
					for (idx_t row = 0; row < batch_rows; ++row) {
						keys.WriteValue(int64_t(first + row + 2));
						values.WriteValue(string_t(value));
					}
				}
				change->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			}
		}
		change->FinishStatement();
		{
			StorageSnapshot staged(*change);
			for (auto group : staged.RowGroups(table, 1)) {
				for (const auto &file : staged.BaseFiles(table, 1, group)) {
					if (file.object_id != original.object_id) {
						private_files.push_back(file);
					}
				}
			}
		}
		REQUIRE(private_files.empty() != direct_base);
		transaction_id = change->TransactionId();
		auto prepared = change->PrepareCommit();
		const auto before = domain.Metrics();
		const auto pending_before = native->pending_node_bytes();
		auto entered = failure_fs->entered.get_future();
		failure_fs->armed = true;
		auto physical = std::async(std::launch::async, [&]() -> std::exception_ptr {
			try {
				domain.ReclaimNative();
				return nullptr;
			} catch (...) {
				return std::current_exception();
			}
		});
		struct Release {
			ReclaimSstFailure &fs;
			~Release() {
				fs.Release();
			}
		} release {*failure_fs};
		REQUIRE(entered.wait_for(std::chrono::seconds(5)) == std::future_status::ready);
		std::exception_ptr physical_error;
		bool queried = false;
		disk.queries_until_callback = publication_pressure ? 2 : 1;
		disk.on_query = [&] {
			queried = true;
			disk.force_pressure = publication_pressure;
			failure_fs->Release();
			if (physical.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
				throw IOException("Maintenance fault publication waited for this preflight writer");
			}
			physical_error = physical.get();
		};
		std::optional<CommitOutcome> result;
		std::exception_ptr preflight_error;
		try {
			result = change->Commit(*prepared);
		} catch (...) {
			preflight_error = std::current_exception();
		}
		disk.force_pressure = false;
		const auto after = domain.Metrics();
		CAPTURE(direct_base, publication_pressure, bool(preflight_error), result ? int(result->state) : -1,
		        before.write_attempts, after.write_attempts, native->pending_node_bytes(), pending_before);
		REQUIRE(queried);
		REQUIRE(physical_error);
		REQUIRE(failure_fs->failures == 1);
		REQUIRE(domain.NeedsRecovery());
		REQUIRE(after.write_attempts == before.write_attempts);
		REQUIRE(after.native_sequence == before.native_sequence);
		REQUIRE_FALSE(preflight_error);
		REQUIRE(result->state == CommitState::REJECTED);
		REQUIRE(native->pending_node_bytes() == pending_before);
		change->Rollback();
		prepared.reset();
		change.reset();
	}
	StorageDomain reopened(fs, manager, root, 1, options, backend);
	REQUIRE_FALSE(reopened.NeedsRecovery());
	REQUIRE(reopened.ResolveCommit(transaction_id).state == CommitState::REJECTED);
	REQUIRE(reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).has_value());
	REQUIRE_FALSE(reopened.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).has_value());
	REQUIRE(reopened.CaptureSnapshot()->GetPendingBaseBytes() == 0);
	for (uint32_t pass = 0; pass < 4; ++pass) {
		reopened.Reclaim();
	}
	for (const auto &file : private_files) {
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
	}
	REQUIRE(native->pending_node_bytes() == 0);
}

TEST_CASE("Native SST reclamation preserves the complete storage domain through RG retirement and Base GC",
          "[rocks_native_reclaim_domain]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("native-reclaim-domain");
	StorageOptions options;
	options.rowgroup_max_rows = 3;
	TableId table, other;
	RowLocation relocated;
	BaseFileRef original;
	uint64_t receipt;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		table = Seed(domain, true);
		other = Seed(domain);
		{
			auto insert = domain.Begin();
			insert->BeginStatement();
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}, {3, 30}});
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			DataChunk second;
			Rows(second, manager.GetBufferAllocator(), {{21, 200}});
			insert->Stage(table, 2, MutationKind::INSERT, second, BOTH);
			DataChunk third;
			Rows(third, manager.GetBufferAllocator(), {{1, 300}});
			insert->Stage(other, 1, MutationKind::INSERT, third, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
		}
		FlushBase(domain, table);
		domain.Flush();
		auto old = domain.CaptureSnapshot();
		original = old->BaseFiles(table, 1, 1).at(0);
		const auto first = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		const auto second = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(2)));
		const auto third = *old->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
		const auto update = [&](StorageTransaction &transaction, TableId target_table, TabletId tablet,
		                        const RowTarget &target, int64_t value) {
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
			FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(value);
			transaction.Stage(target_table, tablet, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
		};
		{
			auto change = domain.Begin();
			change->BeginStatement();
			update(*change, table, 1, first, 100);
			const auto tablet_target = *change->Lookup(table, 2, EncodePrimaryKey(int64_t(21)));
			const auto other_target = *change->Lookup(other, 1, EncodePrimaryKey(int64_t(1)));
			update(*change, table, 2, tablet_target, 210);
			update(*change, other, 1, other_target, 310);
			DataChunk empty;
			change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&second, 1});
			DataChunk pending;
			Rows(pending, manager.GetBufferAllocator(), {{4, 40}});
			change->Stage(table, 1, MutationKind::INSERT, pending, BOTH);
			change->FinishStatement();
			receipt = change->TransactionId();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
		}
		domain.Flush();
		auto current = domain.CaptureSnapshot();
		const auto identity = current->GetSourceIdentity();
		const auto sequence = domain.Metrics().native_sequence;
		const auto pending_bytes = current->GetPendingBaseBytes();
		REQUIRE(pending_bytes > 0);
		auto private_transaction = domain.Begin();
		private_transaction->BeginStatement();
		update(*private_transaction, table, 1, first, 999);
		DataChunk empty;
		private_transaction->Stage(table, 1, MutationKind::DELETE, empty, {}, {&third, 1});
		private_transaction->FinishStatement();
		auto private_view = make_uniq<StorageSnapshot>(*private_transaction);
		private_transaction->Rollback();
		private_transaction.reset();
		const auto verify = [&] {
			const auto old_rows = old->Read(table, 1, 1, 0, 3, BOTH);
			REQUIRE(old_rows.data.size() == 3);
			REQUIRE(old_rows.data.GetValue(1, 0).GetValue<int64_t>() == 10);
			REQUIRE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).has_value());
			const auto live_rows = current->Read(table, 1, 1, 0, 3, BOTH);
			REQUIRE(live_rows.data.size() == 2);
			REQUIRE(live_rows.data.GetValue(1, 0).GetValue<int64_t>() == 100);
			REQUIRE(live_rows.data.GetValue(0, 1).GetValue<int64_t>() == 3);
			REQUIRE(live_rows.metrics.delta_records > 0);
			REQUIRE_FALSE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).has_value());
			REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == first.location);
			REQUIRE(current->GetSourceIdentity() == identity);
			REQUIRE(current->GetPendingBaseBytes() == pending_bytes);
			const auto pending_target = *current->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
			REQUIRE(
			    current->Read(table, 1, pending_target.location.row_group_id, pending_target.location.ordinal, 1, BOTH)
			        .data.GetValue(1, 0)
			        .GetValue<int64_t>() == 40);
			const auto private_rows = private_view->Read(table, 1, 1, 0, 3, BOTH);
			REQUIRE(private_rows.data.size() == 1);
			REQUIRE(private_rows.data.GetValue(1, 0).GetValue<int64_t>() == 999);
			for (auto snapshot : {old.get(), current.get(), private_view.get()}) {
				REQUIRE(snapshot->Read(table, 2, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
				        (snapshot == old.get() ? 200 : 210));
				REQUIRE(snapshot->Read(other, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
				        (snapshot == old.get() ? 300 : 310));
			}
			REQUIRE(domain.ResolveCommit(receipt).state == CommitState::COMMITTED);
			REQUIRE(fs.FileExists(fs.JoinPath(root, original.relative_locator)));
			REQUIRE_FALSE(domain.NeedsRecovery());
		};
		uint64_t closures = 0;
		const auto reclaim = [&] {
			NativeReclaimOptions limits;
			limits.max_closures = 1;
			for (uint32_t pass = 0; pass < 64; ++pass) {
				const auto result = domain.ReclaimNative(limits);
				closures += result.closures_compacted;
				verify();
				if (!result.has_more) {
					return;
				}
				limits.continuation = result.continuation;
			}
			FAIL("Native SST reclaim did not finish its bounded horizon");
		};
		auto prepared_transaction = domain.Begin();
		prepared_transaction->BeginStatement();
		prepared_transaction->SetCatalogRecord(9001, "prepared before physical compaction");
		prepared_transaction->FinishStatement();
		auto prepared = prepared_transaction->PrepareCommit();
		reclaim();
		REQUIRE(domain.Metrics().native_sequence == sequence);
		REQUIRE(domain.CaptureSnapshot()->GetSourceIdentity() == identity);
		REQUIRE(prepared_transaction->Commit(*prepared).state == CommitState::COMMITTED);
		prepared.reset();
		prepared_transaction.reset();
		REQUIRE(domain.Reclaim() == 0);
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			CompactionOptions compact;
			compact.mode = CompactionMode::kRewriteRows;
			REQUIRE(rewrite->StageCompaction(table, 1, 1, compact).row_rewrites == 1);
			rewrite->FinishStatement();
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		}
		relocated = domain.CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location;
		REQUIRE(relocated.row_group_id != first.location.row_group_id);
		domain.Flush();
		reclaim();
		REQUIRE(domain.Reclaim() == 0);
		if (!migration::CleanReclaimEnabled()) {
			REQUIRE(closures > 0);
		}
		old.reset();
		current.reset();
		private_view.reset();
		REQUIRE(domain.Reclaim() >= 1);
		REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, original.relative_locator)));
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	auto view = reopened.CaptureSnapshot();
	REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1)))->location == relocated);
	REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))).has_value());
	REQUIRE(view->Read(table, 1, relocated.row_group_id, relocated.ordinal, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == 100);
	const auto pending = *view->Lookup(table, 1, EncodePrimaryKey(int64_t(4)));
	REQUIRE(view->Read(table, 1, pending.location.row_group_id, pending.location.ordinal, 1, BOTH)
	            .data.GetValue(1, 0)
	            .GetValue<int64_t>() == 40);
	REQUIRE(view->Read(table, 2, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 210);
	REQUIRE(view->Read(other, 1, 1, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 310);
	REQUIRE(view->GetPendingBaseBytes() > 0);
	REQUIRE(view->CatalogRecord(9001) == "prepared before physical compaction");
	REQUIRE(reopened.ResolveCommit(receipt).state == CommitState::COMMITTED);
}

TEST_CASE("Base storage policy inherits node defaults and publishes table overrides transactionally",
          "[rocks_base_policy]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("base-policy-inheritance");
	StorageOptions options;
	REQUIRE(options.base_storage.l0_target_bytes == 256ULL << 20);
	REQUIRE(options.base_storage.l0_max_bytes == 512ULL << 20);
	REQUIRE(options.base_storage.l1_target_bytes == 1ULL << 30);
	REQUIRE(options.base_storage.l1_max_bytes == 2ULL << 30);
	REQUIRE(options.base_storage.flush_wait_ms == 30000);
	REQUIRE(options.base_storage.l0_merge_wait_ms == 600000);
	REQUIRE(options.base_storage.l0_merge_min_bytes == 256ULL << 20);
	REQUIRE(options.base_storage.fragmentation_percent == 50);
	REQUIRE(options.base_storage.fragmentation_min_bytes == 64ULL << 20);
	REQUIRE(options.base_storage.max_files == 0);
	options.base_storage.l0_target_bytes = 1ULL << 20;
	options.base_storage.l0_max_bytes = 2ULL << 20;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		StorageTableDefinition definition {
		    {{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, true}}, 1, {1, 2}};
		definition.base_storage.l0_max_bytes = 3ULL << 20;
		table = transaction->CreateTable(definition);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		auto old = domain.CaptureSnapshot();
		const auto original = old->Table(table).definition.base_storage;
		REQUIRE_FALSE(original.l0_target_bytes.has_value());
		REQUIRE(ResolveBaseStoragePolicy(options.base_storage, original).l0_target_bytes == 1ULL << 20);
		REQUIRE(ResolveBaseStoragePolicy(options.base_storage, original).l0_max_bytes == 3ULL << 20);
		const auto head = old->TabletHead(table, 1);
		auto overrides = original;
		overrides.l0_target_bytes = 2ULL << 20;
		{
			auto rollback = domain.Begin();
			rollback->BeginStatement();
			rollback->SetBaseStoragePolicy(table, overrides);
			rollback->FinishStatement();
			REQUIRE(rollback->Table(table).definition.base_storage.l0_target_bytes == 2ULL << 20);
			rollback->Rollback();
		}
		REQUIRE_FALSE(domain.CaptureSnapshot()->Table(table).definition.base_storage.l0_target_bytes.has_value());
		auto first = domain.Begin();
		auto stale = domain.Begin();
		for (auto transaction : {first.get(), stale.get()}) {
			transaction->BeginStatement();
			transaction->SetBaseStoragePolicy(table, overrides);
			transaction->FinishStatement();
		}
		auto prepared = stale->PrepareCommit();
		REQUIRE(Commit(*first).state == CommitState::COMMITTED);
		REQUIRE(stale->Commit(*prepared).state == CommitState::REJECTED);
		REQUIRE_FALSE(old->Table(table).definition.base_storage.l0_target_bytes.has_value());
		const auto current = domain.CaptureSnapshot();
		REQUIRE(current->Table(table).definition.base_storage.l0_target_bytes == 2ULL << 20);
		REQUIRE(current->TabletHead(table, 1).group_max_rows == head.group_max_rows);
		REQUIRE(current->TabletHead(table, 2).group_max_bytes == head.group_max_bytes);
	}
	options.base_storage.l0_target_bytes = 4ULL << 20;
	options.base_storage.l0_max_bytes = 8ULL << 20;
	StorageDomain reopened(fs, manager, root, 1, options);
	const auto overrides = reopened.CaptureSnapshot()->Table(table).definition.base_storage;
	const auto effective = ResolveBaseStoragePolicy(options.base_storage, overrides);
	REQUIRE(effective.l0_target_bytes == 2ULL << 20);
	REQUIRE(effective.l0_max_bytes == 3ULL << 20);
	REQUIRE_FALSE(overrides.l1_max_bytes.has_value());
	auto clear = reopened.Begin();
	clear->BeginStatement();
	clear->SetBaseStoragePolicy(table, {});
	clear->FinishStatement();
	REQUIRE(Commit(*clear).state == CommitState::COMMITTED);
	REQUIRE(
	    ResolveBaseStoragePolicy(options.base_storage, reopened.CaptureSnapshot()->Table(table).definition.base_storage)
	        .l0_target_bytes == 4ULL << 20);
}

TEST_CASE("Base policy changes constrain new outputs while published data remains readable", "[rocks_base_policy]") {
	uint32_t mode = 0;
	SECTION("small INSERT remains durable when the L0 flush hard limit rejects its file") {
	}
	SECTION("new rewrite output uses the L1 hard limit") {
		mode = 1;
	}
	SECTION("new column fold output uses the L1 hard limit") {
		mode = 2;
	}
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	const auto root = TestCreatePath("base-policy-generation-" + std::to_string(mode));
	StorageDomain domain(fs, manager, root, 1, options);
	const auto table = Seed(domain);
	{
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
		insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	const auto original = domain.CaptureSnapshot()->BaseFiles(table, 1, 1)[0];
	REQUIRE(original.file_size > 256);
	if (mode == 2) {
		auto update = domain.Begin();
		const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		update->BeginStatement();
		DataChunk input;
		input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
		FlatVector::Writer<int64_t>(input.data[0], 1).WriteValue(99);
		update->Stage(table, 1, MutationKind::UPDATE, input, VALUE_ONLY, {&target, 1});
		update->FinishStatement();
		REQUIRE(Commit(*update).state == CommitState::COMMITTED);
	}
	{
		auto configure = domain.Begin();
		configure->BeginStatement();
		BaseStorageOverrides overrides;
		overrides.l0_target_bytes = 128;
		overrides.l0_max_bytes = 256;
		if (mode) {
			overrides.l1_target_bytes = 128;
			overrides.l1_max_bytes = 256;
		}
		configure->SetBaseStoragePolicy(table, overrides);
		configure->FinishStatement();
		REQUIRE(Commit(*configure).state == CommitState::COMMITTED);
	}
	const auto before = domain.CaptureSnapshot();
	REQUIRE(before->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == (mode == 2 ? 99 : 10));
	{
		auto rejected = domain.Begin();
		rejected->BeginStatement();
		if (mode) {
			CompactionOptions compact;
			compact.mode = mode == 1 ? CompactionMode::kRewriteRows : CompactionMode::kAutomatic;
			REQUIRE_THROWS(rejected->StageCompaction(table, 1, 1, compact));
		} else {
			DataChunk input;
			Rows(input, manager.GetBufferAllocator(), {{3, 30}});
			rejected->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			rejected->FinishStatement();
			REQUIRE(Commit(*rejected).state == CommitState::COMMITTED);
			rejected = domain.Begin();
			rejected->BeginStatement();
			REQUIRE_THROWS(rejected->StageBaseFlush(table, 1, 2));
		}
		REQUIRE_THROWS(rejected->FinishStatement());
		rejected->Rollback();
	}
	const auto after = domain.CaptureSnapshot();
	REQUIRE(after->BaseFiles(table, 1, 1)[0] == original);
	REQUIRE(after->Read(table, 1, 1, 0, 2, BOTH).data.GetValue(1, 1).GetValue<int64_t>() == 20);
	REQUIRE(bool(after->Lookup(table, 1, EncodePrimaryKey(int64_t(3)))) == (mode == 0));
	if (mode == 0) {
		REQUIRE(after->BaseFiles(table, 1, 2).empty());
		REQUIRE(after->Read(table, 1, 2, 0, 1, BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 30);
	}
	REQUIRE(fs.FileExists(fs.JoinPath(root, original.relative_locator)));
}

TEST_CASE("Base policy records preserve inheritance and reject invalid values and encodings", "[rocks_base_policy]") {
	using namespace domain_detail;
	StorageTableInfo table {1, 1, 1, {{{1, LogicalType::BIGINT, false}}, 1, {1}}};
	table.definition.base_storage.max_files = 0;
	table.definition.base_storage.flush_wait_ms = 1000;
	const auto bytes = EncodeTable(table);
	REQUIRE(bytes.substr(0, 6) == string("YHT1\0\2", 6));
	const auto decoded = DecodeTable(bytes);
	REQUIRE(decoded.definition.base_storage.max_files.has_value());
	REQUIRE(*decoded.definition.base_storage.max_files == 0);
	REQUIRE(decoded.definition.base_storage.flush_wait_ms == 1000);
	REQUIRE_FALSE(decoded.definition.base_storage.l0_max_bytes.has_value());
	for (idx_t size = 0; size < bytes.size(); ++size) {
		REQUIRE_THROWS(DecodeTable(std::string_view(bytes).substr(0, size)));
	}
	REQUIRE_THROWS(DecodeTable(bytes + 'x'));
	auto unknown = bytes;
	unknown[56] = char(0x80);
	REQUIRE_THROWS(DecodeTable(unknown));
	unknown = bytes;
	unknown[5] = 1;
	REQUIRE_THROWS(DecodeTable(unknown));
	for (idx_t variant = 0; variant < 6; ++variant) {
		BaseStorageOverrides invalid;
		if (variant == 0) {
			invalid.l0_max_bytes = 0;
		} else if (variant == 1) {
			invalid.flush_wait_ms = UINT64_MAX;
		} else if (variant == 2) {
			invalid.fragmentation_percent = 101;
		} else if (variant == 3) {
			invalid.l0_target_bytes = 1024;
			invalid.l0_max_bytes = 512;
		} else if (variant == 4) {
			invalid.l1_max_bytes = 1;
		} else {
			invalid.l0_target_bytes = 1ULL << 40;
		}
		REQUIRE_THROWS(ResolveBaseStoragePolicy({}, invalid));
	}
}

static void PrepareKeyedOnlyCatalog(FileSystem &fs, BufferManager &manager, const string &root) {
	{
		StorageDomain empty(fs, manager, root, 1, {});
	}
	auto file = fs.OpenFile(fs.JoinPath(root, "catalog.identity"), FileFlags::FILE_FLAGS_WRITE);
	char version = 25;
	fs.Write(*file, &version, 1, 5);
	file->Sync();
}

TEST_CASE("Position rewrites keep shared files until the last group and reader retire", "[rocks_position_format]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("position-shared");
	StorageOptions options;
	options.rowgroup_max_rows = 1;
	StorageDomain domain(fs, manager, root, 1, options);
	TableId table;
	{
		auto create = domain.Begin();
		create->BeginStatement();
		auto definition = Definition();
		definition.primary_key_column = 0;
		table = create->CreateTable(definition);
		create->FinishStatement();
		REQUIRE(Commit(*create).state == CommitState::COMMITTED);
	}
	for (idx_t i = 0; i < 2; ++i) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		Rows(data, manager.GetBufferAllocator(), {{7, 42}});
		insert->Stage(table, 1, MutationKind::INSERT, data, BOTH);
		insert->FinishStatement();
		REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
	}
	FlushBase(domain, table);
	auto old = domain.CaptureSnapshot();
	const auto groups = old->RowGroups(table, 1);
	REQUIRE(groups.size() == 2);
	const auto shared = old->BaseFiles(table, 1, groups.front()).at(0).relative_locator;
	REQUIRE(old->BaseFiles(table, 1, groups.back()).at(0).relative_locator == shared);
	const auto path = fs.JoinPath(root, shared);
	for (auto group : groups) {
		{
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			REQUIRE(rewrite->StageCompaction(table, 1, group, {CompactionMode::kRewriteRows}).output_rows == 1);
			rewrite->FinishStatement();
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
		}
		domain.Reclaim();
		REQUIRE(fs.FileExists(path));
		REQUIRE(old->Read(table, 1, group, 0, 1, BOTH).data.size() == 1);
		auto current = domain.CaptureSnapshot();
		const auto active = current->RowGroups(table, 1);
		REQUIRE(active.size() == 2);
		REQUIRE(std::find(active.begin(), active.end(), group) == active.end());
		for (auto id : active) {
			auto data = current->Read(table, 1, id, 0, 1, BOTH);
			REQUIRE(data.data.data[0].Values<int64_t>()[0].GetValue() == 7);
		}
	}
	old.reset();
	domain.Reclaim();
	REQUIRE_FALSE(fs.FileExists(path));
}

TEST_CASE("A positional table has a distinct table record and catalog barrier", "[rocks_position_format]") {
	using namespace domain_detail;
	const StorageTableDefinition definition {
	    {{1, LogicalType::VARCHAR, true}, {2, LogicalType::DOUBLE, false}}, 0, {1}};
	SECTION("A zero key is only valid in the positional record") {
		const auto bytes = EncodeTable({1, 1, 1, definition});
		REQUIRE(bytes.substr(0, 6) == string("YHT1\0\3", 6));
		REQUIRE(SameTableDefinition(DecodeTable(bytes).definition, definition));
		auto legacy = bytes;
		legacy[5] = 2;
		REQUIRE_THROWS(DecodeTable(legacy));
		auto keyed = EncodeTable({1, 1, 1, {{{1, LogicalType::BIGINT, false}}, 1, {1}}});
		keyed[5] = 3;
		REQUIRE_THROWS(DecodeTable(keyed));
		REQUIRE_THROWS(DecodeTable(bytes + 'x'));
		for (idx_t length = 0; length < bytes.size(); ++length) {
			REQUIRE_THROWS(DecodeTable(std::string_view(bytes).substr(0, length)));
		}
	}
	SECTION("Only a new catalog format can publish the definition") {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		const auto root = TestCreatePath("position-format");
		{
			const auto legacy_root = TestCreatePath("position-legacy");
			PrepareKeyedOnlyCatalog(fs, manager, legacy_root);
			StorageDomain legacy(fs, manager, legacy_root, 1, {});
			auto transaction = legacy.Begin();
			transaction->BeginStatement();
			REQUIRE_THROWS(transaction->CreateTable(definition));
			transaction->Rollback();
		}
		TableId table;
		{
			StorageDomain domain(fs, manager, root, 1, {});
			auto transaction = domain.Begin();
			transaction->BeginStatement();
			table = transaction->CreateTable(definition);
			transaction->FinishStatement();
			REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		}
		{
			StorageDomain reopened(fs, manager, root, 1, {});
			auto view = reopened.CaptureSnapshot();
			REQUIRE(SameTableDefinition(view->Table(table).definition, definition));
			REQUIRE(view->RowGroups(table, 1).empty());
			DataChunk input;
			input.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR, LogicalType::DOUBLE}, 3);
			{
				auto names = FlatVector::Writer<string_t>(input.data[0], 3);
				auto values = FlatVector::Writer<double>(input.data[1], 3);
				for (idx_t i = 0; i < 3; ++i) {
					names.WriteNull();
					values.WriteValue(42);
				}
			}
			auto insert = reopened.Begin();
			insert->BeginStatement();
			insert->Stage(table, 1, MutationKind::INSERT, input, BOTH);
			insert->FinishStatement();
			REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			REQUIRE(view->RowGroups(table, 1).empty());
			auto current = reopened.CaptureSnapshot();
			ScanReadPlan plan;
			plan.batch_rows = 2;
			auto cursor = current->OpenColumnScan(table, 1, plan, {}, true);
			idx_t rows = 0;
			while (auto batch = cursor->Next()) {
				REQUIRE(batch->TargetCount() == batch->data.size());
				for (idx_t i = 0; i < batch->TargetCount(); ++i) {
					const auto encoded = batch->EncodeTarget(i);
					REQUIRE(encoded.size() == POSITION_TARGET_BYTES);
					REQUIRE(batch->EncodedTargetSize(i) == encoded.size());
					const auto target = DecodeRowTarget(encoded);
					REQUIRE(target.identity.encoded_primary_key.empty());
					REQUIRE(target.position_proof.size() == POSITION_PROOF_BYTES);
					REQUIRE(target.location.ordinal == rows + i);
				}
				for (auto name : batch->data.data[0].Values<string_t>()) {
					REQUIRE_FALSE(name.IsValid());
				}
				for (auto value : batch->data.data[1].Values<double>()) {
					REQUIRE(value.GetValue() == 42);
					++rows;
				}
			}
			REQUIRE(rows == 3);
			DataChunk empty;
			const auto group = current->RowGroups(table, 1).at(0);
			for (uint32_t mode = 0; mode < 4; ++mode) {
				auto change = reopened.Begin();
				change->BeginStatement();
				auto batch = change->Read(table, 1, group, 0, 3, BOTH, true);
				auto target = batch.targets.at(0);
				if (mode == 0) {
					target = current->Read(table, 1, group, 0, 1, BOTH, true).targets.at(0);
				} else if (mode == 1) {
					target.location.ordinal = 1;
				} else if (mode == 2) {
					target.position_proof.clear();
				} else {
					change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1});
					change->FinishStatement();
					change->BeginStatement();
				}
				REQUIRE_THROWS(change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&target, 1}));
				change->Rollback();
			}
			auto remove = reopened.Begin();
			remove->BeginStatement();
			auto targets = remove->Read(table, 1, group, 0, 3, BOTH, true);
			remove->Stage(table, 1, MutationKind::DELETE, empty, {}, {&targets.targets.at(1), 1});
			remove->FinishStatement();
			REQUIRE(Commit(*remove).state == CommitState::COMMITTED);
			REQUIRE(current->Read(table, 1, group, 0, 3, BOTH).data.size() == 3);
			REQUIRE(reopened.CaptureSnapshot()->Read(table, 1, group, 0, 3, BOTH).data.size() == 2);
			FlushBase(reopened, table);
			auto change = reopened.Begin();
			change->BeginStatement();
			auto live = change->Read(table, 1, group, 0, 3, BOTH, true);
			REQUIRE(live.targets.size() == 2);
			DataChunk names;
			names.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 2);
			{
				auto writer = FlatVector::Writer<string_t>(names.data[0], 2);
				writer.WriteValue(string_t("same"));
				writer.WriteValue(string_t("same"));
			}
			const std::array<uint32_t, 1> first_column {1};
			change->Stage(table, 1, MutationKind::UPDATE, names, first_column, live.targets);
			change->FinishStatement();
			REQUIRE(Commit(*change).state == CommitState::COMMITTED);
			auto before = reopened.CaptureSnapshot();
			for (const bool cancel : {true, false}) {
				auto rejected = reopened.Begin();
				rejected->BeginStatement();
				CompactionOptions options;
				options.mode = CompactionMode::kRewriteRows;
				std::stop_source stop;
				if (cancel) {
					stop.request_stop();
					options.stop_token = stop.get_token();
				} else {
					options.max_workspace_bytes = 1;
				}
				REQUIRE_THROWS(rejected->StageCompaction(table, 1, group, options));
				rejected->Rollback();
				REQUIRE(reopened.CaptureSnapshot()->RowGroups(table, 1) == before->RowGroups(table, 1));
			}
			auto stale = reopened.Begin();
			stale->BeginStatement();
			auto doomed = stale->Read(table, 1, group, 0, 3, BOTH, true);
			stale->Stage(table, 1, MutationKind::DELETE, empty, {}, doomed.targets);
			stale->FinishStatement();
			auto pending = stale->PrepareCommit();
			auto rewrite = reopened.Begin();
			rewrite->BeginStatement();
			CompactionOptions compact;
			compact.mode = CompactionMode::kRewriteRows;
			REQUIRE(rewrite->StageCompaction(table, 1, group, compact).row_rewrites == 1);
			rewrite->FinishStatement();
			REQUIRE(Commit(*rewrite).state == CommitState::COMMITTED);
			REQUIRE(stale->Commit(*pending).state == CommitState::REJECTED);
			stale->Rollback();
			auto after = reopened.CaptureSnapshot();
			const auto groups = after->RowGroups(table, 1);
			REQUIRE(groups.size() == 1);
			REQUIRE(groups.front() != group);
			auto rewritten = after->Read(table, 1, groups.front(), 0, 2, BOTH);
			REQUIRE(rewritten.metrics.delta_records == 0);
			REQUIRE(rewritten.data.size() == 2);
			for (auto value : rewritten.data.data[0].Values<string_t>()) {
				REQUIRE(value.GetValue().GetString() == "same");
			}
			auto historical = before->Read(table, 1, group, 0, 3, BOTH);
			REQUIRE(historical.metrics.delta_records > 0);
			REQUIRE(historical.data.size() == 2);
			REQUIRE(current->Read(table, 1, group, 0, 3, BOTH).data.size() == 3);
		}
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, StorageOptions {}, NativeDeltaOptions {});
		const auto range = TableDomainRange(KeyDomain::PRIMARY_KEY, 1, table);
		unique_ptr<rocksdb::Iterator> entries(core->db->NewIterator(rocksdb::ReadOptions {}));
		entries->Seek(range.lower);
		REQUIRE(entries->status().ok());
		REQUIRE((!entries->Valid() || entries->key().ToStringView() >= range.upper));
	}
}

TEST_CASE("Storage rejects the previous catalog format before opening the native database", "[rocks_catalog_format]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	auto previous = EncodeSnapshot({1, 1, 0, 0});
	SECTION("legacy snapshot marker") {
	}
	SECTION("previous rowset catalog marker") {
		previous = string("YHC1\0\2\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous rowgroup catalog marker") {
		previous = string("YHC1\0\3\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous Delta tombstone catalog marker") {
		previous = string("YHC1\0\4\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous bitmap-only tablet policy marker") {
		previous = string("YHC1\0\5\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous directory-free rowgroup marker") {
		previous = string("YHC1\0\6\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous range-relative Delta position marker") {
		previous = string("YHC1\0\7\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous lifecycle and identity carrier marker") {
		previous = string("YHC1\0\10\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous full primary target value marker") {
		previous = string("YHC1\0\11\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous tagged primary key marker") {
		previous = string("YHC1\0\12\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous versioned Delta key marker") {
		previous = string("YHC1\0\13\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous SQL ordered physical schema marker") {
		previous = string("YHC1\0\14\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous incomplete maintenance marker") {
		previous = string("YHC1\0\15\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without required synopsis") {
		previous = string("YHC1\0\16\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous stripped tablet head catalog") {
		previous = string("YHC1\0\17\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without persistent Base references") {
		previous = string("YHC1\0\20\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without table Base policy overrides") {
		previous = string("YHC1\0\21\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without pending Base source kinds") {
		previous = string("YHC1\0\22\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without durable pending commit times") {
		previous = string("YHC1\0\23\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without atomic pending byte counters") {
		previous = string("YHC1\0\24\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without Base file level and publication time") {
		previous = string("YHC1\0\25\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without scoped L0 discovery facts") {
		previous = string("YHC1\0\26\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without durable Base creation ownership") {
		previous = string("YHC1\0\27\0\0\0\0\0\0\0\1", 14);
	}
	SECTION("previous catalog without caller operation receipts") {
		previous = string("YHC1\0\30\0\0\0\0\0\0\0\1", 14);
	}
	const auto root = TestCreatePath("catalog-previous-format-" + std::to_string(previous.size()) + "-" +
	                                 std::to_string(uint8_t(previous[5])));
	fs.CreateDirectory(root);
	fs.CreateDirectory(fs.JoinPath(root, "delta"));
	const auto marker = fs.JoinPath(root, "catalog.identity");
	{
		auto file = fs.OpenFile(marker, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE);
		fs.Write(*file, previous.data(), previous.size(), 0);
		file->Sync();
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	bool empty = true;
	REQUIRE(fs.ListFiles(fs.JoinPath(root, "delta"), [&](const string &, bool) { empty = false; }));
	REQUIRE(empty);
	auto file = fs.OpenFile(marker, FileFlags::FILE_FLAGS_READ);
	REQUIRE(file->GetFileSize() == int64_t(previous.size()));
	string actual(previous.size(), '\0');
	file->Read(actual.data(), actual.size(), 0);
	REQUIRE(actual == previous);
}

TEST_CASE("Storage catalog enumeration remains bounded while point lookup avoids unrelated names",
          "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 2048;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("catalog-name-scale"), 1,
	                     options);
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	const auto schema = transaction->AllocateObjectId();
	transaction->SetCatalogRecord(schema, string("schema"));
	transaction->SetCatalogName(0, "main", schema);
	ObjectId last = 0;
	for (idx_t index = 0; index < 100; ++index) {
		last = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(last, string("entry"));
		transaction->SetCatalogName(schema, Identifier("table_" + std::to_string(index)), last);
	}
	transaction->FinishStatement();
	REQUIRE_THROWS(transaction->CatalogObjects(schema));
	REQUIRE(transaction->CatalogName(schema, "TABLE_99") == last);
	REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE(snapshot->CatalogName(schema, "TABLE_99") == last);
	REQUIRE(snapshot->CatalogObjects(0) == vector<ObjectId> {schema});
	const auto baseline = manager.GetUsedMemory();
	REQUIRE_THROWS(snapshot->CatalogObjects(schema));
	REQUIRE(manager.GetUsedMemory() == baseline);
	REQUIRE(snapshot->CatalogName(schema, "TABLE_99") == last);
}

TEST_CASE("Storage catalog names share record publication snapshots and native identifier semantics",
          "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("catalog-names");
	ObjectId schema, first, second;
	{
		StorageDomain domain(fs, manager, root, 1);
		auto old = domain.CaptureSnapshot();
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		schema = transaction->AllocateObjectId();
		first = transaction->AllocateObjectId();
		second = transaction->CreateTable(Definition());
		REQUIRE(schema != first);
		REQUIRE(first != second);
		transaction->SetCatalogRecord(schema, string("schema original Main"));
		transaction->SetCatalogRecord(first, string("object original Mixed"));
		transaction->SetCatalogRecord(second, string("table record"));
		transaction->SetCatalogName(0, "Main", schema);
		transaction->SetCatalogName(schema, "Mixed", first);
		transaction->SetCatalogName(schema, Identifier(string("\xc3\x84")), second);
		transaction->SetCatalogName(schema, Identifier(string("\xc3\xa4")), first);
		REQUIRE_FALSE(transaction->CatalogName(0, "MAIN").has_value());
		REQUIRE(transaction->CatalogObjects(schema).empty());
		transaction->FinishStatement();
		REQUIRE(transaction->CatalogName(0, "mAiN") == schema);
		REQUIRE(transaction->CatalogName(schema, "mIXED") == first);
		REQUIRE(transaction->CatalogName(schema, Identifier(string("\xc3\x84"))) == second);
		REQUIRE(transaction->CatalogName(schema, Identifier(string("\xc3\xa4"))) == first);
		REQUIRE_FALSE(transaction->CatalogName(second, "Mixed").has_value());
		REQUIRE(transaction->CatalogObjects(schema).size() == 3);
		REQUIRE(old->CatalogObjects(0).empty());
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
		REQUIRE(old->CatalogObjects(0).empty());
		auto before_drop = domain.CaptureSnapshot();
		REQUIRE(before_drop->CatalogName(schema, "MIXED") == first);
		auto dropping = domain.Begin();
		dropping->BeginStatement();
		dropping->SetCatalogName(schema, "Mixed", std::nullopt);
		dropping->SetCatalogName(schema, "Renamed", first);
		dropping->SetCatalogRecord(first, string("renamed payload"));
		dropping->FinishStatement();
		REQUIRE_FALSE(dropping->CatalogName(schema, "Mixed").has_value());
		REQUIRE(dropping->CatalogName(schema, "RENAMED") == first);
		REQUIRE(dropping->CatalogObjects(schema).size() == 3);
		REQUIRE(Commit(*dropping).state == CommitState::COMMITTED);
		REQUIRE(before_drop->CatalogName(schema, "mixed") == first);
		REQUIRE(before_drop->CatalogRecord(first) == string("object original Mixed"));
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto snapshot = reopened.CaptureSnapshot();
	REQUIRE(snapshot->CatalogName(0, "MAIN") == schema);
	REQUIRE_FALSE(snapshot->CatalogName(schema, "Mixed").has_value());
	REQUIRE(snapshot->CatalogName(schema, "renamed") == first);
	REQUIRE(snapshot->CatalogRecord(first) == string("renamed payload"));
	REQUIRE(snapshot->Table(second).table_id == second);
	auto transaction = reopened.Begin();
	transaction->BeginStatement();
	REQUIRE(transaction->AllocateObjectId() > second);
	transaction->Rollback();
}

TEST_CASE("Storage catalog name conflicts and rollback use the existing schema fence", "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("catalog-name-conflict"), 1);
	auto a = domain.Begin();
	auto b = domain.Begin();
	for (auto transaction : {a.get(), b.get()}) {
		transaction->BeginStatement();
		const auto object = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(object, string("same batch"));
		transaction->SetCatalogName(0, "Concurrent", object);
		transaction->FinishStatement();
	}
	auto prepared_b = b->PrepareCommit();
	REQUIRE(Commit(*a).state == CommitState::COMMITTED);
	REQUIRE(b->Commit(*prepared_b).state == CommitState::REJECTED);
	const auto committed = domain.CaptureSnapshot()->CatalogName(0, "concurrent");
	REQUIRE(committed.has_value());
	auto duplicate = domain.Begin();
	duplicate->BeginStatement();
	const auto other = duplicate->AllocateObjectId();
	duplicate->SetCatalogRecord(other, string("not committed"));
	REQUIRE_THROWS(duplicate->SetCatalogName(0, "CONCURRENT", other));
	REQUIRE_THROWS(duplicate->FinishStatement());
	duplicate->Rollback();
	REQUIRE(domain.CaptureSnapshot()->CatalogName(0, "concurrent") == committed);
	REQUIRE_FALSE(domain.CaptureSnapshot()->CatalogRecord(other).has_value());
	auto rollback = domain.Begin();
	rollback->BeginStatement();
	rollback->SetCatalogName(0, "Concurrent", std::nullopt);
	rollback->FinishStatement();
	REQUIRE(rollback->CatalogObjects(0).empty());
	rollback->Rollback();
	REQUIRE(domain.CaptureSnapshot()->CatalogName(0, "concurrent") == committed);
}

TEST_CASE("Storage catalog name limits reject invalid identities and unreadable keys", "[rocks_catalog_names]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 2048;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("catalog-name-limits"), 1,
	                     options);
	for (const auto &name : {string(), string(2100, 'a'), string("bad\0name", 8)}) {
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		const auto object = transaction->AllocateObjectId();
		transaction->SetCatalogRecord(object, string("unpublished"));
		REQUIRE_THROWS(transaction->SetCatalogName(0, Identifier(name), object));
		REQUIRE_THROWS(transaction->FinishStatement());
		transaction->Rollback();
		REQUIRE_FALSE(domain.CaptureSnapshot()->CatalogRecord(object).has_value());
	}
	auto invalid = domain.Begin();
	invalid->BeginStatement();
	REQUIRE_THROWS(invalid->SetCatalogName(0, "missing", ObjectId(1)));
	invalid->Rollback();
	REQUIRE(domain.CaptureSnapshot()->CatalogObjects(0).empty());
}

TEST_CASE("Storage rejects a Base manifest that would exceed the decoded snapshot metadata budget",
          "[rocks_transaction][rocks_metadata_scale]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metadata-manifest"), 1,
	                     options);
	const auto table = Seed(domain);
	auto transaction = domain.Begin();
	for (int64_t key = 1; key <= 8; ++key) {
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{key, key * 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
	}
	REQUIRE_THROWS(transaction->PrepareCommit());
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->RowGroups(table, 1).empty());
}

TEST_CASE("Storage rejects schemas whose decoded metadata cannot fit before publishing them",
          "[rocks_transaction][rocks_metadata_scale]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metadata-wide"), 1, options);
	auto definition = Definition();
	for (uint32_t id = 3; id < 259; ++id) {
		definition.columns.push_back({id, LogicalType::BIGINT, true});
	}
	auto transaction = domain.Begin();
	transaction->BeginStatement();
	REQUIRE_THROWS(transaction->CreateTable(definition));
	REQUIRE_THROWS(transaction->FinishStatement());
	transaction->Rollback();
	REQUIRE(domain.CaptureSnapshot()->Tables().empty());
}

TEST_CASE("Storage snapshot metadata budget applies to accessed objects instead of the entire catalog",
          "[rocks_snapshot][rocks_metadata_scale]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_metadata_bytes = 8192;
	StorageDomain domain(fs, manager, TestCreatePath("metadata-scale"), 1, options);
	vector<TableId> tables;
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		for (idx_t index = 0; index < 16; ++index) {
			tables.push_back(transaction->CreateTable(Definition(true)));
		}
		DataChunk row;
		Rows(row, manager.GetBufferAllocator(), {{1, 10}});
		transaction->Stage(tables.back(), 2, MutationKind::INSERT, row, BOTH);
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	auto old = domain.CaptureSnapshot();
	REQUIRE(old->Tables() == tables);
	// Neither enumeration nor snapshot capture must fill an all-table metadata cache.
	REQUIRE(old->RowGroup(tables.back(), 2).row_count == 1);
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->DropTable(tables.front());
		transaction->FinishStatement();
		REQUIRE(Commit(*transaction).state == CommitState::COMMITTED);
	}
	// Load this table only after DROP: the same native snapshot must still supply it.
	REQUIRE(old->Table(tables.front()).table_id == tables.front());
	REQUIRE(old->TabletHead(tables.front(), 1).next_group_id == 1);
	REQUIRE(old->RowGroups(tables.front(), 1).empty());
	REQUIRE_THROWS(domain.CaptureSnapshot()->Table(tables.front()));
}

TEST_CASE("Storage domain captures catalog row_groups and receipt from one durable snapshot and reopens",
          "[rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("domain-metadata");
	TableId table;
	CommitOutcome outcome;
	{
		StorageDomain domain(fs, manager, root, 1);
		auto old = domain.CaptureSnapshot();
		REQUIRE(old->Descriptor().commit_version == 0);
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		table = transaction->CreateTable(Definition(true));
		transaction->SetCatalogRecord(table, string("native catalog descriptor"));
		REQUIRE_THROWS(transaction->Table(table));
		transaction->FinishStatement();
		REQUIRE(transaction->Table(table).table_id == table);
		REQUIRE(transaction->CatalogRecord(table) == string("native catalog descriptor"));
		REQUIRE(old->Tables().empty());
		outcome = Commit(*transaction);
		REQUIRE(outcome.state == CommitState::COMMITTED);
		auto snapshot = domain.CaptureSnapshot();
		REQUIRE(snapshot->Tables() == vector<TableId> {table});
		REQUIRE(snapshot->Table(table).definition.tablets.size() == 2);
		REQUIRE(snapshot->RowGroups(table, 2).empty());
		REQUIRE(snapshot->CatalogRecord(table) == string("native catalog descriptor"));
		REQUIRE(snapshot->Descriptor().commit_version == outcome.commit_version);
		REQUIRE(old->Tables().empty());
	}
	StorageDomain reopened(fs, manager, root, 1);
	auto snapshot = reopened.CaptureSnapshot();
	REQUIRE(snapshot->Table(table).table_id == table);
	REQUIRE(snapshot->CatalogRecord(table) == string("native catalog descriptor"));
	REQUIRE(reopened.ResolveCommit(outcome.transaction_id).commit_version == outcome.commit_version);
}

TEST_CASE("Storage ID reservations survive rollback and reopen while read-only completion performs no write",
          "[rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("domain-ids");
	StorageOptions options;
	options.id_reservation_size = 4;
	uint64_t first;
	{
		StorageDomain domain(fs, manager, root, 1, options);
		const auto sequence = domain.Metrics().native_sequence;
		{
			auto read = domain.Begin();
			read->FinishRead();
		}
		REQUIRE(domain.Metrics().native_sequence == sequence);
		auto write = domain.Begin();
		first = write->TransactionId();
		REQUIRE(first > 0);
		write->Rollback();
	}
	StorageDomain reopened(fs, manager, root, 1, options);
	auto transaction = reopened.Begin();
	REQUIRE(transaction->TransactionId() > first);
	transaction->Rollback();
	REQUIRE(reopened.ResolveCommit(first).state == CommitState::REJECTED);
}

TEST_CASE("Storage metadata rollback catalog isolation and stale prepared commits preserve atomic visibility",
          "[rocks_metadata][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain first(fs, manager, TestCreatePath("metadata-first"), 1);
	StorageDomain second(fs, manager, TestCreatePath("metadata-second"), 2);
	const auto table = Seed(first);
	REQUIRE(second.CaptureSnapshot()->Tables().empty());
	auto abandoned = first.Begin();
	abandoned->BeginStatement();
	abandoned->DropTable(table);
	abandoned->SetCatalogRecord(table, string("abandoned"));
	abandoned->FinishStatement();
	REQUIRE_THROWS(abandoned->Table(table));
	abandoned->Rollback();
	REQUIRE(first.CaptureSnapshot()->Table(table).table_id == table);
	REQUIRE_FALSE(first.CaptureSnapshot()->CatalogRecord(table).has_value());
	auto a = first.Begin();
	auto b = first.Begin();
	for (auto transaction : {a.get(), b.get()}) {
		transaction->BeginStatement();
		transaction->SetCatalogRecord(table, string("committed"));
		transaction->FinishStatement();
	}
	auto prepared = b->PrepareCommit();
	const auto winner = Commit(*a);
	REQUIRE(winner.state == CommitState::COMMITTED);
	REQUIRE(b->Commit(*prepared).state == CommitState::REJECTED);
	REQUIRE(first.CaptureSnapshot()->Descriptor().commit_version == winner.commit_version);
	REQUIRE(second.CaptureSnapshot()->Descriptor().commit_version == 0);
	REQUIRE(second.ResolveCommit(winner.transaction_id).state != CommitState::COMMITTED);
}

TEST_CASE("Storage snapshot lease keeps the native owner alive after the domain handle is destroyed",
          "[rocks_metadata][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto baseline = manager.GetUsedMemory();
	const auto root = TestCreatePath("metadata-lease");
	unique_ptr<StorageSnapshot> snapshot;
	TableId table;
	{
		StorageDomain domain(fs, manager, root, 1);
		table = Seed(domain);
		snapshot = domain.CaptureSnapshot();
	}
	REQUIRE(snapshot->Table(table).table_id == table);
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	snapshot.reset();
	REQUIRE(manager.GetUsedMemory() == baseline);
	StorageDomain reopened(fs, manager, root, 1);
	REQUIRE(reopened.CaptureSnapshot()->Table(table).table_id == table);
}

TEST_CASE("Storage domain refuses unknown directories and wrong identities without touching their files",
          "[rocks_metadata][rocks_snapshot]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("metadata-unknown");
	fs.CreateDirectory(root);
	const auto foreign = fs.JoinPath(root, "foreign-data");
	string bytes("unrecognized persistent data");
	{
		auto file = fs.OpenFile(foreign, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE |
		                                     FileFlags::FILE_FLAGS_EXCLUSIVE_CREATE);
		fs.Write(*file, bytes.data(), bytes.size(), 0);
		file->Sync();
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, root, 1));
	REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, "catalog.identity")));
	REQUIRE_FALSE(fs.DirectoryExists(fs.JoinPath(root, "delta")));
	{
		auto file = fs.OpenFile(foreign, FileFlags::FILE_FLAGS_READ);
		string actual(bytes.size(), '\0');
		file->Read(actual.data(), actual.size(), 0);
		REQUIRE(actual == bytes);
	}
	const auto known = TestCreatePath("metadata-known");
	{
		StorageDomain domain(fs, manager, known, 1);
		Seed(domain);
	}
	REQUIRE_THROWS(StorageDomain(fs, manager, known, 2));
	StorageDomain reopened(fs, manager, known, 1);
	REQUIRE(reopened.CaptureSnapshot()->Tables().size() == 1);
}

TEST_CASE("Storage metadata budget failures invalidate the entire write set and release reservations",
          "[rocks_metadata][rocks_transaction]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageOptions options;
	options.max_transaction_bytes = 1024;
	StorageDomain domain(fs, manager, TestCreatePath("metadata-budget"), 1, options);
	const auto baseline = manager.GetUsedMemory();
	{
		auto transaction = domain.Begin();
		transaction->BeginStatement();
		transaction->SetCatalogRecord(1, string("first"));
		REQUIRE_THROWS(transaction->SetCatalogRecord(2, string(1024, 'x')));
		REQUIRE_THROWS(transaction->FinishStatement());
		REQUIRE_THROWS(transaction->PrepareCommit());
		transaction->Rollback();
	}
	REQUIRE(manager.GetUsedMemory() == baseline);
	auto snapshot = domain.CaptureSnapshot();
	REQUIRE_FALSE(snapshot->CatalogRecord(1).has_value());
	REQUIRE_FALSE(snapshot->CatalogRecord(2).has_value());
	REQUIRE(snapshot->Descriptor().commit_version == 0);
}

TEST_CASE("Concurrent rowgroup appends fence old preparations", "[rocks_metadata][rocks_transaction]") {
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager, TestCreatePath("metadata-group-append"), 1);
	const auto table = Seed(domain);
	const auto schema = domain.CaptureSnapshot()->Descriptor().schema_version;
	auto old = domain.Begin();
	auto fresh = domain.Begin();
	int64_t key = 1;
	for (auto transaction : {old.get(), fresh.get()}) {
		transaction->BeginStatement();
		DataChunk input;
		Rows(input, manager.GetBufferAllocator(), {{key++, 10}});
		transaction->Stage(table, 1, MutationKind::INSERT, input, BOTH);
		transaction->FinishStatement();
	}
	auto prepared = old->PrepareCommit();
	REQUIRE(Commit(*fresh).state == CommitState::COMMITTED);
	REQUIRE(domain.CaptureSnapshot()->Descriptor().schema_version == schema);
	REQUIRE(old->Commit(*prepared).state == CommitState::REJECTED);
	REQUIRE(domain.CaptureSnapshot()->RowGroup(table, 1).row_count == 1);
}

TEST_CASE("Shared snapshots do not accumulate every visited rowgroup in the metadata budget",
          "[rocks_metadata_cache]") {
	for (const bool published : {false, true}) {
		DuckDB db(nullptr);
		auto &fs = FileSystem::GetFileSystem(*db.instance);
		auto &manager = BufferManager::GetBufferManager(*db.instance);
		const auto root = TestCreatePath(published ? "snapshot-rg-cache-base" : "snapshot-rg-cache-pending");
		TableId table;
		{
			StorageOptions options;
			options.rowgroup_max_rows = 1;
			StorageDomain domain(fs, manager, root, 1, options);
			table = Seed(domain);
			for (int64_t id = 1; id <= 32; ++id) {
				auto insert = domain.Begin();
				insert->BeginStatement();
				DataChunk row;
				Rows(row, manager.GetBufferAllocator(), {{id, id * 10}});
				insert->Stage(table, 1, MutationKind::INSERT, row, BOTH);
				insert->FinishStatement();
				REQUIRE(Commit(*insert).state == CommitState::COMMITTED);
			}
			if (published) {
				FlushBase(domain, table);
			}
		}
		StorageOptions limits;
		limits.max_metadata_bytes = 8192;
		{
			StorageDomain domain(fs, manager, root, 1, limits);
			auto view = domain.CaptureSnapshot();
			auto retained = view->Read(table, 1, 1, 0, 1, BOTH, true);
			for (int64_t id = 1; id <= 32; ++id) {
				INFO("published=" << published << " id=" << id);
				auto batch = view->Read(table, 1, RowGroupId(id), 0, 1, BOTH, true);
				REQUIRE(batch.data.GetValue(0, 0).GetValue<int64_t>() == id);
				REQUIRE(batch.data.GetValue(1, 0).GetValue<int64_t>() == id * 10);
				REQUIRE(batch.targets[0].location.row_group_id == uint64_t(id));
				const auto target = view->Lookup(table, 1, EncodePrimaryKey(id));
				REQUIRE(target);
				REQUIRE(target->location == batch.targets[0].location);
			}
			{
				auto update = domain.Begin();
				const auto target = *update->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
				update->BeginStatement();
				DataChunk value;
				value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT});
				FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(999);
				update->Stage(table, 1, MutationKind::UPDATE, value, VALUE_ONLY, {&target, 1});
				update->FinishStatement();
				REQUIRE(Commit(*update).state == CommitState::COMMITTED);
			}
			REQUIRE(view->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() == 10);
			REQUIRE(
			    domain.CaptureSnapshot()->Read(table, 1, 1, 0, 1, VALUE_ONLY).data.GetValue(0, 0).GetValue<int64_t>() ==
			    999);
			view.reset();
			REQUIRE(retained.data.GetValue(1, 0).GetValue<int64_t>() == 10);
			REQUIRE(retained.targets[0].location.row_group_id == 1);
		}
		using namespace domain_detail;
		auto core = make_shared_ptr<DomainCore>(fs, manager, root, 1, limits, NativeDeltaOptions {});
		const auto key = ManifestKey(1, table, 1, 32);
		auto entries = DecodeManifest(core->GetRequired(rocksdb::ReadOptions {}, key));
		entries[0].commit_version = UINT64_MAX;
		REQUIRE(core->db->Put(rocksdb::WriteOptions {}, key, EncodeManifest(entries)).ok());
		SnapshotCore snapshot(core);
		snapshot.Table(table);
		const auto table_bytes = snapshot.metadata.used;
		for (RowGroupId id = 1; id < 32; ++id) {
			REQUIRE(snapshot.RowGroup(table, 1, id).row_count == 1);
		}
		const auto cached = snapshot.row_group_charges.size();
		REQUIRE(cached > 0);
		const RowGroupCoordinate corrupt {table, 1, 32};
		auto check_cache = [&](idx_t reserved) {
			idx_t expected = table_bytes + reserved;
			for (const auto &entry : snapshot.row_group_charges) {
				expected += entry.second;
			}
			REQUIRE(snapshot.metadata.used == expected);
			REQUIRE(snapshot.row_group_charges.count(corrupt) == 0);
			REQUIRE(snapshot.row_groups.count(corrupt) == 0);
			REQUIRE(snapshot.bases.count(corrupt) == 0);
		};
		const auto invalid_order =
		    ExceptionMatches(ExceptionType::INVALID_INPUT, Catch::Matchers::Contains("Invalid Base manifest order"));
		const auto occupied = snapshot.metadata.bytes - snapshot.metadata.used;
		snapshot.metadata.Take(occupied);
		REQUIRE_THROWS_MATCHES(snapshot.RowGroup(table, 1, 32), std::exception, invalid_order);
		REQUIRE(snapshot.row_group_charges.size() < cached);
		check_cache(occupied);
		snapshot.metadata.used -= occupied;
		REQUIRE_THROWS_MATCHES(snapshot.Bases(corrupt), std::exception, invalid_order);
		check_cache(0);
		REQUIRE(snapshot.RowGroup(table, 1, 1).row_count == 1);
	}
}

TEST_CASE("Caller operation receipts deduplicate complete Native transactions before execution",
          "[rocks_operation_receipt]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	const auto root = TestCreatePath("whole-transaction-operation");
	OperationRequest request {string("binary\0operation", 16), {}};
	request.request_digest[0] = 17;
	CommitOutcome committed;
	TableId first = 0, second = 0;
	uint32_t executions = 0;
	{
		StorageDomain domain(fs, manager, root, 1);
		REQUIRE_FALSE(domain.FindReceipt(request.operation_id));
		committed = domain.ExecuteOperation(request, [&](StorageTransaction &transaction) {
			++executions;
			transaction.BeginStatement();
			first = transaction.CreateTable(Definition());
			second = transaction.CreateTable(Definition());
			transaction.FinishStatement();
			for (auto table : {first, second}) {
				transaction.BeginStatement();
				DataChunk input;
				Rows(input, manager.GetBufferAllocator(), {{1, 10}, {2, 20}});
				transaction.Stage(table, 1, MutationKind::INSERT, input, BOTH);
				transaction.FinishStatement();
			}
		});
		REQUIRE(committed.state == CommitState::COMMITTED);
		REQUIRE(executions == 1);
		const auto receipt = domain.FindReceipt(request.operation_id);
		REQUIRE(receipt);
		REQUIRE(receipt->request_digest == request.request_digest);
		REQUIRE(receipt->sync_requested);
		REQUIRE(receipt->outcome.transaction_id == committed.transaction_id);
		REQUIRE(receipt->outcome.commit_version == committed.commit_version);
		const auto attempts = domain.Metrics().write_attempts;
		const auto replay = domain.ExecuteOperation(request, [&](StorageTransaction &) { ++executions; });
		REQUIRE(replay.state == CommitState::COMMITTED);
		REQUIRE(replay.transaction_id == committed.transaction_id);
		REQUIRE(replay.commit_version == committed.commit_version);
		REQUIRE(executions == 1);
		REQUIRE(domain.Metrics().write_attempts == attempts + 1);
		REQUIRE(domain.CaptureSnapshot()->Descriptor().commit_version == committed.commit_version);
		auto conflict = request;
		++conflict.request_digest[1];
		REQUIRE_THROWS_MATCHES(
		    domain.ExecuteOperation(conflict, [&](StorageTransaction &) { ++executions; }), std::exception,
		    ExceptionMatches(ExceptionType::TRANSACTION, Catch::Matchers::Contains("different request")));
		REQUIRE(executions == 1);
		REQUIRE(domain.Metrics().write_attempts == attempts + 1);
		for (const auto &id : {string(), string(257, 'x')}) {
			auto invalid = request;
			invalid.operation_id = id;
			REQUIRE_THROWS(domain.ExecuteOperation(invalid, [&](StorageTransaction &) { ++executions; }));
			REQUIRE_THROWS(domain.FindReceipt(id));
		}
		REQUIRE(executions == 1);
		auto abandoned = request;
		abandoned.operation_id = string(256, 'a');
		REQUIRE_THROWS(domain.ExecuteOperation(abandoned, [&](StorageTransaction &transaction) {
			transaction.BeginStatement();
			transaction.CreateTable(Definition());
			throw InvalidInputException("abort operation");
		}));
		REQUIRE_FALSE(domain.FindReceipt(abandoned.operation_id));
		REQUIRE(domain.CaptureSnapshot()->Tables().size() == 2);
		REQUIRE(domain
		            .ExecuteOperation(abandoned,
		                              [&](StorageTransaction &transaction) {
			                              transaction.BeginStatement();
			                              transaction.SetCatalogRecord(first, string("maximum length operation ID"));
			                              transaction.FinishStatement();
		                              })
		            .state == CommitState::COMMITTED);
		StorageDomain other(fs, manager, TestCreatePath("operation-other-catalog"), 2);
		REQUIRE_FALSE(other.FindReceipt(request.operation_id));
	}
	StorageDomain reopened(fs, manager, root, 1);
	const auto replay = reopened.ExecuteOperation(request, [&](StorageTransaction &) { ++executions; });
	REQUIRE(replay.transaction_id == committed.transaction_id);
	REQUIRE(replay.commit_version == committed.commit_version);
	REQUIRE(executions == 1);
	for (auto table : {first, second}) {
		auto view = reopened.CaptureSnapshot();
		REQUIRE(view->RowGroup(table, 1).row_count == 2);
		REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(2))));
	}
}

TEST_CASE("Concurrent caller operation requests publish one receipt before stale schema rejection",
          "[rocks_operation_race]") {
	const bool conflict = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath(conflict ? "operation-conflict-race" : "operation-replay-race"),
	                     1);
	OperationRequest request {"concurrent-operation", {}};
	std::promise<void> ready, release;
	auto released = release.get_future().share();
	auto contender = std::async(std::launch::async, [&] {
		auto other = request;
		if (conflict) {
			other.request_digest[0] = 1;
		}
		return domain.ExecuteOperation(other, [&](StorageTransaction &transaction) {
			transaction.BeginStatement();
			transaction.CreateTable(Definition());
			transaction.FinishStatement();
			ready.set_value();
			REQUIRE(released.wait_for(std::chrono::seconds(10)) == std::future_status::ready);
		});
	});
	const auto waiting = ready.get_future().wait_for(std::chrono::seconds(10));
	if (waiting != std::future_status::ready) {
		release.set_value();
	}
	REQUIRE(waiting == std::future_status::ready);
	const auto winner = domain.ExecuteOperation(request, [&](StorageTransaction &transaction) {
		transaction.BeginStatement();
		transaction.CreateTable(Definition());
		transaction.FinishStatement();
	});
	release.set_value();
	REQUIRE(winner.state == CommitState::COMMITTED);
	if (conflict) {
		REQUIRE_THROWS_MATCHES(
		    contender.get(), std::exception,
		    ExceptionMatches(ExceptionType::TRANSACTION, Catch::Matchers::Contains("different request")));
	} else {
		const auto loser = contender.get();
		REQUIRE(loser.state == CommitState::COMMITTED);
		REQUIRE(loser.transaction_id == winner.transaction_id);
		REQUIRE(loser.commit_version == winner.commit_version);
	}
	REQUIRE(domain.CaptureSnapshot()->Tables().size() == 1);
	REQUIRE(domain.CaptureSnapshot()->Descriptor().commit_version == winner.commit_version);
}

TEST_CASE("A no-op caller request durably consumes its ID without repeating its callback", "[rocks_operation_noop]") {
	DuckDB db(nullptr);
	auto &fs = FileSystem::GetFileSystem(*db.instance);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(fs, manager, TestCreatePath("operation-noop"), 1);
	OperationRequest request {"no-matching-rows", {}};
	uint32_t calls = 0;
	const auto outcome = domain.ExecuteOperation(request, [&](StorageTransaction &transaction) {
		++calls;
		transaction.BeginStatement();
		transaction.FinishStatement();
	});
	REQUIRE(outcome.state == CommitState::COMMITTED);
	REQUIRE(domain.FindReceipt(request.operation_id)->outcome.transaction_id == outcome.transaction_id);
	REQUIRE(domain.CaptureSnapshot()->Tables().empty());
	const auto retry = domain.ExecuteOperation(request, [&](StorageTransaction &) { ++calls; });
	REQUIRE(retry.transaction_id == outcome.transaction_id);
	REQUIRE(calls == 1);
}

TEST_CASE("A private rewrite cannot reserve a tablet group or replace a foreground append", "[rocks_rewrite_head]") {
	const bool active = GENERATE(false, true);
	DuckDB db(nullptr);
	auto &manager = BufferManager::GetBufferManager(*db.instance);
	StorageDomain domain(FileSystem::GetFileSystem(*db.instance), manager,
	                     TestCreatePath(active ? "rewrite-active" : "rewrite-next"), 1);
	const auto table = Seed(domain);
	auto append = [&](int64_t key) {
		auto writer = domain.Begin();
		writer->BeginStatement();
		DataChunk batch;
		Rows(batch, manager.GetBufferAllocator(), {{key, key * 10}});
		writer->Stage(table, 1, MutationKind::INSERT, batch, BOTH);
		writer->FinishStatement();
		REQUIRE(Commit(*writer).state == CommitState::COMMITTED);
	};
	append(1);
	FlushBase(domain, table);
	if (active) {
		append(2);
	}
	auto old = domain.CaptureSnapshot();
	const auto start = old->TabletHead(table, 1);
	REQUIRE(bool(start.active_group_id) == active);
	auto rewrite = domain.Begin();
	rewrite->BeginStatement();
	REQUIRE(rewrite->StageCompaction(table, 1, 1, {CompactionMode::kRewriteRows}).output_rows == 1);
	rewrite->FinishStatement();
	{
		StorageSnapshot staged(*rewrite);
		const auto moved = staged.Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
		REQUIRE(moved);
		REQUIRE(moved->location.row_group_id == start.next_group_id);
	}
	append(3);
	const auto after = domain.CaptureSnapshot()->TabletHead(table, 1);
	REQUIRE(after.next_group_id == start.next_group_id + (active ? 0 : 1));
	REQUIRE(after.active_group_id == (active ? start.active_group_id : start.next_group_id));
	REQUIRE(after.next_row_id == start.next_row_id + 1);
	REQUIRE(Commit(*rewrite).state == CommitState::REJECTED);
	rewrite->Rollback();
	rewrite.reset();
	auto current = domain.CaptureSnapshot();
	REQUIRE_FALSE(old->Lookup(table, 1, EncodePrimaryKey(int64_t(3))));
	const auto source = current->Lookup(table, 1, EncodePrimaryKey(int64_t(1)));
	const auto added = current->Lookup(table, 1, EncodePrimaryKey(int64_t(3)));
	REQUIRE(source);
	REQUIRE(added);
	REQUIRE(source->location.row_group_id == 1);
	REQUIRE(added->location.row_group_id == after.active_group_id);
	REQUIRE(added->location.ordinal == (active ? 1 : 0));
	REQUIRE(current->RowGroups(table, 1).size() == 2);
}
