SET threads=2;
SET memory_limit='1GB';
SET autoload_known_extensions=false;
SET autoinstall_known_extensions=false;
SET enable_logging=true;
SET warnings_as_errors=true;
SET max_execution_time=5000;

EXPLAIN (FORMAT JSON) SELECT count(*) AS n FROM intervals a JOIN intervals b ON a.lo < b.hi AND a.hi > b.lo;