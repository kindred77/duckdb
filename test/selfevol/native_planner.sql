-- Run in a fresh CLI process. Keep DuckDB's regular optimizer enabled.
SET debug_enable_cbo = false;
SET threads = 1;
SELECT current_setting('debug_enable_cbo'), current_setting('threads');
CREATE TEMP TABLE readings AS
SELECT i AS id, (hash(i*6+1)%1024)::INTEGER a, (hash(i*6+2)%1024)::INTEGER b,
       (hash(i*6+3)%1024)::INTEGER c, (hash(i*6+4)%1024)::INTEGER d,
       (hash(i*6+5)%2)::INTEGER e, (hash(i*6+6)%2)::INTEGER f
FROM range(2097152) t(i);

-- Keep the result small and force consumption of the filtered id column.
SELECT sum(id) FROM readings WHERE a < b AND c >= d AND e = f;
EXPLAIN ANALYZE SELECT sum(id) FROM readings WHERE a < b AND c >= d AND e = f;
EXPLAIN ANALYZE SELECT sum(id) FROM readings WHERE a < 256;
CREATE TEMP TABLE metrics AS SELECT a::SMALLINT a, b::SMALLINT b,
       c::SMALLINT c, d::SMALLINT d FROM readings;
EXPLAIN ANALYZE SELECT sum(a::BIGINT * b::BIGINT - c::BIGINT + d::BIGINT) FROM metrics;
EXPLAIN ANALYZE SELECT sum(a::BIGINT + b::BIGINT) FROM metrics;
EXPLAIN ANALYZE SELECT sum(a::BIGINT * b::BIGINT + c::BIGINT),
                       sum(a::BIGINT * b::BIGINT - d::BIGINT) FROM metrics;
