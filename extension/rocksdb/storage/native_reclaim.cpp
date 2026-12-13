#include "storage_domain_internal.hpp"
#include "reclaim_policy.h"
#include "workspace_limit.h"
#include "rocksdb/bounded_compaction.h"
#include "rocksdb/metadata.h"
#include <charconv>

namespace duckdb {
namespace rocks_storage {

uint32_t DefaultNativeReclaimMaxClosures() {
	return migration::DefaultReclaimMaxClosures();
}

namespace domain_detail {
namespace {
struct NativeReclaimOutcome {
	DomainCore &domain;
	std::unique_lock<std::mutex> &writer;
	bool active = false;
	bool resume = false;

	void Fence() noexcept {
		if (writer.owns_lock()) {
			domain.recovery = true;
		} else {
			std::lock_guard<std::mutex> guard(domain.gate);
			domain.recovery = true;
		}
		domain.pending_changed.notify_all();
	}
	bool Finish() noexcept {
		if (active) {
			active = false;
			Fence();
		}
		if (!resume) {
			return true;
		}
		resume = false;
		try {
			if (domain.db->ContinueBackgroundWork().ok()) {
				return true;
			}
		} catch (...) {
		}
		Fence();
		try {
			domain.db->GetRootDB()->ContinueBackgroundWork().PermitUncheckedError();
		} catch (...) {
		}
		return false;
	}
	~NativeReclaimOutcome() noexcept {
		Finish();
	}
};

[[noreturn]] void ReclaimUnknown() {
	throw IOException("Native maintenance outcome unknown; reopen storage domain");
}
} // namespace

NativeReclaimStats ReclaimNative(const shared_ptr<DomainCore> &owner, const NativeReclaimOptions &options) {
	using namespace migration;
	using namespace migration::storage_common;
	auto &domain = *owner;
	Require(options.max_column_families && options.max_input_bytes && options.max_workspace_bytes &&
	            options.max_closures && options.start_column_family <= 1,
	        "Invalid Native reclaim request");
	// Reuse the physical reclamation exclusion before taking the logical writer.
	std::unique_lock<std::mutex> physical(domain.reclamation_gate);
	std::unique_lock<std::mutex> writer(domain.gate);
	Require(!domain.options.read_only, "Read-only Rocks storage cannot reclaim Native SSTs");
	Require(!domain.recovery, "Storage domain requires recovery");
	const auto cancelled = [&] {
		if (options.stop_token.stop_requested()) {
			throw InterruptException("Native reclaim cancelled");
		}
	};
	cancelled();
	std::string session;
	Check(domain.db->GetDbSessionId(session));
	NativeReclaimCursor cursor {session, options.start_column_family, 0, 0};
	if (options.continuation) {
		cursor = *options.continuation;
		Require(cursor.db_session_id == session && cursor.column_family < 1 &&
		            cursor.last_seed_file_number <= cursor.initial_max_file_number,
		        "Invalid Native reclaim continuation");
	}
	const bool atomic = AtomicReclaimEnabled();
	if (ConcurrentReclaimEnabled()) {
		writer.unlock();
	}
	auto workspace =
	    std::make_shared<WorkspaceLimit>(domain.read_workspace, options.max_workspace_bytes, options.stop_token);
	if (!workspace->maximumWorkspaceMemoryBytes()) {
		throw OutOfMemoryException("Native reclaim workspace is unavailable");
	}
	const auto purpose = CleanReclaimEnabled() ? rocksdb::BoundedCompactionPurpose::kReclaimObsoleteVersions
	                                           : rocksdb::BoundedCompactionPurpose::kRewriteAll;
	auto cf = domain.db->DefaultColumnFamily();
	if (ReclaimNoopProbeEnabled() && workspace->maximumWorkspaceMemoryBytes() >= 65536 && cursor.column_family < 1) {
		cancelled();
		rocksdb::BoundedCompactionProbe probe;
		Check(rocksdb::ProbeBoundedCompactionCandidates(domain.db.get(), cf, cursor.last_seed_file_number,
		                                                cursor.initial_max_file_number, &probe, purpose));
		if (!probe.candidate_files) {
			cancelled();
			NativeReclaimStats empty;
			empty.column_families_examined = 1;
			empty.clean_seed_candidates_skipped = probe.clean_seed_candidates_skipped;
			return empty;
		}
	}
	NativeReclaimOutcome outcome {domain, writer};
	const auto run = [&]() -> NativeReclaimStats {
		if (!atomic) {
			outcome.resume = true;
			outcome.active = true;
			if (!domain.db->PauseBackgroundWork().ok()) {
				ReclaimUnknown();
			}
			outcome.active = false;
		}
		NativeReclaimStats stats;
		const auto more = [&] {
			stats.has_more = true;
			stats.continuation = cursor;
			return stats;
		};
		while (cursor.column_family < 1) {
			if (stats.column_families_examined >= options.max_column_families ||
			    stats.closures_compacted >= options.max_closures || stats.input_bytes >= options.max_input_bytes) {
				return more();
			}
			std::optional<WorkspaceMemoryReservation> metadata_charge;
			rocksdb::BoundedCompactionRequest request;
			auto &plan = request.plan;
			try {
				cancelled();
				WorkspaceMemoryReservationBuilder bound(workspace, false);
				const auto checked = [&](StorageStatus status) {
					if (!status.isOk()) {
						throw OutOfMemoryException("Native reclaim metadata workspace overflow");
					}
				};
				if (atomic) {
					rocksdb::BoundedCompactionProbe probe;
					const auto status = rocksdb::ProbeBoundedCompactionCandidates(
					    domain.db.get(), cf, cursor.last_seed_file_number, cursor.initial_max_file_number, &probe,
					    purpose, true);
					if (status.IsMemoryLimit()) {
						throw OutOfMemoryException("Native reclaim metadata exceeds workspace limit");
					}
					Check(status);
					checked(bound.addBytes(probe.metadata_workspace_bytes));
				} else {
					checked(bound.addBytes(65536));
					const auto levels = domain.db->NumberLevels(cf);
					for (int level = 0; level < levels; ++level) {
						std::string count;
						if (!domain.db->GetProperty(
						        cf, rocksdb::DB::Properties::kNumFilesAtLevelPrefix + std::to_string(level), &count)) {
							throw IOException("Native file count property unavailable");
						}
						uint64_t files = 0;
						const auto parsed = std::from_chars(count.data(), count.data() + count.size(), files);
						if (parsed.ec != std::errc {} || parsed.ptr != count.data() + count.size()) {
							throw IOException("Invalid Native file count property");
						}
						checked(bound.addItems(files, 2 * sizeof(rocksdb::SstFileMetaData) + 8192ULL +
						                                  8ULL * (domain.root.size() + 6)));
					}
					checked(bound.addItems(levels, 2 * sizeof(rocksdb::LevelMetaData)));
				}
				if (bound.estimatedBytes() > workspace->maximumWorkspaceMemoryBytes()) {
					throw OutOfMemoryException("Native reclaim metadata exceeds workspace limit");
				}
				OperationContext context;
				context.stopToken = options.stop_token;
				context.workspaceWait = WorkspaceWaitPolicy::kNoWait;
				auto charge = bound.reserve(context);
				if (!charge.isOk()) {
					cancelled();
					throw OutOfMemoryException("Native reclaim metadata admission denied");
				}
				metadata_charge.emplace(std::move(charge).value());
				std::atomic<bool> stop {options.stop_token.stop_requested()};
				std::stop_callback callback(options.stop_token, [&] { stop.store(true); });
				rocksdb::CompactionOptions native;
				native.canceled = &stop;
				rocksdb::Status status;
				if (atomic) {
					request.after_seed = cursor.last_seed_file_number;
					request.initial_max = cursor.initial_max_file_number;
					request.max_input_bytes = options.max_input_bytes - stats.input_bytes;
					request.metadata_capacity_bytes = metadata_charge->bytes();
					request.purpose = purpose;
					native.bounded_request = &request;
					outcome.active = true;
					status = domain.db->CompactFiles(native, cf, {}, -1);
					if (!status.ok() && request.decision != rocksdb::BoundedCompactionDecision::preflight_only) {
						ReclaimUnknown();
					}
					outcome.active = false;
				} else {
					status = rocksdb::PlanBoundedCompaction(
					    domain.db.get(), cf, cursor.last_seed_file_number, cursor.initial_max_file_number,
					    options.max_input_bytes - stats.input_bytes, &plan, purpose);
				}
				if (!status.ok()) {
					if (status.IsMemoryLimit() || (atomic && (status.IsAborted() || status.IsIncomplete()))) {
						if (stats.closures_compacted) {
							return more();
						}
						cancelled();
						throw OutOfMemoryException("Native reclaim preflight: %s", status.ToString());
					}
					Check(status);
				}
				stats.clean_seed_candidates_skipped += plan.clean_seed_candidates_skipped;
				if (plan.input_files.empty()) {
					++stats.column_families_examined;
					++cursor.column_family;
					cursor.initial_max_file_number = cursor.last_seed_file_number = 0;
					continue;
				}
				if (plan.input_bytes > options.max_input_bytes - stats.input_bytes) {
					if (stats.closures_compacted) {
						return more();
					}
					throw OutOfMemoryException("Native compaction closure exceeds input budget");
				}
				if (!atomic) {
					cancelled();
					outcome.active = true;
					if (!domain.db->CompactFiles(native, cf, plan.input_files, plan.output_level).ok()) {
						ReclaimUnknown();
					}
					outcome.active = false;
				}
			} catch (const OutOfMemoryException &) {
				if (atomic && stats.closures_compacted && !outcome.active) {
					return more();
				}
				throw;
			} catch (const InterruptException &) {
				if (atomic && stats.closures_compacted && !outcome.active) {
					return more();
				}
				throw;
			}
			stats.input_bytes += plan.input_bytes;
			++stats.closures_compacted;
			cursor.initial_max_file_number = plan.initial_max_file_number;
			cursor.last_seed_file_number = plan.seed_file_number;
		}
		return stats;
	};
	try {
		auto result = run();
		if (!outcome.Finish()) {
			ReclaimUnknown();
		}
		return result;
	} catch (...) {
		const bool unknown = outcome.active;
		if (!outcome.Finish() || unknown) {
			ReclaimUnknown();
		}
		throw;
	}
}
} // namespace domain_detail
} // namespace rocks_storage
} // namespace duckdb
