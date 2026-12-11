#include "duckdb.hpp"
#include "duckdb/optimizer/cbo/native_rule_fragment.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/filter/expression_filter.hpp"
#include <iostream>
#include <stdexcept>
using namespace duckdb;
int main() {
 try {
  DuckDB db(nullptr); Connection con(db);
  auto result=con.Query("CREATE TABLE scan_variants(x INTEGER,y INTEGER)");
  if(result->HasError()) throw std::runtime_error(result->GetError());
  con.BeginTransaction(); Parser parser(*con.context); parser.ParseQuery("SELECT x,y FROM scan_variants WHERE x>0");
  Planner planner(*con.context); planner.CreatePlan(std::move(parser.statements[0]));
  while(planner.plan->type!=LogicalOperatorType::LOGICAL_FILTER) { auto child=std::move(planner.plan->children[0]);planner.plan=std::move(child); }
  Memo memo; auto root=memo.InsertLogicalPlan(std::move(planner.plan));auto expression=memo.GetRepresentativeExpressionId(root);
  auto input=memo.GetChildGroups(expression)[0];auto source=memo.GetRepresentativeExpressionId(input);
  SearchBudget budget(*con.context,100000);GroupId previous;
  for(idx_t repeat=0;repeat<2;repeat++) {
   MemoBinding binding {root,expression,memo.GetVersion(),{{input,source,memo.GetVersion(),{}}}};
   auto fragment=NativeRuleFragment::CopyBinding(memo,binding,budget,*planner.binder,64,64,true);
   if(!fragment) throw std::runtime_error("fragment unavailable");
   auto &get=fragment->GetPlan()->children[0]->Cast<LogicalGet>();
   get.table_filters.PushFilter(ProjectionIndex(0),ExpressionFilter::CreateComparisonFilter(ExpressionType::COMPARE_GREATERTHAN,Value::INTEGER(0)));
   auto candidate=fragment->CreateCandidatePlan();if(!candidate) throw std::runtime_error("candidate unavailable");
   auto insertion=memo.InsertEquivalentPlan(root,std::move(*candidate));if(!insertion)throw std::runtime_error("insertion unavailable");
   auto actual=memo.GetChildGroups(insertion->expression)[0];
   std::cout << "repeat=" << repeat << " input=" << actual.index << " groups=" << memo.GetGroupCount() << "\n";
   if(repeat && actual!=previous)throw std::runtime_error("Identical frozen scan rewrite was registered twice");
   previous=actual;
  }
  con.Rollback();return 0;
 } catch(std::exception &e){std::cerr << e.what() << std::endl;return 1;}
}
