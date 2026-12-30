#include "search_snapshot.hpp"
#include "duckdb/parallel/task_scheduler.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/settings.hpp"

#include <atomic>
namespace duckdb {
namespace cbo {

static idx_t NextSearchVersion() {
	static std::atomic<idx_t> next {1};
	return next.fetch_add(1);
}
SearchSnapshot::SearchSnapshot(ClientContext &context, const Memo &memo, NativeStatisticsProvider &statistics,
                               const NativeRuleRegistry &registry_p)
    : registry(registry_p), context(context), memo(memo), statistics(statistics),
      default_collation(Settings::Get<DefaultCollationSetting>(context)),
      perfect_hash_threshold(Settings::Get<PerfectHtThresholdSetting>(context)),
      enable_optimizer(Settings::Get<EnableOptimizerSetting>(context)),
      statistics_enabled(!Optimizer::OptimizerDisabled(context, OptimizerType::STATISTICS_PROPAGATION)),
      preserve_insertion_order(Settings::Get<PreserveInsertionOrderSetting>(context)),
      cache_operators(Settings::Get<EnableCachingOperatorsSetting>(context)),
      sample_pushdown_enabled(!Optimizer::OptimizerDisabled(context, OptimizerType::SAMPLING_PUSHDOWN)),
      force_external(Settings::Get<DebugForceExternalSetting>(context)),
      verify_parallelism(ClientConfig::GetConfig(context).verify_parallelism),
      native_threads(TaskScheduler::GetScheduler(context).NumberOfThreads()),
      sources(context, native_threads, verify_parallelism, statistics_enabled),
      metadata {context,
                memo,
                statistics,
                sources,
                force_external,
                !Optimizer::OptimizerDisabled(context, OptimizerType::CASE_TO_FILTER_AGGREGATE),
                !Optimizer::OptimizerDisabled(context, OptimizerType::COMMON_SUBEXPRESSIONS),
                !Optimizer::OptimizerDisabled(context, OptimizerType::DISTINCT_AGGREGATE_REWRITE),
                !Optimizer::OptimizerDisabled(context, OptimizerType::GROUPING_SETS),
                {},
                {},
                [this]() {
	                return GetVersion();
                }},
      observed_memo_version(GetMemoVersion()), provider_version(NextSearchVersion()) {
}

// Local overrides have no version, so always validate their effective values.
static optional_idx GlobalPolicyVersion(const ClientConfig &client, const DBConfig &config) {
#ifndef __MINGW32__
	auto &local = client.user_settings;
	if (!local.IsSet(EnableCachingOperatorsSetting::SettingIndex) &&
	    !local.IsSet(PreserveInsertionOrderSetting::SettingIndex) &&
	    !local.IsSet(EnableOptimizerSetting::SettingIndex) && !local.IsSet(DefaultCollationSetting::SettingIndex) &&
	    !local.IsSet(PerfectHtThresholdSetting::SettingIndex) &&
	    !local.IsSet(DebugForceExternalSetting::SettingIndex)) {
		return config.user_settings.GetSettings().version;
	}
#endif
	return {};
}

idx_t SearchSnapshot::GetVersion() const {
	metadata.memory.Validate(context);
	if (TaskScheduler::GetScheduler(context).NumberOfThreads() != native_threads ||
	    ClientConfig::GetConfig(context).verify_parallelism != verify_parallelism) {
		throw InternalException("Native thread policy changed during planning");
	}
	auto &config = DBConfig::GetConfig(context);
	const auto version = GlobalPolicyVersion(ClientConfig::GetConfig(context), config);
	if (!version.IsValid() || version != settings_version) {
		if (Settings::Get<EnableCachingOperatorsSetting>(context) != cache_operators) {
			throw InternalException("Native operator caching policy changed during planning");
		}
		if (Settings::Get<PreserveInsertionOrderSetting>(context) != preserve_insertion_order) {
			throw InternalException("Native physical source order policy changed during planning");
		}
		if (Settings::Get<EnableOptimizerSetting>(context) != enable_optimizer) {
			throw InternalException("Native Window optimizer policy changed during planning");
		}
		if (Settings::Get<DefaultCollationSetting>(context) != default_collation) {
			throw InternalException("Native physical candidate collation changed during planning");
		}
		if (Settings::Get<PerfectHtThresholdSetting>(context) != perfect_hash_threshold) {
			throw InternalException("Native physical candidate perfect hash threshold changed during planning");
		}
		if (force_external != Settings::Get<DebugForceExternalSetting>(context)) {
			throw InternalException("Native external execution policy changed during planning");
		}
		settings_version = version;
	}
	if (statistics_enabled !=
	    (enable_optimizer && !config.IsOptimizerDisabled(OptimizerType::STATISTICS_PROPAGATION))) {
		throw InternalException("Native aggregate statistics policy changed during planning");
	}
	if (sample_pushdown_enabled !=
	    (enable_optimizer && !config.IsOptimizerDisabled(OptimizerType::SAMPLING_PUSHDOWN))) {
		throw InternalException("Native sampling pushdown policy changed during planning");
	}
	if (metadata.case_filter_enabled !=
	        (enable_optimizer && !config.IsOptimizerDisabled(OptimizerType::CASE_TO_FILTER_AGGREGATE)) ||
	    metadata.common_subexpressions_enabled !=
	        (enable_optimizer && !config.IsOptimizerDisabled(OptimizerType::COMMON_SUBEXPRESSIONS)) ||
	    metadata.distinct_rewrite_enabled !=
	        (enable_optimizer && !config.IsOptimizerDisabled(OptimizerType::DISTINCT_AGGREGATE_REWRITE)) ||
	    metadata.grouping_sets_enabled !=
	        (enable_optimizer && !config.IsOptimizerDisabled(OptimizerType::GROUPING_SETS))) {
		throw InternalException("Native aggregate update policy changed during planning");
	}
	if (observed_memo_version != GetMemoVersion()) {
		metadata.unique_sets_cache.clear();
		metadata.aggregate_requests.clear();

		selected_layouts.Clear();
		observed_memo_version = GetMemoVersion();
		provider_version = NextSearchVersion();
	}
	return provider_version;
}

} // namespace cbo
} // namespace duckdb
