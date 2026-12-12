#pragma once

#include "duckdb/rocksdb/planning_facts.hpp"
#include "duckdb/main/client_context_state.hpp"

namespace duckdb::rocks_storage {
class PlanningFactsState final : public ClientContextState {
public:
	PlanningFactsState(ClientContext &context, PlanningFactsMode mode);
	~PlanningFactsState() override;
	static shared_ptr<PlanningFactsState> Current(ClientContext &context);
	PlanningFactsMode Mode() const;
	bool CanRequestRebind() override {
		return Mode() != PlanningFactsMode::Live;
	}
	RebindQueryInfo OnRebindPreparedStatement(ClientContext &, BindPreparedStatementCallbackInfo &,
	                                          RebindQueryInfo) override {
		return RebindQueryInfo::ATTEMPT_TO_REBIND;
	}
	std::optional<idx_t> BindSource(StorageSourceIdentity identity, ObjectId schema, StorageTableInfo table,
	                                bool filtering, const StorageOptions &options);
	void MissingPrivateSource();
	bool Filtering(idx_t source) const;
	idx_t BatchRows(idx_t source, idx_t columns) const;
	std::optional<idx_t> Rows(idx_t source, const std::function<std::optional<idx_t>()> &observe);
	std::optional<AnalyzedStatistics> Columns(idx_t source,
	                                          const std::function<std::optional<AnalyzedStatistics>()> &observe,
	                                          const shared_ptr<PlanningFactsState> &owner);
	std::optional<vector<TabletStats>> Layouts(idx_t source,
	                                           const std::function<std::optional<vector<TabletStats>>()> &observe,
	                                           const shared_ptr<PlanningFactsState> &owner);
	PlanningFactsArchive Export() const;
	void LoadArchive(const vector<PlanningSourceRecord> &records);
	bool Complete() const;
	uint64_t LiveObservations() const;
	uint64_t ArchiveHits() const;

private:
	mutable std::mutex lock;
	struct State;
	unique_ptr<State> state;
};
} // namespace duckdb::rocks_storage
