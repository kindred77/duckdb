CREATE TABLE calibration AS SELECT (i*7919)%5 AS k,i AS id FROM range(5) t(i); ANALYZE calibration;
