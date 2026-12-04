SET threads=2;
SET memory_limit='1GB';
SET autoload_known_extensions=false;
SET autoinstall_known_extensions=false;
SET enable_logging=true;
SET warnings_as_errors=true;
SET max_execution_time=5000;

EXPLAIN (FORMAT JSON) WITH c AS MATERIALIZED (SELECT k, sum(v) AS total FROM fact GROUP BY k) SELECT count(*) AS n, sum(a.total + b.total) AS total FROM c a JOIN c b ON a.k = b.k;