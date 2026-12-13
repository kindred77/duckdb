#include "storage_test_helpers.hpp"
#include "bound_file_system.hpp"
#include "duckdb/rocksdb/native_delta_options.hpp"
#include "../../extension/rocksdb/storage/base_maintenance.hpp"
#include "../../extension/rocksdb/storage/host_native_resources.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/common/local_file_system.hpp"
#include "../../extension/rocksdb/storage/storage_domain_internal.hpp"
#include "duckdb/common/string_util.hpp"
#include <thread>
#include <atomic>
#include <exception>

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
	const bool automatic_l1 = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_AUTO_L1") == "1";
	uint64_t l1_source_bytes = 0, l1_largest_output = 0;
	idx_t l1_source_files = 0, l1_output_files = 0;
	idx_t sampled_memory = manager.GetUsedMemory(), rejected = 0, native_refusals = 0;
	auto report = [&](const char *phase, idx_t completed, const ScaleFiles &files) {
		if (proof.empty()) {
			return;
		}
		auto output = fs.OpenFile(proof, FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		const auto elapsed =
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
		auto text = string("phase,rows,base_files,retired_files,base_bytes,live_base_bytes,pending_bytes,host_"
		                   "sample_peak,native_host_peak,rejected,native_refusals,elapsed_ms");
		if (automatic_l1) {
			text += ",l1_source_files,l1_source_bytes,l1_output_files,l1_largest_output";
		}
		text += "\n" + string(phase) + "," + std::to_string(completed) + "," + std::to_string(files.files) + "," +
		        std::to_string(files.retired) + "," + std::to_string(files.bytes) + "," +
		        std::to_string(files.live_bytes) + "," + std::to_string(native ? native->pending_node_bytes() : 0) +
		        "," + std::to_string(sampled_memory) + "," + std::to_string(authority->peakWorkspaceMemoryBytes()) +
		        "," + std::to_string(rejected) + "," + std::to_string(native_refusals) + "," + std::to_string(elapsed);
		if (automatic_l1) {
			text += "," + std::to_string(l1_source_files) + "," + std::to_string(l1_source_bytes) + "," +
			        std::to_string(l1_output_files) + "," + std::to_string(l1_largest_output);
		}
		text += "\n";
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
	if (automatic_l1) {
		REQUIRE(options.base_storage.l1_target_bytes == 1ULL << 30);
		REQUIRE(options.base_storage.l1_max_bytes == 2ULL << 30);
		REQUIRE(groups.size() >= 2);
		const auto middle = groups.size() / 2;
		std::set<ObjectId> sources;
		vector<BaseFileRef> source_files;
		uint64_t source_bytes = 0;
		for (idx_t part = 0; part < 2; ++part) {
			auto move = domain->Begin();
			move->BeginStatement();
			const auto first = part ? middle : 0;
			const auto count = part ? groups.size() - middle : middle;
			CompactionOptions limits;
			limits.max_groups = uint32_t(count);
			move->StageBaseRelocation(table, 1, std::span<const RowGroupId>(groups.data() + first, count), limits);
			move->FinishStatement();
			REQUIRE(test_support::Commit(*move).state == CommitState::COMMITTED);
			const auto file = domain->CaptureSnapshot()->BaseFiles(table, 1, groups[first]).at(0);
			REQUIRE(file.file_size < options.base_storage.l1_target_bytes);
			REQUIRE(sources.insert(file.object_id).second);
			source_files.push_back(file);
			source_bytes += file.file_size;
		}
		REQUIRE(source_bytes >= options.base_storage.l1_target_bytes);
		l1_source_files = sources.size();
		l1_source_bytes = source_bytes;
		{
			auto view = domain->CaptureSnapshot();
			for (auto group : groups) {
				const auto files = view->BaseFiles(table, 1, group);
				REQUIRE(files.size() == 1);
				REQUIRE(sources.count(files[0].object_id) == 1);
				const auto state = view->GetBaseFileState(files[0], 1);
				REQUIRE(state.has_value());
				REQUIRE(state->level == BaseFileLevel::L1);
				const auto fragmentation = view->GetBaseFileFragmentation(files[0], 1);
				REQUIRE(fragmentation.dead_bytes == 0);
			}
		}
		report("l1_pair_ready", rows, InspectScaleFiles(*domain->CaptureSnapshot(), fs, root));
		runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
		registration = runtime->Register(domain);
		bool merged = false;
		const auto merge_deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
		while (std::chrono::steady_clock::now() < merge_deadline && std::chrono::steady_clock::now() < deadline) {
			auto view = domain->CaptureSnapshot();
			std::map<ObjectId, uint64_t> live;
			for (auto group : groups) {
				const auto files = view->BaseFiles(table, 1, group);
				REQUIRE(files.size() == 1);
				live.emplace(files[0].object_id, files[0].file_size);
			}
			bool source_live = false;
			uint64_t largest = 0;
			for (const auto &file : live) {
				source_live = source_live || sources.count(file.first);
				largest = MaxValue<uint64_t>(largest, file.second);
				REQUIRE(file.second <= options.base_storage.l1_max_bytes);
			}
			if (!source_live && largest >= options.base_storage.l1_target_bytes) {
				l1_output_files = live.size();
				l1_largest_output = largest;
				merged = true;
				break;
			}
			REQUIRE_FALSE(domain->NeedsRecovery());
			std::this_thread::sleep_for(std::chrono::milliseconds(50));
		}
		registration.reset();
		runtime.reset();
		REQUIRE(merged);
		{
			auto view = domain->CaptureSnapshot();
			for (const auto &file : source_files) {
				const auto state = view->GetBaseFileState(file, 1);
				if (state) {
					REQUIRE(state->references == 0);
				} else {
					REQUIRE_FALSE(fs.FileExists(fs.JoinPath(root, file.relative_locator)));
				}
			}
			const std::array<uint32_t, 1> primary_only {1};
			idx_t expected = 0;
			for (auto group : groups) {
				const auto info = view->RowGroup(table, 1, group);
				REQUIRE(domain_detail::EncodeRowGroup(info) ==
				        domain_detail::EncodeRowGroup(original->RowGroup(table, 1, group)));
				for (idx_t first = 0; first < info.row_count; first += 2048) {
					auto data =
					    view->Read(table, 1, group, first, MinValue<idx_t>(2048, info.row_count - first), primary_only);
					for (auto key : data.data.data[0].Values<int64_t>()) {
						REQUIRE(key.IsValid());
						REQUIRE(key.GetValue() == int64_t(expected++));
					}
				}
			}
			REQUIRE(expected == rows);
		}
		report("l1_auto_merged", rows, InspectScaleFiles(*domain->CaptureSnapshot(), fs, root));
	}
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
	if (!automatic_l1) {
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

namespace {
class LayoutWorkFileSystem final : public LocalFileSystem {
public:
	void Read(FileHandle &handle, void *buffer, int64_t bytes, idx_t offset) override {
		LocalFileSystem::Read(handle, buffer, bytes, offset);
		if (StringUtil::Replace(handle.GetPath(), "\\", "/").find("/base/") != string::npos) {
			read_bytes += uint64_t(bytes);
			++reads;
		}
	}
	void Write(FileHandle &handle, void *buffer, int64_t bytes, idx_t offset) override {
		LocalFileSystem::Write(handle, buffer, bytes, offset);
		if (StringUtil::Replace(handle.GetPath(), "\\", "/").find("/base/") != string::npos) {
			write_bytes += uint64_t(bytes);
			++writes;
		}
	}
	uint64_t read_bytes = 0, write_bytes = 0, reads = 0, writes = 0;
};
string LayoutValue(idx_t key) {
	auto value = std::to_string(key);
	value.resize(64, 'x');
	return value;
}
struct LayoutRecords {
	uint64_t count = 0, bytes = 0;
};
LayoutRecords InspectLayoutRecords(FileSystem &fs, BufferManager &manager, const string &root,
                                   const StorageOptions &options, const NativeDeltaOptions &backend) {
	auto core = make_shared_ptr<domain_detail::DomainCore>(fs, manager, root, 1, options, backend);
	LayoutRecords result;
	auto cursor = core->NewIterator(rocksdb::ReadOptions {});
	for (cursor->SeekToFirst(); cursor->Valid(); cursor->Next()) {
		++result.count;
		result.bytes += cursor->key().size() + cursor->value().size();
	}
	REQUIRE(cursor->status().ok());
	return result;
}
ScanReadMetrics ScanLayoutRows(StorageSnapshot &view, TableId table, idx_t rows, bool updated, bool deleted = false) {
	uint64_t seen = 0, sum = 0;
	vector<uint8_t> present(rows, 0);
	ScanReadPlan plan;
	plan.output_columns = {1, 2};
	plan.batch_rows = 2048;
	plan.collect_metrics = true;
	auto cursor = view.OpenColumnScan(table, 1, plan);
	while (auto batch = cursor->Next()) {
		auto keys = batch->data.data[0].Values<int64_t>();
		auto values = batch->data.data[1].Values<string_t>();
		for (auto entry : keys) {
			const auto key = entry.GetValue();
			const auto index = entry.GetIndex();
			if (key < 0 || uint64_t(key) >= rows || (deleted && key == 1) || present[key] || !values[index].IsValid() ||
			    values[index].GetValue().GetString() !=
			        (updated && key == 0 ? string("layout-updated") : LayoutValue(idx_t(key)))) {
				throw InvalidInputException("Layout comparison row mismatch at key %lld", key);
			}
			present[key] = 1;
			++seen;
			sum += uint64_t(key);
		}
	}
	REQUIRE(seen == rows - idx_t(deleted));
	REQUIRE(sum == uint64_t(rows) * (rows - 1) / 2 - uint64_t(deleted));
	REQUIRE(cursor->metrics());
	REQUIRE(cursor->metrics()->returned_rows == seen);
	return *cursor->metrics();
}
} // namespace

TEST_CASE("Base layout comparison measures packing fold rewrite and partial-file retention",
          "[.][rocks_base_layout_comparison]") {
	const bool packed = GENERATE(false, true);
	CAPTURE(packed);
	constexpr idx_t rows = 4 * 524288, commit_rows = 8192;
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	auto &host_fs = FileSystem::GetFileSystem(*host.instance);
	LayoutWorkFileSystem local;
	BoundFileSystem fs(local, host.instance->GetContext());
	auto authority = std::make_shared<domain_detail::HostNativeAdmission>(manager);
	auto created = migration::NativeResources::Create(authority);
	REQUIRE(created.ok());
	auto native = std::move(created.value());
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base.compress_pages = false;
	const auto root = TestCreatePath("base-layout-comparison-" + std::to_string(packed));
	auto domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	TableId table;
	{
		auto create = domain->Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::VARCHAR, false}}, 1, {1}});
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	}
	REQUIRE(local.write_bytes == 0);
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	unique_ptr<FileHandle> proof;
	if (!proof_path.empty()) {
		proof = host_fs.OpenFile(proof_path + ".comparison.csv",
		                         packed ? FileFlags::FILE_FLAGS_WRITE
		                                : FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
	}
	auto report = [&](const string &phase, const ScaleFiles &files, const ScanReadMetrics &work = {},
	                  LayoutRecords records = {}) {
		if (!proof) {
			return;
		}
		if (!proof->GetFileSize()) {
			auto header =
			    string("packed,phase,files,retired,bytes,live_bytes,base_reads,base_read_bytes,base_writes,"
			           "base_write_bytes,payload_read_bytes,pages_decoded,delta_pages_decoded,delta_encoded_read_bytes,"
			           "rocks_records,rocks_encoded_bytes,host_used,native_host_peak,native_write_peak\n");
			host_fs.Write(*proof, header.data(), header.size(), 0);
		}
		auto text = std::to_string(packed) + "," + phase;
		for (auto value : {uint64_t(files.files), uint64_t(files.retired), files.bytes, files.live_bytes, local.reads,
		                   local.read_bytes, local.writes, local.write_bytes, work.base_bytes, work.base_pages_decoded,
		                   work.delta_pages_decoded, work.delta_bytes, records.count, records.bytes,
		                   uint64_t(manager.GetUsedMemory()), authority->peakWorkspaceMemoryBytes(),
		                   native->stats().write_headroom_peak_bytes}) {
			text += "," + std::to_string(value);
		}
		text += "\n";
		host_fs.Write(*proof, text.data(), text.size(), idx_t(proof->GetFileSize()));
		proof->Sync();
	};
	for (idx_t first = 0; first < rows; first += commit_rows) {
		auto insert = domain->Begin();
		insert->BeginStatement();
		DataChunk data;
		data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::VARCHAR}, commit_rows);
		{
			auto keys = FlatVector::Writer<int64_t>(data.data[0], commit_rows);
			auto values = FlatVector::Writer<string_t>(data.data[1], commit_rows);
			for (idx_t index = first; index < first + commit_rows; ++index) {
				keys.WriteValue(int64_t(index));
				values.WriteValue(string_t(LayoutValue(index)));
			}
		}
		insert->Stage(table, 1, MutationKind::INSERT, data, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
	}
	const auto groups = domain->CaptureSnapshot()->RowGroups(table, 1);
	REQUIRE(groups.size() == 4);
	if (packed) {
		test_support::FlushBase(*domain, table);
	} else {
		for (auto group : groups) {
			test_support::FlushBase(*domain, table, 1, group);
		}
	}
	REQUIRE(domain->CaptureSnapshot()->GetPendingBaseBytes() == 0);
	domain.reset();
	const auto records = InspectLayoutRecords(fs, manager, root, options, backend);
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	auto original = domain->CaptureSnapshot();
	const auto initial = InspectScaleFiles(*original, fs, root);
	REQUIRE(initial.files == (packed ? 1 : 4));
	REQUIRE(initial.retired == 0);
	REQUIRE(local.writes > 0);
	REQUIRE(local.write_bytes == initial.bytes);
	const auto source = original->BaseFiles(table, 1, groups.front()).at(0);
	report("landed", initial, {}, records);
	for (uint8_t pass = 0; pass < 3; ++pass) {
		const auto work = ScanLayoutRows(*original, table, rows, false);
		report(pass == 0 ? "warm" : pass == 1 ? "scan1" : "scan2", initial, work);
	}
	{
		auto change = domain->Begin();
		change->BeginStatement();
		const auto updated = original->Lookup(table, 1, EncodePrimaryKey(int64_t(0))).value();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::VARCHAR}, 1);
		FlatVector::Writer<string_t>(value.data[0], 1).WriteValue(string_t("layout-updated"));
		change->Stage(table, 1, MutationKind::UPDATE, value, test_support::VALUE_ONLY, {&updated, 1});
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	{
		auto view = domain->CaptureSnapshot();
		report("mutated", InspectScaleFiles(*view, fs, root), ScanLayoutRows(*view, table, rows, true));
	}
	{
		auto fold = domain->Begin();
		fold->BeginStatement();
		const auto result = fold->StageCompaction(table, 1, groups.front());
		REQUIRE(result.column_folds == 1);
		fold->FinishStatement();
		REQUIRE(test_support::Commit(*fold).state == CommitState::COMMITTED);
	}
	{
		auto view = domain->CaptureSnapshot();
		REQUIRE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(0)))->location.row_group_id == groups.front());
		report("folded", InspectScaleFiles(*view, fs, root), ScanLayoutRows(*view, table, rows, true));
	}
	{
		auto change = domain->Begin();
		change->BeginStatement();
		const auto removed = domain->CaptureSnapshot()->Lookup(table, 1, EncodePrimaryKey(int64_t(1))).value();
		DataChunk empty;
		change->Stage(table, 1, MutationKind::DELETE, empty, {}, {&removed, 1});
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	{
		auto rewrite = domain->Begin();
		rewrite->BeginStatement();
		const auto result =
		    rewrite->StageCompaction(table, 1, groups.front(), CompactionOptions {CompactionMode::kRewriteRows});
		REQUIRE(result.row_rewrites == 1);
		REQUIRE(result.input_rows == 524288);
		REQUIRE(result.output_rows == 524287);
		rewrite->FinishStatement();
		REQUIRE(test_support::Commit(*rewrite).state == CommitState::COMMITTED);
	}
	{
		auto current = domain->CaptureSnapshot();
		REQUIRE(current->Lookup(table, 1, EncodePrimaryKey(int64_t(0)))->location.row_group_id != groups.front());
		report("rewritten", InspectScaleFiles(*current, fs, root), ScanLayoutRows(*current, table, rows, true, true));
		if (packed) {
			const auto fragmentation = current->GetBaseFileFragmentation(source, 1);
			REQUIRE(fragmentation.live_groups == 3);
			REQUIRE(fragmentation.dead_bytes > 0);
			REQUIRE(fragmentation.dead_bytes < options.base_storage.fragmentation_min_bytes);
		}
	}
	REQUIRE(original->Read(table, 1, groups.front(), 0, 2, test_support::BOTH).data.size() == 2);
	for (idx_t step = 0; step < 16; ++step) {
		domain->Reclaim(1);
	}
	REQUIRE(fs.FileExists(fs.JoinPath(root, source.relative_locator)));
	report("old_snapshot_gc", InspectScaleFiles(*domain->CaptureSnapshot(), fs, root));
	original.reset();
	for (idx_t step = 0; step < 16; ++step) {
		domain->Reclaim(1);
	}
	const auto reclaimed = InspectScaleFiles(*domain->CaptureSnapshot(), fs, root);
	REQUIRE(reclaimed.retired == 0);
	REQUIRE(reclaimed.files == (packed ? 2 : 4));
	REQUIRE(fs.FileExists(fs.JoinPath(root, source.relative_locator)) == packed);
	domain.reset();
	const auto final_records = InspectLayoutRecords(fs, manager, root, options, backend);
	report("reclaimed", reclaimed, {}, final_records);
	domain = make_shared_ptr<StorageDomain>(fs, manager, root, 1, options, backend);
	{
		auto view = domain->CaptureSnapshot();
		REQUIRE_FALSE(view->Lookup(table, 1, EncodePrimaryKey(int64_t(1))));
		const auto target = view->Lookup(table, 1, EncodePrimaryKey(int64_t(0))).value();
		const auto batch =
		    view->Read(table, 1, target.location.row_group_id, target.location.ordinal, 1, test_support::BOTH);
		REQUIRE(batch.data.GetValue(1, 0).GetValue<string>() == "layout-updated");
		REQUIRE(batch.metrics.delta_records == 0);
	}
	domain.reset();
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->pending_node_bytes() == 0);
	backend.native_resources.reset();
	native.reset();
	REQUIRE(authority->workspaceMemoryBytes() == 0);
}

