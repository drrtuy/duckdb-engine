eval CREATE TABLE t (id INT PRIMARY KEY, v INT, w VARCHAR(10)) ENGINE=$engine;
INSERT INTO t SELECT seq, seq * 10, CONCAT('w', seq) FROM seq_1_to_50;
--source ../include/key_pk_index_list.inc
ALTER TABLE t ADD COLUMN x INT;
ALTER TABLE t DROP COLUMN w;
ALTER TABLE t CHANGE v v2 INT;
--source ../include/key_pk_index_list.inc
ALTER TABLE t CHANGE id id2 INT NOT NULL;
--source ../include/key_pk_index_list.inc
ALTER TABLE t MODIFY id2 BIGINT NOT NULL;
SELECT @v:=1, id2, v2, x FROM t WHERE id2 = 7;
RENAME TABLE t TO t2;
--source ../include/key_pk_index_list.inc
ALTER TABLE t2 RENAME TO t3, ADD COLUMN y INT;
--source ../include/key_pk_index_list.inc
ALTER TABLE t3 MODIFY v2 INT NOT NULL FIRST;
--source ../include/key_pk_index_list.inc
SELECT @v:=1, id2, v2, x, y FROM t3 WHERE id2 = 8;
UPDATE t3 SET id2 = id2 + 100 WHERE id2 <= 5;
DELETE FROM t3 WHERE id2 = 9;
SELECT @v:=1, id2, v2 FROM t3 WHERE id2 = 103;
SELECT @v:=1, id2, v2 FROM t3 WHERE id2 = 3;
SELECT @v:=1, id2, v2 FROM t3 WHERE id2 = 9;
SELECT COUNT(*), SUM(id2), SUM(v2) FROM t3;
TRUNCATE TABLE t3;
INSERT INTO t3 (id2, v2, x) VALUES (5, 50, 500), (6, 60, 600);
SELECT @v:=1, id2, v2, x FROM t3 WHERE id2 = 6;
--source ../include/key_pk_index_list.inc

eval CREATE TABLE u (id BIGINT UNSIGNED PRIMARY KEY, v INT) ENGINE=$engine;
INSERT INTO u VALUES (0, 1), (9223372036854775807, 2), (9223372036854775808, 3), (18446744073709551615, 4);
eval CREATE TABLE ti (id TINYINT PRIMARY KEY, v INT) ENGINE=$engine;
INSERT INTO ti VALUES (-128, 1), (0, 2), (127, 3);
eval CREATE TABLE c (a INT, b INT, v INT, PRIMARY KEY (a, b)) ENGINE=$engine;
eval CREATE TABLE s (s VARCHAR(10) PRIMARY KEY, v INT) ENGINE=$engine;
CREATE TABLE l LIKE u;
INSERT INTO l SELECT * FROM u;
eval CREATE TABLE sel (PRIMARY KEY (id)) ENGINE=$engine SELECT * FROM u;
--source ../include/key_pk_index_list.inc
SELECT @v:=1, id, v FROM u WHERE id = 18446744073709551615;
SELECT @v:=1, id, v FROM u WHERE id = 9223372036854775808;
SELECT @v:=1, id, v FROM l WHERE id = 9223372036854775807;
SELECT @v:=1, id, v FROM sel WHERE id = 0;
SELECT @v:=1, id, v FROM ti WHERE id = -128;
SELECT @v:=1, id, v FROM ti WHERE id = 127;

eval CREATE TABLE off1 (id INT PRIMARY KEY, v INT) ENGINE=$engine;
INSERT INTO off1 VALUES (1, 1), (2, 2);
ALTER TABLE off1 ADD COLUMN q INT;
--source ../include/key_pk_index_list.inc
ALTER TABLE off1 ADD COLUMN q2 INT;
--source ../include/key_pk_index_list.inc
SELECT @v:=1, id, v, q, q2 FROM off1 WHERE id = 2;

