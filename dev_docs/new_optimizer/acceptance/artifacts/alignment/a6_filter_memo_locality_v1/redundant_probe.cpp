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
 auto setup=con.Query("SET threads=1; CREATE TABLE closure_l(k INTEGER); INSERT INTO closure_l VALUES (1),(8),(8),(9),(NULL)");
 if(setup->HasError()){std::cerr<<setup->GetError();return 2;}
 con.BeginTransaction(); Parser parser(*con.context);
 parser.ParseQuery("SELECT k FROM (SELECT k FROM closure_l WHERE k<10) q WHERE k<20");
 Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));
 Optimizer optimizer(*planner.binder,*con.context);SearchBudget budget(*con.context,300000);
 auto plan=std::move(planner.plan);
 Memo memo;auto root=memo.InsertLogicalPlan(std::move(plan));NativeRuleRegistry registry;
 RegisterNativeFilterRules(registry);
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
