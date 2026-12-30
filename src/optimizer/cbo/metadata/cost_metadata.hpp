#pragma once

#include "source_statistics.hpp"
#include "duckdb/common/map.hpp"
#include "duckdb/optimizer/cbo/search/binding_prefix_index.hpp"
#include "duckdb/optimizer/statistics_propagator.hpp"
#include "duckdb/planner/column_binding_map.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"

namespace duckdb {
namespace cbo {
struct InputSlots {
	BindingPrefixIndex index;

	optional_idx Find(const NativeOperatorSnapshot &snapshot, idx_t child, ColumnBinding binding,
	                  NativeCandidateWork &work) {
		return index.Find(snapshot.GetChildOutputBindings().at(child), binding, [&]() { work.Step(); });
	}

	idx_t Require(const NativeOperatorSnapshot &snapshot, idx_t child, ColumnBinding binding,
	              NativeCandidateWork &work) {
		auto slot = Find(snapshot, child, binding, work);
		work.Step();
		if (!slot.IsValid()) {
			throw InternalException("Native physical candidate lost its input binding");
		}
		return slot.GetIndex();
	}

	optional_idx Resolve(const NativeOperatorSnapshot &snapshot, const Expression &key, NativeCandidateWork &work) {
		if (key.GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF ||
		    key.Cast<BoundColumnRefExpression>().Depth()) {
			work.Step();
			return {};
		}
		return Require(snapshot, 0, key.Cast<BoundColumnRefExpression>().Binding(), work);
	}
};

struct FunctionMetadataProgress {
	idx_t implementation = 0;
	StatisticsVersion statistics {};
	unique_ptr<LogicalOperator> node;
	Memo::SlotMappingProgress mapping;
	vector<ColumnBinding> bindings;
	vector<LogicalType> types;
	column_binding_map_t<unique_ptr<BaseStatistics>> columns;
	unique_ptr<StatisticsPropagator> propagator;
	unique_ptr<StatisticsPropagator::OperatorProgress> progress;
	bool propagated = false;
	bool checked = false;
	idx_t output = 0;
};

optional_ptr<const CTEPlanInput> ResolveCTEInput(const Memo &memo, NativeStatisticsProvider &statistics,
                                                 const CostContext &consumer, idx_t version);
struct NativeMemoryLimits {
	explicit NativeMemoryLimits(ClientContext &context);
	void Validate(ClientContext &context) const;

	idx_t global;
	idx_t per_operator;
};

struct AggregateRequestEstimate {
	StatisticsVersion statistics;
	SearchEnvironment environment;
	shared_ptr<const NativeStatisticsSnapshot> input;
	CostInput cost;
	shared_ptr<const FamilyParameters> parameters;
};

struct CostMetadata {
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	SourceStatistics &sources;
	bool force_external;
	bool case_filter_enabled;
	bool common_subexpressions_enabled;
	bool distinct_rewrite_enabled;
	bool grouping_sets_enabled;
	optional<vector<column_t>> PartitionColumns(const CostContext &input, const vector<idx_t> &columns,
	                                            SearchBudget &budget);
	mutable unordered_map<idx_t, vector<vector<idx_t>>> unique_sets_cache;
	mutable map<pair<idx_t, CostOperation>, AggregateRequestEstimate> aggregate_requests;
	vector<vector<idx_t>> UniqueSets(GroupId group, NativeCandidateWork &work);
	optional_ptr<const CTEPlanInput> CTEBinding(const CostContext &consumer) const;
	std::function<idx_t()> GetVersion;
	const NativeMemoryLimits memory {context};

	const NativeStatisticsSnapshot &SelectedFunctionInput(GroupId child, const CostContext &selected);

	NativeStatisticsColumns GetFunctionInputColumns(GroupExpressionId expression, NativeCandidateWork &work,
	                                                optional_ptr<const CostContext> selected_input,
	                                                optional_ptr<Memo::SlotMappingProgress> progress = nullptr,
	                                                idx_t child_index = 0);

	RelationStats FunctionInputRelation(GroupExpressionId expression, NativeCandidateWork &work,
	                                    optional_ptr<const CostContext> selected_input, idx_t child_index,
	                                    optional_ptr<Memo::SlotMappingProgress> progress = nullptr);

	unique_ptr<LogicalOperator> PrepareFunctionMetadata(GroupExpressionId expression, NativeCandidateWork &work,
	                                                    optional_ptr<const CostContext> selected_input,
	                                                    optional<NativeStatisticsColumns> &child_columns,
	                                                    optional_ptr<FunctionMetadataProgress> resume = nullptr);
};
} // namespace cbo
} // namespace duckdb
