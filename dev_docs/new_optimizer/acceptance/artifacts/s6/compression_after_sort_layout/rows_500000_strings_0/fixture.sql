CREATE TABLE calibration AS SELECT (i*7919)%500000 AS k,i AS id FROM range(500000) t(i); ANALYZE calibration;
