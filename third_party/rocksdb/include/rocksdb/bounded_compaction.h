// YihuDB: value-only planning of one native-authoritative compaction closure.
#pragma once
#include <cstdint>
#include <string>
#include <vector>
#include "rocksdb/db.h"
namespace ROCKSDB_NAMESPACE {
struct BoundedCompactionPlan {
  uint64_t initial_max_file_number = 0;
  uint64_t seed_file_number = 0;
  uint64_t input_bytes = 0;
  int output_level = 0;
  std::vector<std::string> input_files;
  // Candidate exclusions in this planning call, not unique files across calls
  // or measured physical IO/bytes saved.
  uint64_t clean_seed_candidates_skipped = 0;
};
// GC may avoid immutable files proven to contain no reclaimable versions.
// Rewrite-all retains explicit physical rewrite semantics for other callers.
enum class BoundedCompactionPurpose { kRewriteAll, kReclaimObsoleteVersions };
enum class BoundedCompactionDecision {
  not_entered,
  preflight_only,
  submitted,
};
// Select and register one closure under CompactFiles' native DB mutex, without
// requiring PauseBackgroundWork. The admitted metadata capacity belongs to the
// caller for the whole synchronous call; it is checked again against the
// current Version before whole-CF metadata allocation. A probe is only a hint.
// Construct fresh per virtual call. On an exception, no decision proves a safe
// outcome. Errors with submitted likewise require the caller's unknown-outcome
// handling. No native pointer or lease escapes in the value plan.
struct BoundedCompactionRequest {
  uint64_t after_seed = 0;
  uint64_t initial_max = 0;
  uint64_t max_input_bytes = 0;
  uint64_t metadata_capacity_bytes = 0;
  BoundedCompactionPurpose purpose = BoundedCompactionPurpose::kRewriteAll;
  BoundedCompactionPlan plan;
  BoundedCompactionDecision decision = BoundedCompactionDecision::not_entered;
};
struct BoundedCompactionProbe {
  uint64_t initial_max_file_number = 0;
  uint64_t candidate_files = 0;
  uint64_t clean_seed_candidates_skipped = 0;
  // Optional conservative whole-CF planner/sanitize allocation accounting;
  // not native job memory or an RSS limit. Zero unless explicitly requested.
  uint64_t metadata_workspace_bytes = 0;
};
// Fixed auxiliary storage, one current Version under the DB mutex, no Pause.
// No submission plan escapes. Zero only covers this observation's seed range;
// later flush/compaction outputs require a later pass. This is not a drain.
Status ProbeBoundedCompactionCandidates(
    DB* db, ColumnFamilyHandle* cf, uint64_t after_seed, uint64_t initial_max,
    BoundedCompactionProbe* probe,
    BoundedCompactionPurpose purpose = BoundedCompactionPurpose::kRewriteAll,
    bool include_metadata_estimate = false);
// Caller excludes writers and pauses/drains background work until CompactFiles
// returns. This does not pin a version across independent external mutations.
// SanitizeAndConvert internally uses whole-CF metadata: caller must reserve it.
Status PlanBoundedCompaction(DB* db, ColumnFamilyHandle* cf,
                            uint64_t after_seed, uint64_t initial_max, uint64_t max_input_bytes,
                            BoundedCompactionPlan* plan,
                            BoundedCompactionPurpose purpose =
                                BoundedCompactionPurpose::kRewriteAll);
}
