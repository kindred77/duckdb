#pragma once

#include "duckdb/rocksdb/storage_domain.hpp"

namespace duckdb {
class ClientContext;
namespace rocks_storage {
class PlanningFactsState;

enum class PlanningFactsMode : uint8_t { Live, Capture, Archive };

struct PlanningColumnFacts {
	uint64_t snapshot_sequence = 0, source_sequence = 0, publication_revision = 0, row_count = 0;
	vector<ColumnStatistics> values;
};

struct PlanningSourceRecord {
	uint32_t protocol_version = 2;
	StorageSourceIdentity identity {};
	ObjectId schema_id = 0;
	StorageTableInfo table {};
	bool storage_filtering = false;
	bool cardinality_captured = false;
	std::optional<uint64_t> visible_rows;
	bool columns_captured = false;
	std::optional<PlanningColumnFacts> columns;
};

class PlanningFactsArchive {
public:
	PlanningFactsArchive();
	~PlanningFactsArchive();
	PlanningFactsArchive(PlanningFactsArchive &&) noexcept;
	PlanningFactsArchive &operator=(PlanningFactsArchive &&) noexcept;
	const vector<PlanningSourceRecord> &Records() const;
	bool Complete() const;

private:
	friend class PlanningFactsState;
	struct State;
	unique_ptr<State> state;
};

class PlanningFactsScope {
public:
	PlanningFactsScope(ClientContext &context, PlanningFactsMode mode);
	~PlanningFactsScope();
	PlanningFactsScope(const PlanningFactsScope &) = delete;
	PlanningFactsScope &operator=(const PlanningFactsScope &) = delete;
	PlanningFactsArchive Export() const;
	void LoadArchive(const PlanningFactsArchive &archive);
	void LoadArchive(const vector<PlanningSourceRecord> &records);
	bool Complete() const;
	uint64_t LiveObservations() const;
	uint64_t ArchiveHits() const;

private:
	ClientContext &context;
	shared_ptr<PlanningFactsState> state;
};
} // namespace rocks_storage
} // namespace duckdb
