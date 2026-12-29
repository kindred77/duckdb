#pragma once

#include "duckdb/optimizer/cbo/search/memo.hpp"
#include "duckdb/optimizer/cbo/search/search_scheduler.hpp"
#include "duckdb/optimizer/relation_statistics/relation_statistics.hpp"
#include "duckdb/storage/statistics/base_statistics.hpp"

namespace duckdb {

class Catalog;

enum class StatisticsSource : uint8_t { UNKNOWN, NATIVE_SOURCE, NATIVE_ESTIMATE };

struct StatisticsVersion {
	idx_t session;
	idx_t transaction;
	idx_t query;
	idx_t parameters;
	idx_t memo;
	bool operator==(const StatisticsVersion &other) const;
};

struct NativeColumnStatistics {
	LogicalType type;
	optional_idx distinct_count;
	//! Query-owned immutable native NULL/range/nested metadata, when supplied.
	shared_ptr<const BaseStatistics> statistics;
	//! Equality proven for every row, scoped to this statistics view.
	idx_t equality_group = DConstants::INVALID_INDEX;
};

struct NativeStatisticsView {
	StatisticsSource source = StatisticsSource::UNKNOWN;
	optional_idx rows;
	//! Inline tuple storage estimate; variable payload bytes are not known from type alone.
	double width_bytes = 0;
	bool has_variable_width = false;
	RelationStats relation;
	vector<NativeColumnStatistics> columns;
	//! Output rows of each native hash table, in the aggregate expression's grouping-set order.
	vector<CardinalityValue> grouping_set_rows;
	idx_t GetEstimatedRows() const;
	static double EstimateTypeWidth(const LogicalType &type, bool &variable, const std::function<void()> &checkpoint,
	                                idx_t depth = 0);
	static NativeStatisticsView Remap(NativeStatisticsView source, const MemoSlotMapping &mapping,
	                                  const vector<ColumnBinding> &bindings, SearchBudget &budget);
	static NativeStatisticsView Remap(NativeStatisticsView source, const vector<idx_t> &mapping,
	                                  const vector<ColumnBinding> &bindings, SearchBudget &budget);
};

//! Expression-local cost inputs without mutable relation or column metadata.
struct NativeStatisticsEstimate {
	idx_t estimated_rows;
	double width_bytes;
	bool has_unknown_rows;
	bool has_variable_width;
	vector<CardinalityValue> grouping_set_rows;
};

struct NativeStatisticsDependency {
	GroupId group;
	GroupPropertyVersion version;
};

struct NativeStatisticsSnapshot {
private:
	friend class NativeStatisticsProvider;

	struct FrozenInput {
		explicit FrozenInput(NativeStatisticsView view_p) : view(std::move(view_p)) {
		}
		NativeStatisticsView view;
	};
	const NativeStatisticsView statistics;
	const vector<string> relation_metadata;

public:
	NativeStatisticsSnapshot(StatisticsVersion version, GroupId group, const NativeStatisticsView &statistics,
	                         SearchBudget &budget, GroupPropertyVersion group_version,
	                         vector<NativeStatisticsDependency> dependencies);
	NativeStatisticsSnapshot(StatisticsVersion version, GroupId group, FrozenInput &&input, SearchBudget &budget,
	                         GroupPropertyVersion group_version, vector<NativeStatisticsDependency> dependencies);
	const StatisticsVersion version;
	const GroupId group;
	const GroupPropertyVersion group_version;
	const vector<NativeStatisticsDependency> dependencies;
	const StatisticsSource source;
	const optional_idx rows;
	const idx_t estimated_rows;
	const CardinalityValue cardinality;
	const optional_idx max_cardinality;
	const double width_bytes;
	const bool has_variable_width;
	const vector<ColumnBinding> bindings;
	const vector<string> column_metadata;
	bool operator==(const NativeStatisticsSnapshot &other) const;
	hash_t HashValue() const {
		return hash;
	}
	bool HasCurrentGroup(const Memo &memo, SearchBudget &budget) const;
	//! Check the original group bindings and types, including permutations after a Memo merge.
	void ValidateLayout(const Memo &memo, SearchBudget &budget, const string &role = "CBO") const;
	NativeStatisticsView CopyStatistics(SearchBudget &budget) const;
	//! Keep frozen native column metadata and detach the mutable relational roles.
	NativeStatisticsView CopyDerivationInput(SearchBudget &budget) const;
	NativeStatisticsView CopyDerivationInput(const MemoSlotMapping &mapping,
	                                         const vector<ColumnBinding> &output_bindings, SearchBudget &budget) const;
	NativeStatisticsView CopyDerivationInput(const vector<idx_t> &mapping, const vector<ColumnBinding> &output_bindings,
	                                         SearchBudget &budget) const;
	RelationStats CopyRelationStatistics(const MemoSlotMapping &mapping, const vector<ColumnBinding> &output_bindings,
	                                     SearchBudget &budget) const;
	const vector<NativeColumnStatistics> &GetColumns() const {
		return statistics.columns;
	}
	const vector<CardinalityValue> &GetGroupingSetRows() const;
	CardinalityValue GetCardinalityForCost() const;
	idx_t GetCardinalityForPlan() const;

private:
	hash_t ComputeHash() const;
	const hash_t hash;
};

//! Read-only query-local columns in the input group's original slot order.
class NativeStatisticsColumns {
public:
	explicit NativeStatisticsColumns(const shared_ptr<const NativeStatisticsSnapshot> &representative);
	NativeStatisticsColumns(const shared_ptr<const NativeStatisticsSnapshot> &selected, MemoSlotMapping mapping,
	                        bool unknown_rows);

