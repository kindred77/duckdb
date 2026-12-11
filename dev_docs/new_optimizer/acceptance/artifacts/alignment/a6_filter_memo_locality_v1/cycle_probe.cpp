#include "duckdb.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include <iostream>
using namespace duckdb;
int main() {
 DuckDB db(nullptr); Connection con(db);
 auto setup=con.Query("SET threads=1; CREATE TABLE t(x INTEGER,s VARCHAR,keep BOOLEAN); INSERT INTO t VALUES "
 "(1,'a',true),(1,'a',false),(2,'b',true),(NULL,'b',true),(3,NULL,false),(NULL,NULL,true),(2,'a',NULL)");
 if(setup->HasError()){std::cerr<<setup->GetError();return 2;}
 con.BeginTransaction(); Parser parser(*con.context);
 parser.ParseQuery("SELECT count(DISTINCT x) FILTER(WHERE keep),count(DISTINCT x) FILTER(WHERE NOT keep),"
 "count(DISTINCT x) FILTER(WHERE keep IS NULL) FROM t");
 Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));
 Optimizer optimizer(*planner.binder,*con.context);SearchBudget budget(*con.context,300000);
 auto plan=NativeRuleAdapter::NormalizeInput(optimizer,std::move(planner.plan),budget);
 Memo memo;auto root=memo.InsertLogicalPlan(std::move(plan));NativeRuleRegistry registry;
 RegisterNativeRowNumberRules(registry);RegisterNativeAggregateRules(registry);RegisterNativeSetOperationRules(registry);
 RegisterNativeJoinRules(registry);RegisterNativeTopNRules(registry);RegisterNativeScanRules(registry);
 RegisterNativeFilterRules(registry);RegisterNativeCompressionRules(registry);RegisterNativePartitionedExecutionRules(registry);
 NativeRuleSearch rules(optimizer,memo,budget,registry);
 try {auto status=rules.Explore(root);std::cout<<"STATUS "<<int(status)<<" WORK "<<budget.GetConsumedWork()<<"\n";}
 catch(const Exception &ex){
 std::cout<<ex.what()<<"\n";
 for(auto &t:rules.GetRuleTriggers())std::cout<<"trigger "<<t.rule.index<<":"<<t.expression.index<<" group "<<t.group.index<<" candidates "<<t.candidates<<"\n";
 for(idx_t i=0;i<memo.GetExpressionCount();i++){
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
