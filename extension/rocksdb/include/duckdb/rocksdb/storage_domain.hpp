#pragma once

#include "duckdb/rocksdb/scan_read_metrics.hpp"
#include "duckdb/rocksdb/tablet_statistics.hpp"

#include "duckdb/rocksdb/base_file.hpp"
#include "duckdb/rocksdb/compaction.hpp"
#include "duckdb/rocksdb/native_reclaim.hpp"
#include "duckdb/rocksdb/delta_store.hpp"
#include "duckdb/common/identifier.hpp"
#include "duckdb/common/exception.hpp"

#include <optional>
#include <cstddef>
#include <memory>
#include <functional>
#include <span>
#include <vector>

namespace duckdb {
namespace rocks_storage {

struct NativeDeltaOptions;

struct BaseStoragePolicy {
	uint64_t l0_target_bytes = 256ULL << 20;
	uint64_t l0_max_bytes = 512ULL << 20;
	uint64_t l1_target_bytes = 1ULL << 30;
	uint64_t l1_max_bytes = 2ULL << 30;
	uint64_t flush_wait_ms = 30000;
	uint64_t l0_merge_wait_ms = 600000;
	uint64_t l0_merge_min_bytes = 256ULL << 20;
	uint64_t fragmentation_percent = 50;
	uint64_t fragmentation_min_bytes = 64ULL << 20;
	uint64_t max_files = 0;
};

struct BaseStorageOverrides {
	std::optional<uint64_t> l0_target_bytes;
	std::optional<uint64_t> l0_max_bytes;
	std::optional<uint64_t> l1_target_bytes;
	std::optional<uint64_t> l1_max_bytes;
	std::optional<uint64_t> flush_wait_ms;
	std::optional<uint64_t> l0_merge_wait_ms;
	std::optional<uint64_t> l0_merge_min_bytes;
	std::optional<uint64_t> fragmentation_percent;
	std::optional<uint64_t> fragmentation_min_bytes;
	std::optional<uint64_t> max_files;
};

BaseStoragePolicy ResolveBaseStoragePolicy(const BaseStoragePolicy &defaults, const BaseStorageOverrides &overrides);

struct StorageOptions {
	bool read_only = false;
	idx_t max_transaction_bytes = 16 * 1024 * 1024;
	idx_t max_metadata_bytes = 4 * 1024 * 1024;
	idx_t max_private_base_bytes = 256 * 1024 * 1024;
	uint32_t delta_rows_per_range = 4096;
	idx_t rowgroup_max_rows = 524288;
	uint64_t rowgroup_max_bytes = 128ULL * 1024 * 1024;
	uint32_t id_reservation_size = 1024;
	// Creation defaults; each tablet retains its persisted merge policy on reopen.
	uint32_t bitmap_merge_max_operands = 32;
	uint64_t bitmap_merge_max_bytes = 65536;
	BaseFileOptions base;
	BaseStoragePolicy base_storage;
	// Live node defaults must be thread-safe; the node must outlive this domain.
	std::function<BaseStoragePolicy()> base_storage_source;
};

struct StorageColumn {
	uint32_t column_id;
	LogicalType type;
	bool nullable = true;
};

struct StorageTableDefinition {
	//! Physical schema order starts with the primary key; column IDs retain their logical identities.
	vector<StorageColumn> columns;
	uint32_t primary_key_column;
	vector<TabletId> tablets {1};
	BaseStorageOverrides base_storage;
};

struct StorageTableInfo {
	TableId table_id;
	SchemaVersion schema_version;
	CommitVersion write_version;
	StorageTableDefinition definition;
};

// Capacity includes the hidden primary key and the minimum encoded target payload.
idx_t StorageReadRowCapacity(const StorageOptions &options, const StorageTableDefinition &table,
                             std::span<const uint32_t> columns, bool include_targets);

// Only aggregate target capacity failures are retryable. Corruption and host OOM are not.
class StorageReadCapacityException : public InvalidInputException {
public:
	explicit StorageReadCapacityException(idx_t rows)
	    : InvalidInputException("Storage target batch exceeds metadata budget"), rows(rows) {
	}
	idx_t rows;
};

struct TabletMetadata {
	uint32_t next_group_id = 1;
	uint32_t active_group_id = 0;
	uint64_t next_row_id = 0;
	uint64_t publication_revision = 0;
	uint32_t group_max_rows = 524288;
	uint64_t group_max_bytes = 128ULL * 1024 * 1024;
	uint64_t page_max_bytes = 4ULL * 1024 * 1024;
	uint32_t bitmap_merge_max_operands = 32;
	uint64_t bitmap_merge_max_bytes = 65536;
	uint32_t delta_page_rows = 4096;
};

struct StoragePageEntry {
	uint32_t column_id = 0;
	uint32_t page_ordinal = 0;
	uint32_t first_row_ordinal = 0;
	uint32_t row_count = 0;
	uint32_t page_bytes = 0;
};

struct StorageRowGroupInfo {
	RowGroupId row_group_id = 0;
	idx_t row_count = 0;
	uint32_t delta_rows_per_range = 0;
	bool sealed = false;
	uint64_t bytes = 0;
	uint32_t page_set_count = 0;
	std::vector<StoragePageEntry> pages;
};

struct StorageReadMetrics {
	uint64_t delta_ranges = 0;
	uint64_t delta_records = 0;
	uint64_t delta_decoded_pages = 0;
	uint64_t delta_decoded_bytes = 0;
	uint64_t delta_scattered_values = 0;
	uint64_t primary_index_gets = 0;
	uint64_t lookup_values_copied = 0;
	uint64_t base_ranges = 0;
	uint64_t base_decoded_pages = 0;
	uint64_t base_payload_bytes = 0;
};

struct StorageDomainMetrics {
	uint64_t native_sequence;
	uint64_t write_attempts;
	idx_t native_reserved_bytes; // Shared owner sample; do not sum across catalogs.
};

struct StorageWriteMetrics {
	uint64_t primary_key_encoded_bytes = 0;
	uint64_t primary_target_encoded_bytes = 0;
	uint64_t delta_previous_values_scattered = 0;
	uint64_t delta_input_values_scattered = 0;
};

struct StorageReadBatch {
private:
	friend class StorageSnapshot;
	friend class StorageTransaction;
	friend class ColumnScanCursor;
	struct State;
	std::shared_ptr<State> state;
	struct DeferredTargets;
	unique_ptr<DeferredTargets> deferred_targets;
	idx_t TargetPrefixBytes(idx_t offset, idx_t &count, idx_t overhead, idx_t limit) const;

public:
	StorageReadBatch();
	~StorageReadBatch();
	StorageReadBatch(StorageReadBatch &&) noexcept;
	StorageReadBatch &operator=(StorageReadBatch &&) noexcept;
	void Pin(Vector &vector) const;
	idx_t TargetCount() const;
	idx_t EncodedTargetSize(idx_t row) const;
	string EncodeTarget(idx_t row) const;
	void EncodeTargetInto(idx_t row, std::span<char> destination) const;
	void EncodeTargetsInto(BufferManager &manager, Vector &column, idx_t count,
	                       optional_ptr<const SelectionVector> selection) const;
	//! Capture compact PK values only after the complete original target preflight succeeds.
	void SetValidatedTargets(RowIdentity identity, RowLocation location, Vector primary, vector<uint32_t> ordinals,
	                         idx_t key_bytes);
	DataChunk data;
	vector<RowTarget> targets;
	StorageReadMetrics metrics;
};

struct ReadRequestOptions {
	std::uint64_t max_workspace_bytes = 128ull << 20;
	std::stop_token stop_token;
	//! LookupColumns: an empty non-PK projection includes all value columns unless explicitly disabled.
	bool lookup_all_values_when_projection_empty = true;
};

struct ColumnLookupResult {
private:
	friend class StorageSnapshot;
	friend class StorageTransaction;
	struct State;
	unique_ptr<State> state;

public:
	ColumnLookupResult();
	~ColumnLookupResult();
	ColumnLookupResult(ColumnLookupResult &&) noexcept;
	ColumnLookupResult &operator=(ColumnLookupResult &&) noexcept;
	vector<idx_t> positions;
	vector<uint32_t> projection;
	DataChunk batch;
	StorageReadMetrics metrics;
};

enum class PredicateOperator : uint8_t {
	EQUAL = 1,
	LESS = 2,
	LESS_OR_EQUAL = 3,
	GREATER = 4,
	GREATER_OR_EQUAL = 5,
	IS_NULL = 6,
	IS_NOT_NULL = 7
};
struct ColumnPredicate {
	uint32_t column_id = 0;
	PredicateOperator operation = PredicateOperator::EQUAL;
	std::optional<Value> value;
};

void ValidateColumnPredicate(const StorageColumn &column, const ColumnPredicate &predicate);

struct ColumnScanRange {
	uint32_t after_group_id = 0;
	uint32_t through_group_id = UINT32_MAX;
	uint32_t first_page_ordinal = 0;
	uint32_t past_last_page_ordinal = UINT32_MAX;
};
struct ColumnScanTaskPreparation {
	uint64_t required_workspace_bytes = 0;
	bool reserved = false;
};
struct ScanReadPlan {
	vector<uint32_t> output_columns;
	vector<uint32_t> early_columns;
	uint32_t batch_rows = 4096;
	bool project_all_when_empty = true;
	vector<ColumnPredicate> predicates;
	bool collect_metrics = false;
	bool allow_pruning = false;
	//! Ordinary scans can keep validated compact PK material instead of eager RowTargets.
	bool defer_row_targets = false;
	//! Keep the complete native evaluator for rows surviving synopsis pruning.
	bool pruning_only = false;
};
struct ScanPageToken {
	std::array<std::byte, 16> authority {};
	uint64_t sequence = 0;
	uint32_t group_id = 0, page_ordinal = 0;
	friend bool operator==(const ScanPageToken &, const ScanPageToken &) = default;
};
struct ScanCandidateBatch {
	std::shared_ptr<const void> owner;
	ScanPageToken token;
	StorageReadBatch early;
	std::span<const uint32_t> row_ordinals;
};
class ColumnScanCursor {
public:
	~ColumnScanCursor();
	std::optional<StorageReadBatch> Next();
	//! Detach a filtered output from a drained page when retained savings exceed the admitted copy.
	idx_t TryCompactOutput(DataChunk &output);
	ColumnScanTaskPreparation PrepareFullPageTask();
	std::optional<ScanCandidateBatch> NextCandidates();
	StorageReadBatch ReadSelected(const ScanPageToken &, std::span<const uint32_t> selection);
	const vector<uint32_t> &projection() const;
	const ScanReadMetrics *metrics() const;

private:
	friend class StorageSnapshot;
	struct State;
	explicit ColumnScanCursor(unique_ptr<State> state);
	unique_ptr<State> state;
};

class StorageDomain;
class StorageTransaction;
class SparseDeleteWaits;

struct PreparedCommitMetrics {
	uint64_t mutation_count;
	idx_t serialized_bytes;
	idx_t native_buffer_capacity;
	idx_t reserved_bytes;
	idx_t delta_put_count;
	idx_t delta_put_bytes;
	idx_t retained_committed_delta_cells_min;
	idx_t possible_history_put_bytes;
};

struct BaseFlushStats {
	idx_t row_groups = 0;
	idx_t files = 0;
	idx_t pending_sources = 0;
	uint64_t rows = 0;
	uint64_t input_bytes = 0;
	uint64_t output_bytes = 0;
	uint64_t preview_rows = 0;
	uint32_t groups_examined = 0;
	uint32_t next_group_id = 0;
	uint32_t through_group_id = 0;
	bool has_more = false;
};

struct BaseFileState {
	BaseFileRef reference;
	TabletId tablet;
	uint64_t references;
	BaseFileLevel level;
	uint64_t commit_ms;
};

struct BaseFileUsage {
	uint64_t files = 0;
	uint64_t bytes = 0;
};
struct L0BaseCompactionCandidate {
	TableId table_id;
	TabletId tablet_id;
	BaseFileUsage usage;
};

struct RowGroupCompactionCandidate {
	TableId table_id;
	TabletId tablet_id;
	RowGroupId row_group_id;
};
class RowGroupCompactionCursor {
public:
	~RowGroupCompactionCursor();
	// Discovery only; the original planner must validate current debt and fences.
	std::optional<RowGroupCompactionCandidate> Next();

private:
	friend class StorageSnapshot;
	struct State;
	explicit RowGroupCompactionCursor(unique_ptr<State> state);
	unique_ptr<State> state;
};

struct PendingBaseStats {
	uint64_t source_count = 0;
	uint64_t bytes = 0;
	uint64_t oldest_commit_ms = 0;
};

struct PendingBaseCandidate {
	TableId table_id;
	TabletId tablet_id;
	RowGroupId row_group_id;
};

class BaseFileCursor {
public:
	~BaseFileCursor();
	std::optional<BaseFileState> Next();

private:
	friend class StorageSnapshot;
	struct State;
	explicit BaseFileCursor(unique_ptr<State> state);
	unique_ptr<State> state;
};

class L0BaseCompactionCursor {
public:
	~L0BaseCompactionCursor();
	std::optional<L0BaseCompactionCandidate> Next();

private:
	friend class StorageSnapshot;
	struct State;
	explicit L0BaseCompactionCursor(unique_ptr<State> state);
	unique_ptr<State> state;
};

class PendingBaseCursor {
public:
	~PendingBaseCursor();
	// Candidates need current table/manifest validation before maintenance publication.
	std::optional<PendingBaseCandidate> Next();

private:
	friend class StorageSnapshot;
	struct State;
	explicit PendingBaseCursor(unique_ptr<State> state);
	unique_ptr<State> state;
};

struct StorageSourceIdentity {
	// Native DB lineage, not a global cluster identity.
	string database_id;
	SnapshotDescriptor descriptor;
	uint64_t native_sequence = 0;
	bool operator==(const StorageSourceIdentity &) const = default;
};

class StorageSnapshot {
public:
	explicit StorageSnapshot(StorageDomain &domain);
	explicit StorageSnapshot(StorageTransaction &transaction);
	~StorageSnapshot();
	const SnapshotDescriptor &Descriptor() const;
	// Private overlays cannot supply a committed-source identity.
	std::optional<StorageSourceIdentity> GetSourceIdentity() const;
	vector<TableId> Tables() const;
	unique_ptr<BaseFileCursor> OpenBaseFileScan(const ReadRequestOptions &options = {}, ObjectId after = 0) const;
	unique_ptr<BaseFileCursor> OpenBaseFileScan(TableId table, TabletId tablet, BaseFileLevel level,
	                                            const ReadRequestOptions &options = {}, ObjectId after = 0) const;
	BaseFileUsage GetL0BaseFileUsage(TableId table, TabletId tablet) const;
	unique_ptr<BaseFileCursor> OpenL0BaseFileScan(TableId table, TabletId tablet,
	                                              const ReadRequestOptions &options = {}, ObjectId after = 0) const;
	unique_ptr<L0BaseCompactionCursor> OpenL0BaseCompactionScan(const ReadRequestOptions &options = {},
	                                                            TableId after_table = 0,
	                                                            TabletId after_tablet = 0) const;
	unique_ptr<BaseFileRowGroupCursor> OpenBaseFileRowGroups(const BaseFileRef &reference, TabletId tablet,
	                                                         const ReadRequestOptions &options = {}) const;
	unique_ptr<PendingBaseCursor> OpenPendingBaseScan(const ReadRequestOptions &options = {}) const;
	unique_ptr<PendingBaseCursor> OpenPendingBaseScanAfter(const PendingBaseCandidate &after,
	                                                       const ReadRequestOptions &options = {}) const;
	unique_ptr<PendingBaseCursor> OpenPendingBaseScan(TableId table, TabletId tablet,
	                                                  const ReadRequestOptions &options = {},
	                                                  RowGroupId after_group = 0) const;
	unique_ptr<RowGroupCompactionCursor>
	OpenRowGroupCompactionScan(const ReadRequestOptions &options = {},
	                           std::optional<RowGroupCompactionCandidate> after = {}) const;
	StorageTableInfo Table(TableId table) const;
	TabletMetadata TabletHead(TableId table, TabletId tablet) const;
	std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission>
	CreateReadWorkspace(const ReadRequestOptions &options = {}) const;
	std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission>
	CreateScanTaskWorkspace(const ReadRequestOptions &options,
	                        const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &scan_workspace,
	                        uint64_t peak_workspace_bytes) const;
	TabletStats
	GetStats(TableId table, TabletId tablet, const StatsOptions &options = {},
	         const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &shared_workspace = {}) const;
	StorageRowGroupInfo RowGroup(TableId table, TabletId tablet, RowGroupId row_group = 1) const;
	PendingBaseStats GetPendingBaseStats(TableId table, TabletId tablet, RowGroupId row_group) const;
	std::optional<BaseFileState> GetBaseFileState(const BaseFileRef &reference, TabletId tablet) const;
	BaseFileFragmentation GetBaseFileFragmentation(const BaseFileRef &reference, TabletId tablet,
	                                               const StatsOptions &options = {}) const;
	uint64_t GetPendingBaseBytes() const;
	uint64_t GetPendingBaseBytes(TableId table) const;
	uint64_t GetPendingBaseBytes(TableId table, TabletId tablet) const;
	std::optional<AnalyzedStatistics> GetColumnStatistics(TableId table, TabletId tablet,
	                                                      const ReadRequestOptions &options = {}) const;
	vector<RowGroupId> RowGroups(TableId table, TabletId tablet) const;
	std::optional<string> CatalogRecord(ObjectId object) const;
	std::optional<ObjectId> CatalogName(ObjectId parent, const Identifier &name) const;
	vector<ObjectId> CatalogObjects(ObjectId parent) const;
	vector<BaseFileRef> BaseFiles(TableId table, TabletId tablet, RowGroupId row_group = 1) const;
	StorageReadBatch Read(TableId table, TabletId tablet, RowGroupId row_group, idx_t first, idx_t count,
	                      std::span<const uint32_t> columns, bool include_targets = false) const;
	std::optional<RowTarget> Lookup(TableId table, TabletId tablet, std::string_view encoded_primary_key) const;
	ColumnLookupResult LookupColumns(TableId table, TabletId tablet, const Vector &keys,
	                                 std::span<const uint32_t> projection = {},
	                                 const ReadRequestOptions &options = {}) const;

