// YihuDB: reuse the picker closure; never approximate it in the storage client.
#include "rocksdb/bounded_compaction.h"
#include "db/bounded_compaction_internal.h"
#include <algorithm>
#include <limits>
#include <unordered_set>
#include "db/column_family.h"
#include "db/compaction/compaction_picker.h"
#include "db/db_impl/db_impl.h"
#include "db/version_set.h"
#include "file/filename.h"
namespace ROCKSDB_NAMESPACE {
namespace {
// A native-compacted, timestamp-free zero-seq file cannot still contain a
// snapshot-protected newer version: PrepareOutput only zeroes committed,
// snapshot-visible non-merge entries, and never point/range deletions here.
// Provenance excludes zero-seq external/import/repair data that did not cross
// that native invariant. Unknown statistics/policies conservatively rewrite.
bool IsCleanReclaimFile(const FileMetaData& file) {
  const auto provenance =
      DataFileProvenance::DecodeFrom(file.data_file_provenance);
  return provenance.Encode() == file.data_file_provenance &&
         provenance.origin == DataFileProvenance::Origin::kCompaction &&
         !provenance.recorded_by_repair && file.init_stats_from_file &&
         file.num_entries > 0 && file.num_deletions == 0 &&
         file.num_range_deletions == 0 && file.fd.smallest_seqno == 0 &&
         file.fd.largest_seqno == 0 && !file.marked_for_compaction &&
         !file.being_compacted &&
         file.oldest_blob_file_number == kInvalidBlobFileNumber;
}
bool CanExcludeCleanReclaimFiles(ColumnFamilyData* cfd,
                                VersionStorageInfo* storage, int max_output,
                                BoundedCompactionPurpose purpose) {
  const auto& options = cfd->ioptions();
  const auto& mutable_options = cfd->GetLatestMutableCFOptions();
  return purpose == BoundedCompactionPurpose::kReclaimObsoleteVersions &&
      options.compaction_style == kCompactionStyleLevel &&
      !cfd->AllowIngestBehind() && !options.merge_operator &&
      !options.compaction_filter && !options.compaction_filter_factory &&
      mutable_options.preserve_internal_time_seconds == 0 &&
      mutable_options.preclude_last_level_data_seconds == 0 &&
      cfd->user_comparator()->timestamp_size() == 0 && max_output > 0 &&
      max_output == storage->num_levels() - 1;
}
}  // namespace
Status EstimateBoundedCompactionMetadataBytesLocked(
    DBImpl* impl, ColumnFamilyData* cfd, Version* version, uint64_t* bytes) {
  impl->mutex()->AssertHeld();
  uint64_t total = 65536;
  const auto add = [&](uint64_t size, uint64_t copies = 1) {
    return AddBoundedCompactionMetadataBytes(&total, size, copies);
  };
  auto* storage = version->storage_info();
  const auto& paths = cfd->ioptions().cf_paths;
  if (paths.empty()) return Status::InvalidArgument("missing CF data path");
  if (!add(cfd->GetName().size(), 8) ||
      !add(storage->num_levels(), 2 * sizeof(LevelMetaData)))
    return Status::MemoryLimit("bounded metadata estimate overflow");
  // Version::GetColumnFamilyMetaData duplicates internal/user keys, file names
  // and paths and grows its vectors. Eight copies cover live metadata plus
  // constructor/growth/aggregate-key temporaries. The fixed per-file allowance
  // (existing bounded-maintenance accounting) covers closure hash nodes/buckets,
  // pointer vectors, numeric file-name strings and value plan storage. These
  // conservative allocation charges are not measured allocator overhead/RSS.
  for (int level = 0; level < storage->num_levels(); ++level) {
    for (const auto* file : storage->LevelFiles(level)) {
      const auto path_id = file->fd.GetPathId();
      const auto& path = (path_id < paths.size() ? paths[path_id] : paths.back()).path;
      if (!add(2 * sizeof(SstFileMetaData) + 8192) ||
          !add(file->smallest.Encode().size(), 8) ||
          !add(file->largest.Encode().size(), 8) ||
          !add(path.size(), 8) || !add(file->file_checksum.size(), 8) ||
          !add(file->file_checksum_func_name.size(), 8))
        return Status::MemoryLimit("bounded metadata estimate overflow");
    }
  }
  // The same metadata helper also copies every blob descriptor, even if the
  // selected SST closure contains no blobs. Charge variable checksum strings.
  for (const auto& blob : storage->GetBlobFiles()) {
    if (!add(2 * sizeof(BlobMetaData) + 4096) ||
        !add(paths.front().path.size(), 8) ||
        !add(blob->GetChecksumMethod().size(), 8) ||
        !add(blob->GetChecksumValue().size(), 8))
      return Status::MemoryLimit("bounded metadata estimate overflow");
  }
  *bytes = total;
  return Status::OK();
}
Status ProbeBoundedCompactionCandidates(
    DB* db, ColumnFamilyHandle* cf, uint64_t after_seed, uint64_t initial_max,
    BoundedCompactionProbe* probe, BoundedCompactionPurpose purpose,
    bool include_metadata_estimate) {
  if (!db || !cf || !probe) return Status::InvalidArgument("invalid candidate probe");
  if (purpose != BoundedCompactionPurpose::kRewriteAll &&
      purpose != BoundedCompactionPurpose::kReclaimObsoleteVersions)
    return Status::InvalidArgument("unknown bounded compaction purpose");
  auto* impl = static_cast<DBImpl*>(db->GetRootDB());
  auto* handle = static_cast<ColumnFamilyHandleImpl*>(cf);
  if (handle->db() != impl) return Status::InvalidArgument("foreign CF handle");
  InstrumentedMutexLock lock(impl->mutex());
  auto* cfd = handle->cfd();
  auto* storage = cfd->current()->storage_info();
  const int max_output = cfd->compaction_picker()->MaxOutputLevel();
  uint64_t highest = 0, eligible = 0, clean = 0;
  const auto in_range = [&](const FileMetaData* file) {
    const auto number = file->fd.GetNumber();
    return number > after_seed && (!initial_max || number <= initial_max);
  };
  for (int level = 0; level < storage->num_levels(); ++level)
    for (const auto* file : storage->LevelFiles(level)) {
      highest = std::max(highest, file->fd.GetNumber());
      if (in_range(file)) ++eligible;
    }
  // The planner uses this same authoritative subset, policy and file test.
  // Counting under one mutex/Version avoids temporary pointer containers.
  if (CanExcludeCleanReclaimFiles(cfd, storage, max_output, purpose))
    for (const auto& [level, file] : storage->BottommostFiles())
      if (level == max_output && in_range(file) && IsCleanReclaimFile(*file))
        ++clean;
  if (clean > eligible) return Status::Corruption("candidate probe subset mismatch");
  uint64_t metadata_bytes = 0;
  if (include_metadata_estimate) {
    auto status = EstimateBoundedCompactionMetadataBytesLocked(
        impl, cfd, cfd->current(), &metadata_bytes);
    if (!status.ok()) return status;
  }
  *probe = {initial_max ? initial_max : highest, eligible - clean, clean,
            metadata_bytes};
  return Status::OK();
}
Status PlanBoundedCompaction(DB* db, ColumnFamilyHandle* cf,
                            uint64_t after_seed, uint64_t initial_max, uint64_t max_input_bytes,
                            BoundedCompactionPlan* plan,
                            BoundedCompactionPurpose purpose) {
  if (!db || !cf || !plan) return Status::InvalidArgument("invalid closure plan");
  if (purpose != BoundedCompactionPurpose::kRewriteAll &&
      purpose != BoundedCompactionPurpose::kReclaimObsoleteVersions)
    return Status::InvalidArgument("unknown bounded compaction purpose");
  auto* impl = static_cast<DBImpl*>(db->GetRootDB());
  auto* handle = static_cast<ColumnFamilyHandleImpl*>(cf);
  if (handle->db() != impl) return Status::InvalidArgument("foreign CF handle");
  InstrumentedMutexLock lock(impl->mutex());
  auto* cfd = handle->cfd();
  return PlanBoundedCompactionLocked(impl, cfd, cfd->current(), after_seed,
                                    initial_max, max_input_bytes, plan, purpose);
}
Status PlanBoundedCompactionLocked(
    DBImpl* impl, ColumnFamilyData* cfd, Version* version,
    uint64_t after_seed, uint64_t initial_max, uint64_t max_input_bytes,
    BoundedCompactionPlan* plan, BoundedCompactionPurpose purpose) {
  impl->mutex()->AssertHeld();
  if (purpose != BoundedCompactionPurpose::kRewriteAll &&
      purpose != BoundedCompactionPurpose::kReclaimObsoleteVersions)
    return Status::InvalidArgument("unknown bounded compaction purpose");
  auto* storage = version->storage_info();
  std::unordered_set<const FileMetaData*> clean_seeds;
  const int max_output = cfd->compaction_picker()->MaxOutputLevel();
  if (CanExcludeCleanReclaimFiles(cfd, storage, max_output, purpose)) {
    // Reuse native bottommost eligibility. This ephemeral pointer set keeps
    // membership linear overall, rather than rescanning all bottommost files
    // for every seed. It fits the caller's existing whole-CF metadata charge
    // (which already covers native closure sets/vectors); it is not a cache.
    clean_seeds.reserve(storage->BottommostFiles().size());
    for (const auto& [level, file] : storage->BottommostFiles())
      if (level == max_output && IsCleanReclaimFile(*file))
        clean_seeds.insert(file);
  }
  BoundedCompactionPlan result;
  uint64_t highest = 0;
  for (int level = 0; level < storage->num_levels(); ++level)
    for (const auto* file : storage->LevelFiles(level))
      highest = std::max(highest, file->fd.GetNumber());
  result.initial_max_file_number = initial_max ? initial_max : highest;
  for (int level = 0; level < storage->num_levels(); ++level)
    for (const auto* file : storage->LevelFiles(level)) {
      auto number = file->fd.GetNumber();
      if (number <= after_seed || number > result.initial_max_file_number) continue;
      if (clean_seeds.count(file)) {
        ++result.clean_seed_candidates_skipped;
        continue;
      }
      if (!result.seed_file_number || number < result.seed_file_number) {
        result.seed_file_number = number;
        // Remember seed level; prefer the deepest complete budgeted closure.
        result.output_level = level;
      }
    }
  if (!result.seed_file_number) { *plan = std::move(result); return Status::OK(); }
  const int seed_level = result.output_level;
  for (int level = max_output;
       level >= seed_level; --level) {
    std::unordered_set<uint64_t> numbers{result.seed_file_number};
    std::vector<CompactionInputFiles> inputs;
    auto status = cfd->compaction_picker()->SanitizeAndConvertCompactionInputFiles(
        &numbers, level, version, &inputs);
    if (!status.ok()) return status;
    uint64_t bytes = 0;
    bool fits = true;
    for (const auto& input : inputs) for (const auto* file : input.files) {
      if (file->fd.GetFileSize() > max_input_bytes - bytes) {
        fits = false;
        break;
      }
      bytes += file->fd.GetFileSize();
    }
    if (!fits) continue;
    result.input_bytes = bytes;
    result.output_level = level;
    for (const auto& input : inputs) for (const auto* file : input.files)
      result.input_files.push_back(MakeTableFileName(file->fd.GetNumber()));
    *plan = std::move(result);
    return Status::OK();
  }
  return Status::MemoryLimit("native compaction closure exceeds input budget");
}
}
