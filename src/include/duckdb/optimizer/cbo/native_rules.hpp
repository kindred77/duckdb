#pragma once

#include "duckdb/optimizer/cbo/rule_registry.hpp"

namespace duckdb {

void RegisterNativeRowNumberRules(NativeRuleRegistry &registry);
void RegisterNativeAggregateRules(NativeRuleRegistry &registry);
void RegisterNativeCommonSubExpressionRules(NativeRuleRegistry &registry);
void RegisterNativeSetOperationRules(NativeRuleRegistry &registry);
NativeRuleDefinition CreateNativeJoinRule();
void RegisterNativeJoinRules(NativeRuleRegistry &registry);
void RegisterNativeTopNRules(NativeRuleRegistry &registry);
void RegisterNativeScanRules(NativeRuleRegistry &registry);
void RegisterNativeFilterRules(NativeRuleRegistry &registry);
void RegisterNativeCompressionRules(NativeRuleRegistry &registry);
void RegisterNativePartitionedExecutionRules(NativeRuleRegistry &registry);

} // namespace duckdb