	unique_ptr<ColumnScanCursor> OpenColumnScan(TableId table, TabletId tablet, const ScanReadPlan &plan = {},
	                                            const ReadRequestOptions &options = {},
	                                            bool include_targets = false) const;
	unique_ptr<ColumnScanCursor> OpenColumnScan(
	    TableId table, TabletId tablet, const ScanReadPlan &plan, const ReadRequestOptions &options,
	    const ColumnScanRange &range, bool include_targets = false,
	    const std::shared_ptr<migration::storage_common::WorkspaceMemoryAdmission> &shared_workspace = {}) const;

private:
	friend class StorageTransaction;
	friend class StorageDomain;
	friend class ColumnScanCursor;
	friend class PendingBaseCursor;
	friend class BaseFileCursor;
	friend class L0BaseCompactionCursor;
	friend class RowGroupCompactionCursor;
	unique_ptr<BaseFileRowGroupCursor> OpenBaseFileRowGroups(const BaseFileRef &reference, TabletId tablet,
	                                                         const ReadRequestOptions &options,
	                                                         uint64_t max_input_bytes) const;
	struct State;
	shared_ptr<State> state;
};

class PreparedCommit {
public:
	explicit PreparedCommit(StorageTransaction &transaction);
	~PreparedCommit();
	uint64_t TransactionId() const;
	const char *RejectionReason() const;
	PreparedCommitMetrics Metrics() const;

private:
	friend class StorageTransaction;
	struct State;
	unique_ptr<State> state;
};

class StorageTransaction {
public:
	explicit StorageTransaction(StorageDomain &domain);
	~StorageTransaction();
	uint64_t TransactionId();
	void BeginStatement();
	TableId CreateTable(const StorageTableDefinition &definition);
	void SetBaseStoragePolicy(TableId table, const BaseStorageOverrides &overrides);
	void SetBitmapMergeLimits(TableId table, TabletId tablet, uint32_t max_operands, uint64_t max_bytes);
	void DropTable(TableId table);
	void SetCatalogRecord(ObjectId object, std::optional<string> record);
	void SetCatalogRecordBytes(ObjectId object, std::string_view record);
	ObjectId AllocateObjectId();
	void SetCatalogName(ObjectId parent, const Identifier &name, std::optional<ObjectId> object);
	void Stage(TableId table, TabletId tablet, MutationKind kind, const DataChunk &input,
	           std::span<const uint32_t> columns, std::span<const RowTarget> targets = {});
	// Stages at most one RG; cursor fields bound the original maintenance pass.
	CompactionStats StageNextCompaction(TableId table, TabletId tablet, const CompactionOptions &options = {});
	CompactionStats StageCompaction(TableId table, TabletId tablet, RowGroupId row_group,
	                                const CompactionOptions &options = {});
	CompactionStats StageCompaction(TableId table, TabletId tablet, std::span<const RowGroupId> row_groups,
	                                const CompactionOptions &options);
	BaseFlushStats StageDueBaseFlush(TableId table, TabletId tablet, const CompactionOptions &options = {});
	BaseFlushStats StageBaseFlush(TableId table, TabletId tablet, const CompactionOptions &options,
	                              bool include_active = false);
	BaseFlushStats StageBaseFlush(TableId table, TabletId tablet, RowGroupId row_group,
	                              const CompactionOptions &options = {});
	BaseFlushStats StageBaseFlush(TableId table, TabletId tablet, std::span<const RowGroupId> row_groups,
	                              const CompactionOptions &options = {});
	BaseFlushStats StageBaseRelocation(TableId table, TabletId tablet, std::span<const RowGroupId> row_groups,
	                                   const CompactionOptions &options = {});
	BaseFlushStats StageDueBaseRelocation(TableId table, TabletId tablet, const CompactionOptions &options,
	                                      BaseFileLevel level = BaseFileLevel::L0, ObjectId after = 0);
	BaseFlushStats StageFragmentedBaseRelocation(const BaseFileRef &reference, TabletId tablet,
	                                             const CompactionOptions &options = {});
	void FinishStatement();
	void AbortStatement();
	bool HasWrites() const;
	StorageWriteMetrics WriteMetrics() const;
	const SnapshotDescriptor &Descriptor() const;
	bool HasCatalogChanges() const;
	std::optional<ObjectId> CatalogName(ObjectId parent, const Identifier &name) const;
	vector<ObjectId> CatalogObjects(ObjectId parent) const;
	StorageTableInfo Table(TableId table) const;
	StorageRowGroupInfo RowGroup(TableId table, TabletId tablet, RowGroupId row_group = 1) const;
	std::optional<string> CatalogRecord(ObjectId object) const;
	vector<BaseFileRef> BaseFiles(TableId table, TabletId tablet, RowGroupId row_group = 1) const;
	StorageReadBatch Read(TableId table, TabletId tablet, RowGroupId row_group, idx_t first, idx_t count,
	                      std::span<const uint32_t> columns, bool include_targets = false) const;
	std::optional<RowTarget> Lookup(TableId table, TabletId tablet, std::string_view encoded_primary_key) const;
	ColumnLookupResult LookupColumns(TableId table, TabletId tablet, const Vector &keys,
	                                 std::span<const uint32_t> projection = {},
	                                 const ReadRequestOptions &options = {}) const;
	unique_ptr<PreparedCommit> PrepareCommit();
	CommitOutcome Commit(PreparedCommit &prepared, std::stop_token stop_token = {},
	                     const std::function<void()> &interrupt_check = {});
	void FinishRead();
	void Rollback() noexcept;

private:
	friend class PreparedCommit;
	friend class StorageSnapshot;
	friend class StorageDomain;
	friend class BaseMaintenance;
	bool MaintenanceContended() const;
	CompactionStats StageNextCompactionInternal(TableId table, TabletId tablet, const CompactionOptions &options,
	                                            optional_ptr<SparseDeleteWaits> waits);
	StorageTransaction(StorageDomain &domain, TableId table, TabletId tablet, std::stop_token stop);
	struct State;
	shared_ptr<State> state;
};

class StorageDomain {
public:
	void Analyze(TableId table, TabletId tablet, const AnalyzeOptions &options = {});
	StorageDomain(FileSystem &fs, BufferManager &manager, string root, CatalogId catalog, StorageOptions options = {});
	StorageDomain(FileSystem &fs, BufferManager &manager, string root, CatalogId catalog, StorageOptions options,
	              const NativeDeltaOptions &native_options);
	~StorageDomain();
	unique_ptr<StorageSnapshot> CaptureSnapshot();
	unique_ptr<StorageTransaction> Begin();
	// Holds the original tablet writer exclusion before capturing the maintenance snapshot.
	unique_ptr<StorageTransaction> BeginMaintenance(TableId table, TabletId tablet, std::stop_token stop = {});
	CommitOutcome ResolveCommit(uint64_t transaction_id) const;
	std::optional<OperationReceipt> FindReceipt(std::string_view operation_id) const;
	// prepare executes only for a new request; retries synchronously confirm its receipt.
	CommitOutcome ExecuteOperation(const OperationRequest &request,
	                               const std::function<void(StorageTransaction &)> &prepare,
	                               std::stop_token stop_token = {}, const std::function<void()> &interrupt_check = {});
	bool NeedsRecovery() const;
	bool IsFilePinned(ObjectId object) const;
	StorageDomainMetrics Metrics() const;
	bool HasDiskWritePressure() const;
	uint64_t ManagedBaseFileCount(TableId table, TabletId tablet) const;
	bool HasBaseFilePressure(TableId table, TabletId tablet) const;
	bool HasPendingWritePressure(TableId table, TabletId tablet) const;
	const StorageOptions &Options() const;
	BaseStoragePolicy BaseStorageDefaults() const;
	void Flush();
	idx_t Reclaim(idx_t max_records = 64);
	// Catalog-wide Native SST closures; independent of external Base file GC.
	NativeReclaimStats ReclaimNative(const NativeReclaimOptions &options = {});

private:
	friend class BaseMaintenance;
	bool HasTable(TableId table) const;
	bool TakeDeltaPressure();
	friend class StorageSnapshot;
	friend class StorageTransaction;
	friend class PreparedCommit;
	struct State;
	shared_ptr<State> state;
};

} // namespace rocks_storage
} // namespace duckdb
