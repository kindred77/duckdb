SET debug_enable_cbo=true;CREATE TABLE t(k INTEGER,a INTEGER[]); INSERT INTO t VALUES(1,[10,NULL]),(2,[20]);SELECT k,coalesce(unnest(a),-1) v FROM t ORDER BY k,v;
