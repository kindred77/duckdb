#pragma once
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include <map>
#include <array>
#include <iostream>
using namespace duckdb;
struct RuleProfile { idx_t calls[2]{}; std::array<idx_t,6> work[2]{}; };
inline std::map<string,RuleProfile> rule_profiles;
struct RuleProfileScope {
 SearchBudget &budget; RuleProfile &profile;idx_t phase; std::array<idx_t,6> before{};
 RuleProfileScope(SearchBudget &b,const string &n,idx_t p):budget(b),profile(rule_profiles[n]),phase(p){profile.calls[p]++; for(idx_t i=0;i<6;i++)before[i]=budget.GetConsumedWork(SearchWork(i));}
 ~RuleProfileScope(){for(idx_t i=0;i<6;i++)profile.work[phase][i]+=budget.GetConsumedWork(SearchWork(i))-before[i];}
};
inline RuleId RegisterProfiledRule(NativeRuleRegistry &registry,NativeRuleDefinition rule){
 auto legal=rule.legal;auto generate=rule.generate;auto name=rule.name;
 rule.legal=[legal,name](const MemoBinding &b,NativeRuleContext &c){RuleProfileScope scope(c.budget,name,0);return legal(b,c);};
 rule.generate=[generate,name](const MemoBinding &b,NativeRuleContext &c,NativeCandidateEmitter &e){RuleProfileScope scope(c.budget,name,1);generate(b,c,e);};
 return registry.RegisterRule(std::move(rule));
}
namespace duckdb {
void RegisterProfileFilterRules(NativeRuleRegistry &);
void RegisterProfilePartitionRules(NativeRuleRegistry &);
void RegisterProfileCompressionRules(NativeRuleRegistry &);
}