	idx_t GetColumnCount() const {
		return columns->size();
	}
	const NativeColumnStatistics &GetColumn(idx_t slot) const {
		return columns->at(mapping ? mapping->GetTarget(slot) : slot);
	}

	const idx_t estimated_rows;
	const optional_idx rows;
	const optional_idx max_cardinality;

private:
	friend class NativeStatisticsProvider;
	NativeStatisticsColumns(shared_ptr<const vector<NativeColumnStatistics>> columns, MemoSlotMapping mapping,
	                        idx_t estimated_rows, bool unknown_rows, optional_idx max_cardinality);

	shared_ptr<const vector<NativeColumnStatistics>> columns;
	optional<MemoSlotMapping> mapping;
};

struct NativeStatisticsScope {
	//! Visible column domains; local rows still come from the selected children.
	shared_ptr<const NativeStatisticsSnapshot> statistics;
	idx_t depth;
};

struct NativeCTEStatistics {
	TableIndex cte;
	shared_ptr<const NativeStatisticsSnapshot> statistics;
};

//! Query-owned identities and coordinates read by a statistics-dependent transformation.
class NativeStatisticsDependencies {
public:
	idx_t GetIdentity() const {
		return identity;
	}

private:
	friend class NativeStatisticsProvider;
	idx_t session = DConstants::INVALID_INDEX;
	idx_t identity = DConstants::INVALID_INDEX;
	hash_t hash = 0;
	vector<idx_t> key;
	pair<GroupId, idx_t> last_group;
	pair<GroupExpressionId, idx_t> last_expression;
	vector<GroupId> auxiliary;
	mutable bool alive = true;
};

//! Synchronous query-scoped estimates. No cross-query cache or mutable Memo payload access.
class NativeStatisticsProvider {
public:
	NativeStatisticsProvider(ClientContext &context, const Memo &memo, SearchBudget &budget,
	                         idx_t parameter_version = 0, optional_ptr<bool> repeated_table = nullptr);
	~NativeStatisticsProvider();
	NativeStatisticsProvider(const NativeStatisticsProvider &) = delete;
	NativeStatisticsProvider &operator=(const NativeStatisticsProvider &) = delete;
	StatisticsVersion GetVersion();
	shared_ptr<const NativeStatisticsDependencies> GetDependencies(GroupId group);
	optional<bool> DependenciesAreLive(const NativeStatisticsDependencies &dependencies);
	void ValidateSession(const ClientContext &context, const Memo &memo, const SearchBudget &budget) const;
	shared_ptr<const NativeStatisticsSnapshot> CreateSnapshot(GroupId group, const NativeStatisticsView &view,
	                                                          SearchBudget &snapshot_budget);
	bool HasProducers() {
		CheckCurrent();
		return !producer_owners.empty();
	}
	bool HasRecursiveCTE() {
		CheckCurrent();
		return has_recursive_cte;
	}
	//! A disengaged result keeps the whole scope. An invalid index means no CTE is read.
	optional<TableIndex> GetSingleCTEReader(GroupId group);
	optional<GroupExpressionId> GetUniqueCTEDefinition(GroupExpressionId consumer);
	bool IsRecursiveCTEReference(GroupExpressionId consumer);
	GroupId GetCTEProducerGroup(GroupExpressionId consumer);
	const vector<TableIndex> &GetDelimScans(GroupExpressionId owner);
	NativeStatisticsView GetGroupStatistics(GroupId group);
	NativeStatisticsColumns GetGroupColumns(GroupId group);
	RelationStats CopyGroupRelation(GroupId group);
	shared_ptr<const NativeStatisticsSnapshot> GetGroupStatisticsSnapshot(GroupId group);
	shared_ptr<const NativeStatisticsSnapshot> GetPlanStatisticsSnapshot(
	    GroupExpressionId expression, GroupId group, const vector<shared_ptr<const NativeStatisticsSnapshot>> &children,
	    const vector<NativeStatisticsScope> &outer = {}, const vector<NativeCTEStatistics> &ctes = {});
	NativeStatisticsEstimate GetExpressionEstimate(GroupExpressionId expression);
	NativeStatisticsView GetExpressionStatistics(GroupExpressionId expression);
	NativeStatisticsView GetPlanStatistics(GroupExpressionId expression,
	                                       const vector<shared_ptr<const NativeStatisticsSnapshot>> &children,
	                                       const vector<NativeStatisticsScope> &outer = {},
	                                       const vector<NativeCTEStatistics> &ctes = {});
	bool HasConstantOrderPrefix(const Memo &expected_memo, GroupExpressionId expression, idx_t count);

private:
	friend class NativeRuleSearch;
	bool AppendAuxiliaryDependencies(const NativeStatisticsDependencies &proof,
	                                 map<idx_t, GroupPropertyVersion> &dependencies, optional_idx &next);
	struct ProducerSource {
		GroupId group;
		vector<GroupExpressionId> definitions;
	};
	struct CachedStatistics;
	struct DependencyBuild;
	struct DependencyEntry {
		shared_ptr<const NativeStatisticsDependencies> dependencies;
		GroupPropertyVersion root_version;
		idx_t checked_epoch;
		vector<NativeStatisticsDependency> auxiliary;
		vector<pair<GroupExpressionId, ProducerSource>> consumers;
		struct ValidationProgress {
			idx_t epoch = DConstants::INVALID_INDEX;
			idx_t next = 0;
		} validation;
	};
	optional<bool> ValidateDependencyEntry(DependencyEntry &entry, idx_t epoch);
	bool BuildDependencies(DependencyBuild &build);
	optional_ptr<const NativeStatisticsView> FindCurrentStatistics(GroupExpressionId expression, idx_t depth);
	bool IsCurrent(const CachedStatistics &entry, idx_t depth);
	shared_ptr<CachedStatistics> BeginStatistics(GroupExpressionId expression);
	void AddDependency(CachedStatistics &entry, GroupId group, bool auxiliary = false);
	struct CatalogVersion {
		reference<Catalog> catalog;
		optional_idx version;
	};
	void CheckCurrent();
	optional<TableIndex> FindSingleCTEReader(GroupId group, idx_t depth);
	NativeStatisticsView DeriveExpression(GroupExpressionId expression, idx_t depth,
	                                      vector<NativeStatisticsView> children = {},
	                                      optional_ptr<const vector<NativeStatisticsScope>> outer = nullptr);
	NativeStatisticsView DeriveGroup(GroupId group, idx_t depth);
	void CaptureSources(optional_ptr<bool> repeated_table = nullptr);
	bool SourcesAreCurrent();
	struct ProducerOwner {
		GroupId group;
		idx_t group_identity;
		idx_t owner_identity;
	};
	vector<NativeStatisticsDependency> CaptureDependencies(GroupId group);

private:
	ClientContext &context;
	const Memo &memo;
	SearchBudget &budget;
	StatisticsVersion version;
	idx_t logical_epoch = 0;
	idx_t source_generation = 0;
	idx_t sources_version = DConstants::INVALID_INDEX;
	vector<ProducerOwner> producer_owners;
	vector<CatalogVersion> catalogs;
	bool has_recursive_cte = false;
	idx_t reader_revision = 0;
	unordered_map<idx_t, optional<TableIndex>> cte_readers;
	unordered_map<idx_t, ProducerSource> consumer_sources;
	unordered_map<idx_t, vector<TableIndex>> delim_consumers;
	idx_t next_dependency_identity = 0;
	unordered_map<idx_t, DependencyEntry> dependency_cache;
	unordered_map<idx_t, unique_ptr<DependencyBuild>> dependency_builds;
	unordered_map<hash_t, vector<shared_ptr<const NativeStatisticsDependencies>>> dependency_index;
	unordered_map<idx_t, shared_ptr<const CachedStatistics>> cache;
	unordered_map<idx_t, shared_ptr<const NativeStatisticsSnapshot>> group_statistics;
};

} // namespace duckdb
