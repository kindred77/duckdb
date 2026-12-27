#pragma once
#include "duckdb/optimizer/cbo/engine/selection_catalog.hpp"
#include "duckdb/optimizer/cbo/xforms/implementation_offers.hpp"
#include "../metadata/cost_metadata.hpp"
#include "../translate/selected_layouts.hpp"

namespace duckdb {
class NativeRuleRegistry;
namespace cbo {

//! A single search observes one policy snapshot and invalidates derived facts on Memo edits.
struct SearchSnapshot {
	const NativeRuleRegistry &registry;
	ClientContext &context;
	const Memo &memo;
	NativeStatisticsProvider &statistics;
	using MemoVersion = pair<idx_t, idx_t>;

	const OperatorOffer operator_offer = GetOperatorOffer(context);
	mutable cbo::SelectedLayouts selected_layouts;
	string default_collation;
	idx_t perfect_hash_threshold;
	bool enable_optimizer;
	bool statistics_enabled;
	bool preserve_insertion_order;
	bool cache_operators;
	bool sample_pushdown_enabled;
	bool force_external;
	bool verify_parallelism;
	idx_t native_threads;
	cbo::SourceStatistics sources;
	cbo::CostMetadata metadata;

	MemoVersion GetMemoVersion() const {
		return {memo.GetVersion(), memo.GetRevision()};
	}

	SearchSnapshot(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
	               const NativeRuleRegistry &registry_p);
	idx_t GetVersion() const;

private:
	mutable optional_idx settings_version;
	mutable MemoVersion observed_memo_version;
	mutable idx_t provider_version;
};

} // namespace cbo
} // namespace duckdb