eval CREATE TABLE sk (id INT PRIMARY KEY, a INT NOT NULL, b DATE NOT NULL, c INT, s VARCHAR(10) NOT NULL, KEY ka (a, b), KEY kc (c), UNIQUE KEY us (s), UNIQUE KEY ub (b, id)) ENGINE=$engine;
INSERT INTO sk SELECT seq, seq % 7, '2020-01-01' + INTERVAL seq DAY, seq, CONCAT('s', seq) FROM seq_1_to_40;
--source ../include/key_pk_index_list.inc
ALTER TABLE sk ADD KEY kid (id, a);
ALTER TABLE sk DROP KEY ka;
ALTER TABLE sk RENAME KEY ub TO ub2;
--source ../include/key_pk_index_list.inc
ALTER TABLE sk MODIFY c INT NOT NULL;
ALTER TABLE sk MODIFY a INT NULL;
--source ../include/key_pk_index_list.inc
RENAME TABLE sk TO sk2;
--source ../include/key_pk_index_list.inc
ALTER TABLE sk2 ADD COLUMN z INT;
eval CREATE TABLE sk3 (id INT PRIMARY KEY, a INT NOT NULL, KEY ka (a)) ENGINE=$engine;
INSERT INTO sk3 VALUES (1, 5), (2, 5), (3, 6);
--source ../include/key_pk_index_list.inc
ALTER TABLE sk3 FORCE;
--source ../include/key_pk_index_list.inc
SELECT @v:=1, id, c FROM sk2 FORCE INDEX (kc) WHERE c = 17;
SELECT @v:=1, id, b FROM sk2 FORCE INDEX (ub2) WHERE b = '2020-01-20';
SELECT @v:=1, id FROM sk3 FORCE INDEX (ka) WHERE a = 5 ORDER BY id;
UPDATE sk2 SET c = 1017 WHERE id = 17;
SELECT @v:=1, id, c FROM sk2 FORCE INDEX (kc) WHERE c = 1017;
SELECT @v:=1, id, c FROM sk2 FORCE INDEX (kc) WHERE c = 17;
DROP TABLE sk2, sk3;

SET GLOBAL duckdb_require_primary_key = OFF;
UPDATE t3 SET x = id2 * 3;
ALTER TABLE t3 DROP PRIMARY KEY;
--source ../include/key_pk_index_list.inc
ALTER TABLE t3 ADD PRIMARY KEY (x);
--source ../include/key_pk_index_list.inc
SELECT @v:=1, id2, v2, x FROM t3 WHERE x = 18;
ALTER TABLE t3 DROP PRIMARY KEY, ADD PRIMARY KEY (v2, x);
--source ../include/key_pk_index_list.inc
ALTER TABLE t3 DROP PRIMARY KEY, ADD PRIMARY KEY (id2);
ALTER TABLE t3 MODIFY id2 VARCHAR(20) NOT NULL;
--source ../include/key_pk_index_list.inc
ALTER TABLE t3 MODIFY id2 INT NOT NULL;
--source ../include/key_pk_index_list.inc
SELECT @v:=1, id2, v2, x FROM t3 WHERE id2 = 5;
eval CREATE TABLE dc (a INT, id INT PRIMARY KEY, b INT) ENGINE=$engine;
INSERT INTO dc VALUES (1, 10, 100), (2, 20, 200);
ALTER TABLE dc DROP COLUMN id;
--source ../include/key_pk_index_list.inc
ALTER TABLE dc ADD COLUMN id2 INT NOT NULL DEFAULT 0, ADD PRIMARY KEY (a);
--source ../include/key_pk_index_list.inc
SELECT @v:=1, dc.* FROM dc WHERE a = 2;
SELECT * FROM dc ORDER BY a;
DROP TABLE dc;
SET GLOBAL duckdb_require_primary_key = ON;
SELECT * FROM t3 ORDER BY id2;
DROP TABLE t3, u, ti, c, s, l, sel, off1;
--source ../include/key_pk_index_list.inc