TEST_CASE("Rewrite batch geometry exposes logical page and cursor work without changing node defaults",
          "[.][rocks_rewrite_batch_geometry]") {
	constexpr idx_t rows = 524288;
	DBConfig config;
	config.SetOptionByName("threads", Value::BIGINT(1));
	config.SetOptionByName("async_threads", Value::BIGINT(0));
	DuckDB host(nullptr, &config);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	LayoutWorkFileSystem local;
	BoundFileSystem fs(local, host.instance->GetContext());
	auto native = domain_detail::CreateHostNativeResources(manager);
	NativeDeltaOptions backend;
	backend.native_resources = native;
	StorageOptions options;
	options.base.compress_pages = false;
	StorageDomain domain(fs, manager, TestCreatePath("rewrite-batch-geometry"), 1, options, backend);
	TableId table;
	{
		auto create = domain.Begin();
		create->BeginStatement();
		table = create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, false}}, 1, {1, 2, 3}});
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
	}
	for (TabletId tablet = 1; tablet <= 3; ++tablet) {
		for (idx_t first = 0; first < rows; first += 8192) {
			auto insert = domain.Begin();
			insert->BeginStatement();
			for (idx_t batch = first; batch < first + 8192; batch += 2048) {
				DataChunk data;
				data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 2048);
				{
					auto keys = FlatVector::Writer<int64_t>(data.data[0], 2048);
					auto values = FlatVector::Writer<int64_t>(data.data[1], 2048);
					for (idx_t index = batch; index < batch + 2048; ++index) {
						const auto key = int64_t((tablet - 1) * rows + index);
						keys.WriteValue(key);
						values.WriteValue(key * 10);
					}
				}
				insert->Stage(table, tablet, MutationKind::INSERT, data, test_support::BOTH);
			}
			insert->FinishStatement();
			REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
		}
		test_support::FlushBase(domain, table, tablet);
		if (tablet > 1) {
			auto rewrite = domain.Begin();
			rewrite->BeginStatement();
			CompactionOptions limits;
			limits.mode = CompactionMode::kRewriteRows;
			limits.rewrite_batch_rows = tablet == 2 ? 1024 : 2048;
			REQUIRE(rewrite->StageCompaction(table, tablet, 1, limits).output_rows == rows);
			rewrite->FinishStatement();
			REQUIRE(test_support::Commit(*rewrite).state == CommitState::COMMITTED);
		}
	}
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	unique_ptr<FileHandle> proof;
	if (!proof_path.empty()) {
		auto &host_fs = FileSystem::GetFileSystem(*host.instance);
		proof = host_fs.OpenFile(proof_path + ".geometry.csv",
		                         FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto header =
		    string("tablet,batch_rows,sample,logical_pages,cursor_pages,output_batches,decoded_pages,base_reads,"
		           "base_read_bytes,payload_bytes,duration_us\n");
		host_fs.Write(*proof, header.data(), header.size(), 0);
	}
	const auto scan = [&](TabletId tablet, int64_t sample) {
		auto view = domain.CaptureSnapshot();
		const auto group = view->RowGroup(table, tablet, tablet == 1 ? 1 : 2);
		idx_t logical_pages = 0;
		for (const auto &page : group.pages) {
			logical_pages += page.column_id == 0;
		}
		const auto read_calls = local.reads, read_bytes = local.read_bytes;
		const auto started = std::chrono::steady_clock::now();
		ScanReadPlan plan;
		plan.batch_rows = 2048;
		plan.collect_metrics = true;
		auto cursor = view->OpenColumnScan(table, tablet, plan);
		idx_t seen = 0;
		while (auto batch = cursor->Next()) {
			auto keys = batch->data.data[0].Values<int64_t>();
			auto values = batch->data.data[1].Values<int64_t>();
			for (auto entry : keys) {
				if (entry.GetValue() != int64_t((tablet - 1) * rows + seen) ||
				    values[entry.GetIndex()].GetValue() != entry.GetValue() * 10) {
					throw InvalidInputException("Rewrite geometry changed row identity");
				}
				++seen;
			}
		}
		const auto micros =
		    std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - started).count();
		REQUIRE(seen == rows);
		const auto &work = *cursor->metrics();
		REQUIRE(work.returned_rows == rows);
		REQUIRE(work.pages_considered == logical_pages);
		if (proof && sample >= 0) {
			auto text = std::to_string(tablet) + "," +
			            std::to_string(tablet == 1   ? 0
			                           : tablet == 2 ? 1024
			                                         : 2048) +
			            "," + std::to_string(sample);
			for (auto value :
			     {uint64_t(logical_pages), work.pages_considered, work.output_batches, work.base_pages_decoded,
			      local.reads - read_calls, local.read_bytes - read_bytes, work.base_bytes, uint64_t(micros)}) {
				text += "," + std::to_string(value);
			}
			text += "\n";
			auto &host_fs = FileSystem::GetFileSystem(*host.instance);
			host_fs.Write(*proof, text.data(), text.size(), idx_t(proof->GetFileSize()));
			proof->Sync();
		}
	};
	for (TabletId tablet = 1; tablet <= 3; ++tablet) {
		scan(tablet, -1);
	}
	const std::array<TabletId, 6> order {1, 2, 3, 3, 2, 1};
	std::array<int64_t, 3> samples {0, 0, 0};
	for (idx_t pass = 0; pass < 2; ++pass) {
		for (auto tablet : order) {
			scan(tablet, samples[tablet - 1]++);
		}
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
}

