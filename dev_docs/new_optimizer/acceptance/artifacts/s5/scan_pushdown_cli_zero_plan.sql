SET debug_enable_cbo=true;CREATE TABLE t AS SELECT i::INTEGER k FROM range(10000) r(i);SET debug_cbo_budget=0; EXPLAIN SELECT k FROM t ORDER BY k DESC LIMIT 3;
