#include "duckdb.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/planner/planner.hpp"
#include "duckdb/optimizer/optimizer.hpp"
#include "duckdb/optimizer/filter_pushdown.hpp"
#include <iostream>
using namespace duckdb;
idx_t Projections(const LogicalOperator &op) {
 idx_t count=op.type==LogicalOperatorType::LOGICAL_PROJECTION;
 for(auto &child:op.children)count+=Projections(*child);
 return count;
}
int main(){
 DuckDB db(nullptr);Connection con(db);auto setup=con.Query("SET threads=1; CREATE TABLE split_input(k INTEGER,s VARCHAR); INSERT INTO split_input VALUES (1,'bad'),(2,'20'),(2,'30'),(NULL,'bad')");if(setup->HasError())return 2;
 bool valid=true;
 for(bool guarded:{false,true}){
 con.BeginTransaction();Parser parser(*con.context);parser.ParseQuery(guarded?"SELECT * FROM (SELECT k::BIGINT k,CAST(s AS INTEGER) x FROM split_input) q WHERE k>=2":"SELECT * FROM (SELECT k::BIGINT k,s x FROM split_input) q WHERE k>=2");Planner planner(*con.context);planner.CreatePlan(std::move(parser.statements[0]));Optimizer optimizer(*planner.binder,*con.context);auto plan=std::move(planner.plan);idx_t expected=0;
 for(idx_t i=0;i<3;i++){
 FilterPushdown pushdown(optimizer,FilterPushdown::ProjectionMode::PRESERVE_COMPUTED_EXPRESSIONS);plan=pushdown.Rewrite(std::move(plan));auto count=Projections(*plan);if(!i)expected=count;else valid=valid&&count==expected;std::cout<<"guarded "<<guarded<<" round "<<i<<" projections "<<count<<" first "<<expected<<std::endl;
 }
 con.Rollback();
 }
 return valid?0:1;
}
