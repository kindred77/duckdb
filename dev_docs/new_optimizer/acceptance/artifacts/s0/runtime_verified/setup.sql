SET threads=2;
SET memory_limit='1GB';
SET autoload_known_extensions=false;
SET autoinstall_known_extensions=false;
SET enable_logging=true;
SET warnings_as_errors=true;
SET max_execution_time=5000;
CREATE TABLE dim AS SELECT range::INTEGER AS id, (range % 10)::INTEGER AS region FROM range(1000);
CREATE TABLE small AS SELECT range::INTEGER AS id FROM range(100);
CREATE TABLE fact AS
SELECT range::INTEGER AS id, (range % 1000)::INTEGER AS k, (range % 101)::INTEGER AS v
FROM range(200000);
CREATE TABLE tiny AS SELECT range::INTEGER AS id FROM range(32);
CREATE TABLE intervals AS
SELECT (range * 3)::INTEGER AS lo, (range * 3 + 7)::INTEGER AS hi FROM range(1000);
ANALYZE;
