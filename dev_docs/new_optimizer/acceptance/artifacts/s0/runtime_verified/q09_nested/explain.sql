SET threads=2;
SET memory_limit='1GB';
SET autoload_known_extensions=false;
SET autoinstall_known_extensions=false;
SET enable_logging=true;
SET warnings_as_errors=true;
SET max_execution_time=5000;

EXPLAIN (FORMAT JSON) SELECT ({'id': 7, 'name': 'x'}).id AS field, list_sum([1, 2, NULL]) AS list_total;