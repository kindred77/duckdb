SET threads=2;
SET memory_limit='1GB';
SET autoload_known_extensions=false;
SET autoinstall_known_extensions=false;
SET enable_logging=true;
SET warnings_as_errors=true;
SET max_execution_time=5000;
SET disabled_optimizers = 'join_order,build_side_probe_side';
EXPLAIN (FORMAT JSON) SELECT d.region, count(*) AS n, sum(f.v) AS total FROM fact f JOIN dim d ON f.k = d.id JOIN small s ON d.id = s.id GROUP BY d.region ORDER BY d.region;