#pragma once

#include "duckdb/optimizer/cbo/xforms/rule_registry.hpp"

namespace duckdb {

//! Only for checks whose result stays valid until the suspended binding is released.
template <class CHECK>
bool CheckNativeBinding(NativeRuleContext &context, CHECK check) {
	const bool legal = check(context);
	if (context.resume_legal) {
		if (legal) {
			// Dispatch can still yield after the last check.
			*context.resume_legal = [](NativeRuleContext &) {
				return true;
			};
		} else if (context.budget.IsExhausted()) {
			*context.resume_legal = std::move(check);
		}
	}
	return legal;
}

//! One synchronous rewrite between resumable copy and capture of frozen inputs.
using FrozenFragmentRewrite = bool (*)(Optimizer &, unique_ptr<LogicalOperator> &);
NativeCandidateEmitter::Generator CreateFrozenFragmentGenerator(FrozenFragmentRewrite rewrite, idx_t maximum_nodes,
                                                                idx_t maximum_depth);

bool MatchesAggregateDomain(const LogicalOperator &op, bool demand_left);
bool MatchesGroupedJoinLayout(const LogicalOperator &op);
void RegisterNativeRowNumberRules(NativeRuleRegistry &registry);
vector<RuleId> RegisterNativeAggregateRules(NativeRuleRegistry &registry);
void RegisterNativeCommonSubExpressionRules(NativeRuleRegistry &registry);
void RegisterNativeSetOperationRules(NativeRuleRegistry &registry);
NativeRuleDefinition CreateNativeJoinRule();
NativeRuleDefinition CreateJoinOrientationRule();
void RegisterNativeJoinRules(NativeRuleRegistry &registry);
void RegisterNativeFilteringJoinRules(NativeRuleRegistry &registry);
NativeRuleDefinition CreateLateMaterializationRule(LogicalOperatorType type);
void RegisterNativeTopNRules(NativeRuleRegistry &registry);
void RegisterNativeLimitRules(NativeRuleRegistry &registry);
void RegisterNativeScanRules(NativeRuleRegistry &registry);
void RegisterNativeFilterRules(NativeRuleRegistry &registry);
void RegisterNativeCompressionRules(NativeRuleRegistry &registry);
void RegisterNativePartitionedExecutionRules(NativeRuleRegistry &registry);

} // namespace duckdb
