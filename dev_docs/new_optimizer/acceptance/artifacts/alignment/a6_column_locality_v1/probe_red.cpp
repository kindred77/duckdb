#include "duckdb.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_cast_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include <iostream>
#include <stdexcept>
using namespace duckdb;
static void Check(bool value, const char *message) { if (!value) throw std::runtime_error(message); }
int main() {
 try {
  DuckDB db(nullptr); Connection con(db);
  auto setup=con.Query("CREATE TABLE local_columns(x INTEGER,y INTEGER); INSERT INTO local_columns VALUES (1,2),(2,3),(NULL,4),(4,0)");
  Check(!setup->HasError(), "setup"); con.BeginTransaction();
  Parser parser(*con.context); parser.ParseQuery("SELECT x FROM (SELECT x,y FROM local_columns WHERE y>0) q WHERE x>0");
  Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));
  Memo memo;auto root=memo.InsertLogicalPlan(std::move(planner.plan));
  auto head=memo.GetRepresentativeExpressionId(root);
  std::cout << memo.CopyRepresentativePlan(root)->ToString() << std::endl;
  auto filter=memo.GetRepresentativeExpressionId(memo.GetChildGroups(head)[0]);
  Check(memo.GetOperatorSnapshot(filter).GetOperator().type==LogicalOperatorType::LOGICAL_FILTER,"outer filter");
  auto inner_group=memo.GetChildGroups(filter)[0];auto inner=memo.GetRepresentativeExpressionId(inner_group);
  Check(memo.GetOperatorSnapshot(inner).GetOperator().type==LogicalOperatorType::LOGICAL_PROJECTION,"inner projection");
  for(idx_t i=1;i<=8;i++) {
   auto node=memo.GetOperatorSnapshot(inner).CopyOperatorWithoutChildren();
   auto value=node->expressions[0]->Copy();
   for(idx_t j=0;j<i;j++) {
    value=BoundCastExpression::AddCastToType(*con.context,std::move(value),LogicalType::BIGINT);
    value=BoundCastExpression::AddCastToType(*con.context,std::move(value),LogicalType::INTEGER);
   }
   node->expressions[0]=std::move(value);
   node->children.push_back(memo.CopyRepresentativePlan(memo.GetChildGroups(inner)[0]));
   node->ResolveOperatorTypes();
   memo.InsertEquivalentExpression(inner_group,NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot,memo.GetChildGroups(inner));
  }
  Check(memo.GetLogicalGroupExpressions(inner_group).size()==9,"distinct real cast alternatives");
  Optimizer optimizer(*planner.binder,*con.context);SearchBudget budget(*con.context,100000);
  NativeRuleRegistry registry;RegisterNativeFilterRules(registry);NativeRuleSearch rules(optimizer,memo,budget,registry);
  auto result=rules.ApplyRule(head,RuleId(1));
  idx_t generated=0;for(auto &trigger:rules.GetRuleTriggers()) generated+=trigger.legal;
  std::cout << "LOCALITY outcome=" << idx_t(result) << " generated=" << generated << " candidates=" << rules.GetCandidateRecords().size() << " work=" << budget.GetConsumedWork() << std::endl;
  Check(result==NativeRuleResult::COMPLETED,"rule completion");
  Check(generated==1,"deep independent alternatives must not multiply parent column analysis");
  Check(rules.GetCandidateRecords().size()==1,"one parent column candidate");
  con.Rollback();return 0;
 } catch(std::exception &e) { std::cerr<<e.what()<<std::endl;return 1; }
}
