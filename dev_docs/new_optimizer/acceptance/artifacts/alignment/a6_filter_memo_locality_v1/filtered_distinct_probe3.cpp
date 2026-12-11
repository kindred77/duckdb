#include "duckdb.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/cbo/native_rules.hpp"
#include <iostream>
#include "duckdb/execution/native_physical_plan_builder.hpp"
#include "duckdb/execution/physical_plan_generator.hpp"
#include "duckdb/optimizer/cbo/native_plan_selection.hpp"
#include "duckdb/parser/statement/logical_plan_statement.hpp"
#include "duckdb/optimizer/aggregate_function_rewriter.hpp"
#include "duckdb/optimizer/cbo/statistics_provider.hpp"
#include "duckdb/optimizer/cbo/physical_candidate.hpp"
#include "duckdb/optimizer/cbo/search_engine.hpp"
using namespace duckdb;
int main() {
 DuckDB db(nullptr); Connection con(db);
 auto setup=con.Query("SET threads=1; CREATE TABLE distinct_ungrouped_filter AS SELECT i AS x, i%10=0 AS keep FROM range(20) t(i)");
 if(setup->HasError()){std::cerr<<setup->GetError();return 2;}
 con.BeginTransaction(); Parser parser(*con.context);
 parser.ParseQuery("SELECT count(DISTINCT x) FILTER (WHERE keep) FROM distinct_ungrouped_filter");
 Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));
 Optimizer optimizer(*planner.binder,*con.context);SearchBudget budget(*con.context,300000);
 auto plan=NativeRuleAdapter::NormalizeInput(optimizer,std::move(planner.plan),budget);
 Memo memo;auto root=memo.InsertLogicalPlan(std::move(plan));NativeRuleRegistry registry;
 RegisterNativeRowNumberRules(registry);RegisterNativeAggregateRules(registry);RegisterNativeSetOperationRules(registry);
 RegisterNativeJoinRules(registry);RegisterNativeTopNRules(registry);RegisterNativeScanRules(registry);
 RegisterNativeFilterRules(registry);RegisterNativeCompressionRules(registry);RegisterNativePartitionedExecutionRules(registry);
 NativeRuleSearch rules(optimizer,memo,budget,registry);
 const char *phase="stages";
 try {
 NativeStatisticsProvider statistics(*con.context,memo,budget);NativePhysicalCandidateProvider provider(*con.context,memo,statistics);SearchEngine engine(memo,statistics,budget,provider,false,100000,&rules);RequiredProperties required;required.columns=provider.GetOutputColumns(root,budget);SearchEnvironment environment;environment.resources.max_threads=1;
 auto initial=engine.CreateIncumbent(root,required,environment,SearchStageId(0));
 auto dump=[&](const CostContext &start){vector<pair<reference<const CostContext>,idx_t>> pending{{start,0}};while(!pending.empty()){auto item=pending.back();pending.pop_back();auto &cost=item.first.get();std::cout<<string(item.second*2,' ')<<"cost "<<cost.id.index<<" group "<<cost.key.group.index<<"/"<<memo.ResolveGroup(cost.key.group).index<<" expr "<<cost.expression.index<<" "<<memo.GetOperatorSnapshot(cost.expression).GetOperator().GetName()<<" total "<<cost.cost.total<<" self "<<cost.cost.total-cost.cost.child_cost<<" rows "<<cost.statistics->estimated_rows<<"\n";for(auto &child:cost.children)pending.emplace_back(*child,item.second+1);}};
 std::cout<<"INCUMBENT\n";dump(*initial);
 vector<SearchStage> stages{{SearchStageId(0),vector<RuleId>{},4096},{SearchStageId(1)}};auto result=engine.OptimizeStages(root,required,stages,environment);std::cout<<"FINAL_STATUS "<<int(result.outcome)<<" work "<<budget.GetConsumedWork()<<" groups "<<memo.GetGroupCount()<<" expressions "<<memo.GetExpressionCount()<<"\nSELECTED\n";dump(*result.best);
 std::cout<<"ALL_COSTED_ROOTS\n";vector<unique_ptr<LogicalOperator>> exports;
 for(idx_t i=0;i<engine.GetContextCount();i++){auto &ctx=engine.GetOptimizationContext(OptimizationContextId(i));if(ctx.key.group==memo.ResolveGroup(root))for(auto &cost:ctx.cost_contexts)if(cost->IsExecutable()){std::cout<<"ROOT_CONTEXT "<<i<<"\n";dump(*cost);auto selected=NativePlanSelection::Extract(memo,root,*cost,provider,budget,*planner.binder);auto copy=selected.logical->Copy(*con.context);copy->ResolveOperatorTypes();exports.push_back(std::move(copy));auto physical=NativePhysicalPlanBuilder::Plan(*con.context,std::move(selected.logical),selected.recipes);idx_t projected=0;vector<reference<const PhysicalOperator>> pending{physical->Root()};while(!pending.empty()){auto &op=pending.back().get();pending.pop_back();projected+=op.type==PhysicalOperatorType::PROJECTION;for(auto &child:op.children)pending.push_back(child.get());}std::cout<<"PHYSICAL_PROJECTIONS "<<projected<<" ROOT_COST "<<cost->cost.total<<"\n";}}
 for(idx_t i=0;i<memo.GetExpressionCount();i++){auto id=GroupExpressionId(i);if(!memo.IsLogicalExpression(id))continue;auto &op=memo.GetOperatorSnapshot(id).GetOperator();if(op.type!=LogicalOperatorType::LOGICAL_PROJECTION)continue;std::cout<<"projection "<<i<<" values ";LogicalOperatorVisitor::EnumerateExpressions(op,[&](const unique_ptr<Expression>*value){std::cout<<(*value)->ToString()<<";";});std::cout<<"\n";}
 auto disabled=con.Query("SET enable_optimizer=false");if(disabled->HasError())return 3;for(idx_t i=0;i<exports.size();i++){auto data=con.Query(make_uniq<LogicalPlanStatement>(std::move(exports[i])));if(data->HasError()){std::cout<<data->GetError()<<"\n";return 4;}std::cout<<"export "<<i<<" cols "<<data->ColumnCount()<<" rows "<<data->RowCount()<<" result "<<data->Collection().GetRows().GetValue(0,0).ToString()<<"\n";if(data->ColumnCount()!=1||data->RowCount()!=1||data->Collection().GetRows().GetValue(0,0)!=Value::BIGINT(2))return 5;}
 auto &context=engine.GetOptimizationContext(result.best->context);for(auto &cost:context.cost_contexts)std::cout<<"root_alternative "<<cost->id.index<<" expr "<<cost->expression.index<<" total "<<cost->cost.total<<" executable "<<cost->IsExecutable()<<"\n";
 }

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
