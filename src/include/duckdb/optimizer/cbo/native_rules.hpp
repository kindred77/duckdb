#pragma once

#include "duckdb/optimizer/cbo/rule_registry.hpp"

namespace duckdb {

void RegisterNativeAggregateRules(NativeRuleRegistry &registry);
void RegisterNativeJoinRules(NativeRuleRegistry &registry);

} // namespace duckdb
