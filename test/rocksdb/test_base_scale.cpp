#include "storage_test_helpers.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "../../extension/rocksdb/storage/base_maintenance.hpp"
#include "../../extension/rocksdb/storage/host_native_resources.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/common/string_util.hpp"
#include <thread>

#include <chrono>
#include <map>
#include <set>

using namespace duckdb;
using namespace duckdb::rocks_storage;

namespace {
string ScaleValue(uint64_t key) {
	static constexpr char digits[] = "0123456789abcdef";
	string value(1024, '0');
	uint64_t state = (key + 1) * 0xd6e8feb86659fd93ULL;
	for (idx_t offset = 0; offset < value.size(); offset += 16) {
		state += 0x9e3779b97f4a7c15ULL;
		auto mixed = state;
		mixed = (mixed ^ (mixed >> 30)) * 0xbf58476d1ce4e5b9ULL;
		mixed = (mixed ^ (mixed >> 27)) * 0x94d049bb133111ebULL;
		mixed ^= mixed >> 31;
		for (idx_t index = 0; index < 16; ++index) {
			value[offset + index] = digits[(mixed >> (index * 4)) & 15];
		}
	}
	return value;
}
struct ScaleFiles {
	uint64_t bytes = 0, live_bytes = 0;
	idx_t files = 0, retired = 0;
	std::set<string> paths;
};
ScaleFiles InspectScaleFiles(StorageSnapshot &view, FileSystem &fs, const string &root) {
	ScaleFiles result;
	auto cursor = view.OpenBaseFileScan();
	while (const auto file = cursor->Next()) {
		const auto path = fs.JoinPath(root, file->reference.relative_locator);
		auto handle = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		REQUIRE(handle->GetFileSize() == int64_t(file->reference.file_size));
		result.paths.insert(path);
		result.bytes += file->reference.file_size;
		++result.files;
		if (file->references) {
			result.live_bytes += file->reference.file_size;
		} else {
			++result.retired;
		}
	}
	return result;
}
void VerifyScaleRows(StorageSnapshot &view, TableId table, idx_t rows, bool rewritten) {
	idx_t seen = 0;
	vector<uint8_t> present(rows, 0);
	for (const auto group : view.RowGroups(table, 1)) {
		const auto info = view.RowGroup(table, 1, group);
		for (idx_t first = 0; first < info.row_count; first += 2048) {
			auto batch =
			    view.Read(table, 1, group, first, MinValue<idx_t>(2048, info.row_count - first), test_support::BOTH);
			auto keys = batch.data.data[0].Values<int64_t>();
			auto values = batch.data.data[1].Values<string_t>();
			for (auto entry : keys) {
				REQUIRE(entry.IsValid());
				const auto key = entry.GetValue();
				const auto index = entry.GetIndex();
				if (key < 0 || uint64_t(key) >= rows || key == 1 || present[key] || !values[index].IsValid()) {
					throw InvalidInputException("Scale scan lost stable identity at group %llu, key %lld", group, key);
				}
				const auto expected = key == 0 ? string("updated-base-scale") : ScaleValue(uint64_t(key));
				if (values[index].GetValue().GetString() != expected) {
					throw InvalidInputException("Scale scan payload mismatch at group %llu, key %lld", group, key);
				}
				present[key] = 1;
				++seen;
			}
		}
	}
	REQUIRE(seen == rows - 1);
	for (idx_t key = 0; key < rows; ++key) {
		REQUIRE(bool(present[key]) == (key != 1));
	}
	const auto target = view.Lookup(table, 1, EncodePrimaryKey(int64_t(0))).value();
	auto first = view.Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, test_support::BOTH);
	REQUIRE((first.metrics.delta_records == 0) == rewritten);
	REQUIRE_FALSE(view.Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
}
} // namespace