TEST_CASE("Default RG automatic debt maintenance faces continuous writers across two domains and drains safely",
          "[.][rocks_debt_continuous_scale]") {
	constexpr idx_t rows = 524288;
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
	std::array<string, 2> roots;
	std::array<shared_ptr<StorageDomain>, 2> domains;
	std::array<TableId, 2> tables;
	std::array<unique_ptr<StorageSnapshot>, 2> old;
	std::array<ObjectId, 4> last_objects;
	std::array<uint64_t, 4> observed {};
	std::array<std::array<uint64_t, 4>, 4> windows {};
	std::array<std::atomic<uint64_t>, 4> committed {}, rejected {}, native_refusals {};
	std::array<std::exception_ptr, 2> errors;
	std::atomic<bool> failed {false};
	std::array<std::map<string, uint64_t>, 2> reasons;
	for (idx_t domain = 0; domain < 2; ++domain) {
		roots[domain] = TestCreatePath("debt-continuous-scale-" + std::to_string(domain));
		domains[domain] = make_shared_ptr<StorageDomain>(fs, manager, roots[domain], 1, options, backend);
		auto create = domains[domain]->Begin();
		create->BeginStatement();
		tables[domain] =
		    create->CreateTable({{{1, LogicalType::BIGINT, false}, {2, LogicalType::BIGINT, false}}, 1, {1, 2}});
		create->FinishStatement();
		REQUIRE(test_support::Commit(*create).state == CommitState::COMMITTED);
		for (TabletId tablet = 1; tablet <= 2; ++tablet) {
			for (idx_t first = 0; first < rows; first += 8192) {
				auto insert = domains[domain]->Begin();
				insert->BeginStatement();
				for (idx_t batch = first; batch < first + 8192; batch += 2048) {
					DataChunk data;
					data.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT, LogicalType::BIGINT}, 2048);
					{
						auto keys = FlatVector::Writer<int64_t>(data.data[0], 2048);
						auto values = FlatVector::Writer<int64_t>(data.data[1], 2048);
						for (idx_t index = batch; index < batch + 2048; ++index) {
							const auto key = int64_t((tablet - 1) * rows + index);
							keys.WriteValue(key);
							values.WriteValue(key * 10);
						}
					}
					insert->Stage(tables[domain], tablet, MutationKind::INSERT, data, test_support::BOTH);
				}
				insert->FinishStatement();
				REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
			}
			test_support::FlushBase(*domains[domain], tables[domain], tablet);
			const auto view = domains[domain]->CaptureSnapshot();
			REQUIRE(view->RowGroups(tables[domain], tablet) == vector<RowGroupId> {1});
			REQUIRE(view->RowGroup(tables[domain], tablet, 1).row_count == rows);
			last_objects[domain * 2 + tablet - 1] = view->BaseFiles(tables[domain], tablet, 1).at(0).object_id;
		}
		old[domain] = domains[domain]->CaptureSnapshot();
		REQUIRE(old[domain]->GetPendingBaseBytes() == 0);
	}
	REQUIRE(domains[0]->Metrics().native_reserved_bytes == domains[1]->Metrics().native_reserved_bytes);
	const auto proof_path = FileSystem::GetEnvVariable("DUCKDB_ROCKS_BASE_SCALE_PROOF");
	unique_ptr<FileHandle> proof;
	if (!proof_path.empty()) {
		proof =
		    fs.OpenFile(proof_path + ".debt.csv", FileFlags::FILE_FLAGS_WRITE | FileFlags::FILE_FLAGS_FILE_CREATE_NEW);
		auto header =
		    string("phase,elapsed_ms,window,scope,committed,rejected,native_refusals,observed_publications,object,"
		           "active_iterators,active_merges,write_headroom,host_used,native_host_peak\n");
		fs.Write(*proof, header.data(), header.size(), 0);
	}
	auto runtime = std::make_shared<BaseMaintenance>(*host.instance, native);
	std::array<std::unique_ptr<BaseMaintenanceRegistration>, 2> registrations;
	for (idx_t domain = 0; domain < 2; ++domain) {
		registrations[domain] = runtime->Register(domains[domain]);
	}
	const auto started = std::chrono::steady_clock::now();
	const auto deadline = started + std::chrono::seconds(60);
	std::vector<std::jthread> writers;
	for (idx_t domain = 0; domain < 2; ++domain) {
		writers.emplace_back([&, domain](std::stop_token stop) {
			try {
				idx_t turn = 0;
				while (!stop.stop_requested() && std::chrono::steady_clock::now() < deadline) {
					const auto tick = std::chrono::steady_clock::now();
					const TabletId tablet = 1 + (turn++ % 2);
					const auto scope = domain * 2 + tablet - 1;
					const auto count = committed[scope].load();
					const auto base = int64_t((tablet - 1) * rows);
					auto transaction = domains[domain]->Begin();
					try {
						const auto hot = transaction->Lookup(tables[domain], tablet, EncodePrimaryKey(base)).value();
						const auto removed =
						    transaction->Lookup(tables[domain], tablet, EncodePrimaryKey(base + int64_t(count) + 1))
						        .value();
						for (idx_t update = 1; update <= 3; ++update) {
							transaction->BeginStatement();
							DataChunk value;
							value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
							FlatVector::Writer<int64_t>(value.data[0], 1)
							    .WriteValue(1000000000 + int64_t(count * 3 + update));
							transaction->Stage(tables[domain], tablet, MutationKind::UPDATE, value,
							                   test_support::VALUE_ONLY, {&hot, 1});
							transaction->FinishStatement();
						}
						transaction->BeginStatement();
						DataChunk empty;
						transaction->Stage(tables[domain], tablet, MutationKind::DELETE, empty, {}, {&removed, 1});
						transaction->FinishStatement();
						auto prepared = transaction->PrepareCommit();
						const auto result = transaction->Commit(*prepared, stop);
						if (result.state == CommitState::COMMITTED) {
							++committed[scope];
						} else if (result.state == CommitState::REJECTED) {
							++rejected[scope];
							++reasons[domain][prepared->RejectionReason()];
							transaction->Rollback();
						} else {
							throw InvalidInputException("Continuous debt writer UNKNOWN transaction %llu",
							                            result.transaction_id);
						}
					} catch (const TransactionException &error) {
						if (domains[domain]->NeedsRecovery() ||
						    !StringUtil::Contains(error.what(), "Rocks native resource backpressure")) {
							throw;
						}
						++native_refusals[scope];
						++reasons[domain][error.what()];
						transaction->Rollback();
					}
					std::this_thread::sleep_until(tick + std::chrono::milliseconds(200));
				}
			} catch (const InterruptException &) {
				if (!stop.stop_requested()) {
					errors[domain] = std::current_exception();
					failed = true;
				}
			} catch (...) {
				errors[domain] = std::current_exception();
				failed = true;
			}
		});
	}
	const auto observe = [&](const char *phase) {
		const auto elapsed = uint64_t(
		    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count());
		const auto window = MinValue<idx_t>(3, elapsed / 15000);
		for (idx_t domain = 0; domain < 2; ++domain) {
			auto view = domains[domain]->CaptureSnapshot();
			for (TabletId tablet = 1; tablet <= 2; ++tablet) {
				const auto scope = domain * 2 + tablet - 1;
				const auto key = int64_t((tablet - 1) * rows);
				const auto target = view->Lookup(tables[domain], tablet, EncodePrimaryKey(key)).value();
				const auto object =
				    view->BaseFiles(tables[domain], tablet, target.location.row_group_id).at(0).object_id;
				if (object != last_objects[scope]) {
					if (string(phase) == "load") {
						++observed[scope];
						++windows[window][scope];
					}
					last_objects[scope] = object;
				}
				const auto stats = native->stats();
				REQUIRE(stats.write_headroom_in_use_bytes <= stats.write_headroom_limit_bytes);
				REQUIRE(view->GetPendingBaseBytes() == 0);
				if (proof) {
					auto text = string(phase);
					for (auto value : {elapsed, uint64_t(window), uint64_t(scope), committed[scope].load(),
					                   rejected[scope].load(), native_refusals[scope].load(), observed[scope],
					                   uint64_t(object), uint64_t(stats.active_iterators),
					                   uint64_t(stats.active_merges), stats.write_headroom_in_use_bytes,
					                   uint64_t(manager.GetUsedMemory()), authority->peakWorkspaceMemoryBytes()}) {
						text += "," + std::to_string(value);
					}
					text += "\n";
					fs.Write(*proof, text.data(), text.size(), idx_t(proof->GetFileSize()));
				}
			}
		}
		if (proof) {
			proof->Sync();
		}
	};
	while (!failed.load() && std::chrono::steady_clock::now() < deadline) {
		observe("load");
		std::this_thread::sleep_for(std::chrono::seconds(1));
	}
	for (auto &writer : writers) {
		writer.request_stop();
	}
	for (auto &writer : writers) {
		writer.join();
	}
	observe("writers_stopped");
	for (const auto &error : errors) {
		if (error) {
			std::rethrow_exception(error);
		}
	}
	const auto drained = [&]() {
		bool done = true;
		for (idx_t domain = 0; domain < 2; ++domain) {
			auto view = domains[domain]->CaptureSnapshot();
			for (TabletId tablet = 1; tablet <= 2; ++tablet) {
				const auto scope = domain * 2 + tablet - 1;
				const auto count = committed[scope].load();
				const auto target =
				    view->Lookup(tables[domain], tablet, EncodePrimaryKey(int64_t((tablet - 1) * rows))).value();
				const auto group = view->RowGroup(tables[domain], tablet, target.location.row_group_id);
				auto row = view->Read(tables[domain], tablet, target.location.row_group_id, target.location.ordinal, 1,
				                      test_support::BOTH);
				done = done && group.row_count == rows - count && row.metrics.delta_records == 0;
			}
		}
		return done;
	};
	const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(120);
	while (!drained() && std::chrono::steady_clock::now() < drain_deadline) {
		observe("drain");
		std::this_thread::sleep_for(std::chrono::milliseconds(250));
	}
	const bool finished = drained();
	observe("final");
	for (auto &registration : registrations) {
		registration.reset();
	}
	runtime.reset();
	REQUIRE(finished);
	const auto verify = [&](StorageSnapshot &view, idx_t domain, bool original) {
		for (TabletId tablet = 1; tablet <= 2; ++tablet) {
			const auto scope = domain * 2 + tablet - 1;
			const auto count = original ? 0 : committed[scope].load();
			const auto base = int64_t((tablet - 1) * rows);
			ScanReadPlan plan;
			plan.batch_rows = 2048;
			plan.collect_metrics = true;
			auto scan = view.OpenColumnScan(tables[domain], tablet, plan);
			idx_t seen = 0;
			while (auto batch = scan->Next()) {
				auto keys = batch->data.data[0].Values<int64_t>();
				auto values = batch->data.data[1].Values<int64_t>();
				for (auto entry : keys) {
					const auto key = base + int64_t(seen == 0 ? 0 : seen + count);
					const auto value = !original && seen == 0 ? 1000000000 + int64_t(count * 3) : key * 10;
					if (!entry.IsValid() || entry.GetValue() != key || !values[entry.GetIndex()].IsValid() ||
					    values[entry.GetIndex()].GetValue() != value) {
						throw InvalidInputException(
						    "Continuous debt full scan mismatch domain %llu tablet %llu row %llu", domain, tablet,
						    seen);
					}
					++seen;
				}
			}
			REQUIRE(seen == rows - count);
			REQUIRE(scan->metrics()->delta_pages_decoded == 0);
			StatsOptions limits;
			limits.collect_visible_rows = true;
			limits.collect_delta_layout = true;
			const auto stats = view.GetStats(tables[domain], tablet, limits);
			REQUIRE(stats.row_count == rows - count);
			REQUIRE(stats.visible_row_count == rows - count);
			REQUIRE(stats.delta_layout);
			REQUIRE(stats.delta_layout->chunks.empty());
			for (uint64_t key = 1; key <= committed[scope].load(); ++key) {
				REQUIRE(bool(view.Lookup(tables[domain], tablet, EncodePrimaryKey(base + int64_t(key)))) == original);
			}
		}
	};
	for (idx_t domain = 0; domain < 2; ++domain) {
		auto current = domains[domain]->CaptureSnapshot();
		verify(*current, domain, false);
		verify(*old[domain], domain, true);
		old[domain].reset();
		current.reset();
		domains[domain]->Reclaim();
		domains[domain].reset();
		domains[domain] = make_shared_ptr<StorageDomain>(fs, manager, roots[domain], 1, options, backend);
		current = domains[domain]->CaptureSnapshot();
		verify(*current, domain, false);
		current.reset();
		domains[domain].reset();
	}
	REQUIRE(native->stats().active_merges == 0);
	REQUIRE(native->stats().active_iterators == 0);
	REQUIRE(native->stats().write_headroom_in_use_bytes == 0);
	REQUIRE(native->pending_node_bytes() == 0);
	backend.native_resources.reset();
	native.reset();
	REQUIRE(authority->workspaceMemoryBytes() == 0);
	for (idx_t scope = 0; scope < 4; ++scope) {
		CAPTURE(scope, committed[scope].load(), rejected[scope].load(), native_refusals[scope].load(), observed[scope],
		        reasons[scope / 2]);
		REQUIRE(committed[scope].load() >= 20);
		REQUIRE(observed[scope] > 0);
	}
}

