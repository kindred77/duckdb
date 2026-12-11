#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_dummy_scan.hpp"
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include <iostream>
using namespace duckdb;
static unique_ptr<LogicalOperator> Constant(idx_t table) {
 vector<unique_ptr<Expression>> values;values.push_back(make_uniq<BoundConstantExpression>(Value::INTEGER(42)));
 auto node=make_uniq<LogicalProjection>(TableIndex(table),std::move(values));node->children.push_back(make_uniq<LogicalDummyScan>(TableIndex(0)));node->ResolveOperatorTypes();return std::move(node);
}
static unique_ptr<NativeOperatorSnapshot> Filter(idx_t table) {
 auto node=make_uniq<LogicalFilter>();node->expressions.push_back(make_uniq<BoundConstantExpression>(Value::BOOLEAN(true)));node->children.push_back(Constant(table));node->ResolveOperatorTypes();return NativeOperatorSnapshot::CaptureOperator(std::move(node)).snapshot;
}
int main() {
 idx_t failures=0;
 {
  Memo memo;auto left=memo.InsertLogicalPlan(Constant(10));auto right=memo.InsertLogicalPlan(Constant(11));memo.MergeGroups(left,right);
  auto base=memo.InsertGroupExpression(Filter(10),{left});auto first=memo.InsertGroupExpression(Filter(11),{right});auto version=memo.GetVersion();auto groups=memo.GetGroupCount();
  auto second=memo.InsertGroupExpression(Filter(11),{right});
  bool ok=first.expression==second.expression && first.group==second.group && memo.GetVersion()==version && memo.GetGroupCount()==groups;
  std::cout << "alias first=" << first.group.index << " second=" << second.group.index << " same_expression=" << (first.expression==second.expression) << " stable=" << ok << "\n"; failures+=!ok;
 }
 DuckDB db(nullptr);Connection con(db);auto init=con.Query("CREATE TABLE flag_inputs(x INTEGER,y INTEGER)");if(init->HasError())return 2;
 con.BeginTransaction();
 for(idx_t flag=0;flag<2;flag++) {
  Parser parser(*con.context);parser.ParseQuery("SELECT x,y FROM flag_inputs WHERE x>0");Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));
  while(planner.plan->type!=LogicalOperatorType::LOGICAL_FILTER){auto child=std::move(planner.plan->children[0]);planner.plan=std::move(child);}
  Memo memo;auto root=memo.InsertLogicalPlan(std::move(planner.plan));auto expression=memo.GetRepresentativeExpressionId(root);auto input=memo.GetChildGroups(expression)[0];auto source=memo.GetRepresentativeExpressionId(input);SearchBudget budget(*con.context,100000);
  MemoBinding binding {root,expression,memo.GetVersion(),{{input,source,memo.GetVersion(),{}}}};
  auto fragment=NativeRuleFragment::CopyBinding(memo,binding,budget,*planner.binder,64,64,true);if(!fragment)return 2;
  auto &get=fragment->GetPlan()->children[0]->Cast<LogicalGet>();
  if(flag==0)get.function.order_preservation_type=get.function.order_preservation_type==OrderPreservationType::NO_ORDER ? OrderPreservationType::FIXED_ORDER : OrderPreservationType::NO_ORDER;
  else get.function.parallelism=get.function.parallelism==TableFunctionParallelism::FORCE_SINGLE_THREADED ? TableFunctionParallelism::SELF_MANAGED_PARALLELISM : TableFunctionParallelism::FORCE_SINGLE_THREADED;
  auto candidate=fragment->CreateCandidatePlan();if(!candidate)return 2;auto inserted=memo.InsertEquivalentPlan(root,std::move(*candidate));if(!inserted)return 2;
  bool ok=memo.GetChildGroups(inserted->expression)[0]!=input;std::cout << "flag=" << flag << " change_retained=" << ok << "\n";failures+=!ok;
 }
 con.Rollback();std::cout << "failures=" << failures << "\n";return failures?1:0;
}
