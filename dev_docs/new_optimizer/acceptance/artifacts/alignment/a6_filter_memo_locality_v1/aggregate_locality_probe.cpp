#include "duckdb.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include <iostream>
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/optimizer/cbo/search_engine.hpp"
using namespace duckdb;
int main() {
 DuckDB db(nullptr); Connection con(db);
 auto setup=con.Query("SET threads=1; CREATE TABLE aggregate_common(k INTEGER,v INTEGER,w INTEGER,s VARCHAR); INSERT INTO aggregate_common VALUES (1,10,1,'A'),(1,10,2,'a'),(2,20,2,'B'),(NULL,NULL,3,NULL),(2,30,NULL,'b')");
 if(setup->HasError()){std::cerr<<setup->GetError();return 2;}
 con.BeginTransaction(); Parser parser(*con.context);
 parser.ParseQuery("SELECT k FROM (SELECT k,avg(v) AS unused FROM aggregate_common GROUP BY k HAVING count(*)>1) WHERE k>=2");
 Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));
 Optimizer optimizer(*planner.binder,*con.context);SearchBudget budget(*con.context,10000000);
 auto plan=std::move(planner.plan); AggregateFunctionRewriter functions(optimizer); functions.Optimize(plan); plan->ResolveOperatorTypes();
 Memo memo;auto root=memo.InsertLogicalPlan(std::move(plan));NativeRuleRegistry registry;
 RegisterNativeRowNumberRules(registry);RegisterNativeAggregateRules(registry);RegisterNativeSetOperationRules(registry);
 RegisterNativeJoinRules(registry);RegisterNativeTopNRules(registry);RegisterNativeScanRules(registry);
 RegisterNativeFilterRules(registry);RegisterNativeCompressionRules(registry);RegisterNativePartitionedExecutionRules(registry);
 NativeRuleSearch rules(optimizer,memo,budget,registry);
 const char *phase="rules";
 try {auto status=rules.Explore();std::cout<<"RULE_STATUS "<<int(status)<<" WORK "<<budget.GetConsumedWork()<<" GROUPS "<<memo.GetGroupCount()<<" EXPRESSIONS "<<memo.GetExpressionCount()<<std::endl;
 phase="costing"; NativeStatisticsProvider statistics(*con.context,memo,budget); NativePhysicalCandidateProvider provider(*con.context,memo,statistics); SearchEngine engine(memo,statistics,budget,provider,false); RequiredProperties required;required.columns=provider.GetOutputColumns(root,budget);auto selected=engine.Optimize(root,required);std::cout<<"COST_STATUS "<<int(selected.outcome)<<std::endl;}
 catch(const Exception &ex){
 std::cout<<"PHASE "<<phase<<" WORK "<<budget.GetConsumedWork()<<" GROUPS "<<memo.GetGroupCount()<<" EXPRESSIONS "<<memo.GetExpressionCount()<<"\n"<<ex.what()<<"\n";
 vector<idx_t> calls(registry.GetRuleCount(),0),emissions(registry.GetRuleCount(),0);
 for(auto &t:rules.GetRuleTriggers()){calls[t.rule.index]++;emissions[t.rule.index]+=t.candidates;}
 for(idx_t i=0;i<calls.size();i++) std::cout<<"rule "<<i<<" calls "<<calls[i]<<" emissions "<<emissions[i]<<"\n";
 for(idx_t i=memo.GetExpressionCount()>45?memo.GetExpressionCount()-45:0;i<memo.GetExpressionCount();i++){
  auto id=GroupExpressionId(i);if(!memo.IsLogicalExpression(id))continue;
  const auto &op=memo.GetOperatorSnapshot(id).GetOperator();
  std::cout<<"expr "<<i<<" group "<<memo.GetExpressionGroup(id).index<<" canonical "<<memo.ResolveGroup(memo.GetExpressionGroup(id)).index<<" "<<op.GetName()<<" children";
  for(auto c:memo.GetChildGroups(id))std::cout<<" "<<c.index<<"/"<<memo.ResolveGroup(c).index;
  std::cout<<" values ";LogicalOperatorVisitor::EnumerateExpressions(op,[&](const unique_ptr<Expression> *v){std::cout<<(*v)->ToString()<<";";});std::cout<<"\n";
 }
 return 1;
 }
 con.Rollback();return 0;
}