TEST_CASE("GiB Base packing retains long snapshots and rewrites only one shared RG", "[.][rocks_base_scale]") {
	constexpr idx_t rows = 1536 * 1024;
	constexpr idx_t commit_rows = 8192;
	const auto started = std::chrono::steady_clock::now();
	const auto deadline = started + std::chrono::minutes(8);
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &fs = FileSystem::GetFileSystem(*host.instance);
	auto authority = std::make_shared<domain_detail::HostNativeAdmission>(manager);
	auto created = migration::NativeResources::Create(authority);
	REQUIRE(created.ok());
	auto native = std::move(created.value());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base.compress_pages = false;
	const auto root = TestCreatePath("base-gib-scale");
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	TableId table;
	{
		auto create = domain->Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1}});
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	}
	const auto proof = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	idx_t sampled_memory = manager.GetUsedMemory(), rejected = 0, native_refusals = 0;
	auto report = [&](const char *phase, idx_t completed, const ScaleFiles &files) {
		if (proof.empty()) {
			return;
		}
		auto output = fs.OpenFile(proof, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
		auto text = string("phase,rows,base_files,retired_files,base_bytes,live_base_bytes,pending_bytes,host_"
		                   "sample_peak,native_host_peak,rejected,native_refusals,elapsed_ms\n") +
		            phase + "," + std::to_string(completed) + "," + std::to_string(files.files) + "," +
		            std::to_string(files.retired) + "," + std::to_string(files.bytes) + "," +
		            std::to_string(files.live_bytes) + "," + std::to_string(native ? native->pending_node_bytes() : 0) +
		            "," + std::to_string(sampled_memory) + "," + std::to_string(authority->peakWorkspaceMemoryBytes()) +
		            "," + std::to_string(rejected) + "," + std::to_string(native_refusals) + "," +
		            std::to_string(elapsed) + "\n";
		fs.Write(*output, text.data(), text.size(), 0);
		output->Sync();
	};
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	auto registration = runtime->Register(domain);
	unique_ptr<StorageSnapshot> pending_snapshot;
	for (idx_t batch = 0; batch < rows; batch += commit_rows) {
		bool committed = false;
		for (idx_t attempt = 0; attempt < 64 && !committed; ++attempt) {
			REQUIRE(std::chrono::steady_clock::now() < deadline);
			auto insert = domain->Begin();
			try {
				insert->BeginStatement();
				for (idx_t first = batch; first < batch + commit_rows; first += 2048) {
					DataChunk input;
					input.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, 2048);
					{
						auto keys = FlatVector::Writer<int64_t>(input.data[0], 2048);
						auto values = FlatVector::Writer<string_t>(input.data[1], 2048);
						for (idx_t row = first; row < first + 2048; ++row) {
							keys.WriteValue(int64_t(row));
							const auto value = ScaleValue(row);
							values.WriteValue(string_t(value));
						}
					}
					insert->Stage(table, 1, MutationKind::INSERT, input, test_support::BOTH);
				}
				insert->FinishStatement();
				auto prepared = insert->PrepareCommit();
				sampled_memory = MaxValue(sampled_memory, manager.GetUsedMemory());
				const auto outcome = insert->Commit(*prepared, {}, [&] {
					if (std::chrono::steady_clock::now() >= deadline) {
						throw InterruptException("Scale ingest deadline");
					}
				});
				REQUIRE(outcome.state != CommitState::UNKNOWN);
				committed = outcome.state == CommitState::COMMITTED;
				if (!committed) {
					++rejected;
					insert->Rollback();
				}
			} catch (const TransactionException &error) {
				if (domain->NeedsRecovery() ||
				    !StringUtil::Contains(error.what(), "Rocks native resource backpressure")) {
					throw;
				}
				++native_refusals;
				insert->Rollback();
				std::this_thread::sleep_for(std::chrono::milliseconds(10));
			}
		}
		REQUIRE(committed);
		if (!pending_snapshot) {
			pending_snapshot = domain->CaptureSnapshot();
		}
		if ((batch / commit_rows) % 16 == 0) {
			report("ingest", batch + commit_rows, {});
		}
	}
	registration.reset();
	runtime.reset();
	test_support::FlushBase(*domain, table);
	REQUIRE(native->pending_node_bytes() == 0);
	auto original = domain->CaptureSnapshot();
	const auto groups = original->RowGroups(table, 1);
	REQUIRE(groups.size() > 1);
	const auto first_group_rows = original->RowGroup(table, 1, groups.front()).row_count;
	const auto pinned_input = InspectScaleFiles(*original, fs, root);
	REQUIRE(pinned_input.live_bytes > 1ULL << 30);
	report("landed", rows, pinned_input);
	{
		auto change = domain->Begin();
		change->BeginStatement();
		const auto updated = original->Lookup(table, 1, EncodePrimaryKey(int64_t(0))).value();
		const auto removed = original->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1);
		FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t("updated-base-scale"));
		change->Stage(table, 1, MutationKind::UPDATE, value, test_support::VALUE_ONLY, {&updated, 1});
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	{
		auto move = domain->Begin();
		move->BeginStatement();
		CompactionOptions limits;
		limits.max_groups = uint32_t(groups.size());
		move->StageBaseRelocation(table, 1, groups, limits);
		move->FinishStatement();
		REQUIRE(test_support::Commit(*move).state == CommitState::COMMITTED);
	}
	auto relocated = domain->CaptureSnapshot();
	REQUIRE(relocated->RowGroups(table, 1) == groups);
	std::map<ObjectId, idx_t> shared;
	uint64_t largest = 0;
	for (const auto group : groups) {
		const auto files = relocated->BaseFiles(table, 1, group);
		REQUIRE(files.size() == 1);
		REQUIRE(files[0].file_size <= 2ULL << 30);
		largest = MaxValue<uint64_t>(largest, files[0].file_size);
		++shared[files[0].object_id];
	}
	REQUIRE(largest >= 1ULL << 30);
	const auto large = relocated->BaseFiles(table, 1, groups.front()).at(0);
	REQUIRE(shared[large.object_id] > 1);
	VerifyScaleRows(*relocated, table, rows, false);
	report("relocated", rows, InspectScaleFiles(*relocated, fs, root));
	{
		auto rewrite = domain->Begin();
		rewrite->BeginStatement();
		const auto stats =
		    rewrite->StageCompaction(table, 1, groups.front(), CompactionOptions {CompactionMode::kRewriteRows});
		REQUIRE(stats.input_rows == first_group_rows);
		REQUIRE(stats.output_rows == first_group_rows - 1);
		rewrite->FinishStatement();
		REQUIRE(test_support::Commit(*rewrite).state == CommitState::COMMITTED);
	}
	auto current = domain->CaptureSnapshot();
	REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(0)))->location.row_group_id != groups.front());
	REQUIRE(current->GetBaseFileState(large, 1)->references > 0);
	REQUIRE(fs.FileExists(fs.JoinPath(root, large.relative_locator)));
	VerifyScaleRows(*current, table, rows, true);
	REQUIRE(pending_snapshot->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<string>() ==
	        ScaleValue(0));
	REQUIRE(original->Read(table, 1, groups.front(), 0, 2, test_support::BOTH).data.size() == 2);
	const auto pinned = InspectScaleFiles(*current, fs, root);
	REQUIRE(pinned.retired > 0);
	for (idx_t step = 0; step < pinned.files * 2 + 8; ++step) {
		domain->Reclaim(1);
	}
	REQUIRE(InspectScaleFiles(*current, fs, root).bytes == pinned.bytes);
	pending_snapshot.reset();
	original.reset();
	relocated.reset();
	for (idx_t step = 0; step < pinned.files * 4 + 16; ++step) {
		domain->Reclaim(1);
	}
	auto reclaimed_view = domain->CaptureSnapshot();
	const auto reclaimed = InspectScaleFiles(*reclaimed_view, fs, root);
	REQUIRE(reclaimed.retired == 0);
	REQUIRE(reclaimed.bytes == reclaimed.live_bytes);
	REQUIRE(reclaimed.bytes < pinned.bytes);
	idx_t physical_files = 0;
	uint64_t physical_bytes = 0;
	const auto base_directory = fs.JoinPath(root, "base");
	REQUIRE(fs.ListFiles(base_directory, [&](const string &name, bool directory) {
		REQUIRE_FALSE(directory);
		const auto path = fs.JoinPath(base_directory, name);
		REQUIRE(reclaimed.paths.count(path));
		auto file = fs.OpenFile(path, FileFlags::FILE_FLAGS_READ);
		++physical_files;
		physical_bytes += uint64_t(file->GetFileSize());
	}));
	REQUIRE(physical_files == reclaimed.files);
	REQUIRE(physical_bytes == reclaimed.bytes);
	report("reclaimed", rows, reclaimed);
	current.reset();
	reclaimed_view.reset();
	domain.reset();
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	auto reopened = domain->CaptureSnapshot();
	VerifyScaleRows(*reopened, table, rows, true);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	report("reopened", rows, InspectScaleFiles(*reopened, fs, root));
	reopened.reset();
	domain.reset();
	REQUIRE(native->stats().active_merges == 0);
	backend.native_resources.reset();
	native.reset();
	REQUIRE(authority->workspaceMemoryBytes() == 0);
	report("closed", rows, reclaimed);
}