TEST_CASE("Original maintenance publication rejects a concurrent update even on another tablet of its table",
          "[rocks_debt_publication_fence]") {
	const auto other = GENERATE(false, true);
	DuckDB host(nullptr);
	auto &manager = BufferManager::GetBufferManager(*host.instance);
	StorageOptions options;
	options.rowgroup_max_rows = 2;
	StorageDomain domain(FileSystem::GetFileSystem(*host.instance), manager,
	                     TestCreatePath("debt-publication-fence-" + std::to_string(other)), 1, options);
	const auto table = test_support::Seed(domain, true);
	for (TabletId tablet = 1; tablet <= 2; ++tablet) {
		auto insert = domain.Begin();
		insert->BeginStatement();
		DataChunk data;
		test_support::Rows(data, manager.GetBufferAllocator(),
		                   {{int64_t(tablet * 2 - 1), 10}, {int64_t(tablet * 2), 20}});
		insert->Stage(table, tablet, MutationKind::INSERT, data, test_support::BOTH);
		insert->FinishStatement();
		REQUIRE(test_support::Commit(*insert).state == CommitState::COMMITTED);
		test_support::FlushBase(domain, table, tablet);
	}
	auto old = domain.CaptureSnapshot();
	const auto source = old->BaseFiles(table, 1, 1).at(0);
	auto maintenance = domain.Begin();
	maintenance->BeginStatement();
	REQUIRE(maintenance->StageCompaction(table, 1, 1, CompactionOptions {CompactionMode::kRewriteRows}).output_rows ==
	        2);
	maintenance->FinishStatement();
	auto prepared = maintenance->PrepareCommit();
	{
		const TabletId tablet = other ? 2 : 1;
		auto change = domain.Begin();
		const auto target = change->Lookup(table, tablet, EncodePrimaryKey(int64_t(tablet * 2 - 1))).value();
		change->BeginStatement();
		DataChunk value;
		value.Initialize(manager.GetBufferAllocator(), {LogicalType::BIGINT}, 1);
		FlatVector::Writer<int64_t>(value.data[0], 1).WriteValue(909);
		change->Stage(table, tablet, MutationKind::UPDATE, value, test_support::VALUE_ONLY, {&target, 1});
		change->FinishStatement();
		REQUIRE(test_support::Commit(*change).state == CommitState::COMMITTED);
	}
	REQUIRE(maintenance->Commit(*prepared).state == CommitState::REJECTED);
	REQUIRE(string(prepared->RejectionReason()) == "table write version changed");
	maintenance->Rollback();
	auto current = domain.CaptureSnapshot();
	REQUIRE(current->BaseFiles(table, 1, 1).at(0) == source);
	REQUIRE(current->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() ==
	        (other ? 10 : 909));
	REQUIRE(old->Read(table, 1, 1, 0, 1, test_support::BOTH).data.GetValue(1, 0).GetValue<int64_t>() == 10);
}
