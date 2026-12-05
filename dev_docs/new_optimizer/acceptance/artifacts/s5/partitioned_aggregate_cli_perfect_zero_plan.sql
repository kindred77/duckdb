SET debug_enable_cbo=true;CREATE TABLE pa(k INTEGER,v INTEGER); INSERT INTO pa SELECT (i%4)-2,i%11 FROM range(10000) r(i);SET debug_cbo_budget=0; EXPLAIN SELECT k,sum(v),count(*) FROM pa GROUP BY k;
