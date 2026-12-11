SET threads=1; SET memory_limit='256MB';
CREATE TABLE part(p_partkey BIGINT NOT NULL, p_brand VARCHAR NOT NULL, p_type VARCHAR NOT NULL,
                  p_size INTEGER NOT NULL);

CREATE TABLE partsupp(ps_partkey BIGINT NOT NULL, ps_suppkey BIGINT NOT NULL);

CREATE TABLE supplier(s_suppkey BIGINT NOT NULL, s_comment VARCHAR NOT NULL);

INSERT INTO part VALUES
	(1, 'Brand#11', 'SMALL BRUSHED', 49),
	(2, 'Brand#11', 'SMALL BRUSHED', 49),
	(3, 'Brand#45', 'SMALL BRUSHED', 49),
	(4, 'Brand#22', 'MEDIUM POLISHED STEEL', 14),
	(5, 'Brand#22', 'LARGE BRUSHED', 3),
	(6, 'Brand#33', 'LARGE BRUSHED', 2);

INSERT INTO partsupp VALUES
	(1, 10), (1, 20), (2, 10), (2, 30),
	(3, 60), (4, 70), (5, 40), (5, 50), (6, 80);

INSERT INTO supplier VALUES
	(10, 'regular supplier'),
	(20, 'Customer service Complaints pending'),
	(30, 'regular supplier'),
	(40, 'regular supplier'),
	(50, 'regular supplier'),
	(60, 'regular supplier'),
	(70, 'regular supplier'),
	(80, 'regular supplier');

