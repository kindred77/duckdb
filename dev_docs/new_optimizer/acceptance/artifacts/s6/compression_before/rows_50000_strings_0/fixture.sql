CREATE TABLE calibration AS SELECT (i*7919)%50000 AS k,i AS id FROM range(50000) t(i); ANALYZE calibration;
