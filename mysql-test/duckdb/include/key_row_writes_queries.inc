--let $rw_u0= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_rows_update_by_key', Value, 1)
--let $rw_d0= query_get_value(SHOW GLOBAL STATUS LIKE 'Duckdb_rows_delete_by_key', Value, 1)
--echo # single-row writes by primary key
UPDATE p SET a = a + 1 WHERE id = 1;
--source ../include/key_row_writes_count.inc
UPDATE p SET s = 'two', d = d * 2, dt = '2021-02-03 04:05:06.123456',
  tm = '-12:34:56', b = 'blob2', f = f + 0.25 WHERE id = 2;
--source ../include/key_row_writes_count.inc
UPDATE p SET a = NULL, s = NULL, b = NULL WHERE id = 3;
--source ../include/key_row_writes_count.inc
UPDATE p SET id = 1004 WHERE id = 4;
--source ../include/key_row_writes_count.inc
UPDATE p SET u = 5005 WHERE id = 5;
--source ../include/key_row_writes_count.inc
DELETE FROM p WHERE id = 6;
--source ../include/key_row_writes_count.inc
UPDATE p SET a = a + 10 WHERE id IN (7, 8, 9);
--source ../include/key_row_writes_count.inc
DELETE FROM p WHERE id IN (10, 11);
--source ../include/key_row_writes_count.inc
UPDATE p SET a = 99 WHERE id = 9999;
DELETE FROM p WHERE id = 9999;
--source ../include/key_row_writes_count.inc
UPDATE p SET a = a WHERE id = 12;
--source ../include/key_row_writes_count.inc
UPDATE p SET s = REPEAT('x', 20), nn = nn + 1 WHERE id = 13;
--source ../include/key_row_writes_count.inc
UPDATE IGNORE p SET a = 1 WHERE id = 14;
--source ../include/key_row_writes_count.inc
UPDATE p JOIN q ON q.id = p.id SET p.a = q.x WHERE q.id <= 3;
--source ../include/key_row_writes_count.inc
UPDATE p SET a = a + 1 WHERE id BETWEEN 15 AND 17;
--source ../include/key_row_writes_count.inc
UPDATE p SET a = -1 WHERE a = 8 AND id < 40;
--source ../include/key_row_writes_count.inc
UPDATE nk SET a = a + 1 WHERE id = 2;
DELETE FROM nk WHERE id = 3;
--source ../include/key_row_writes_count.inc
UPDATE ck SET a = a + 100 WHERE x = 1 AND y = 4;
DELETE FROM ck WHERE x = 2 AND y = 5;
--source ../include/key_row_writes_count.inc
--error ER_BAD_NULL_ERROR
UPDATE p SET nn = NULL WHERE id = 18;
--source ../include/key_row_writes_count.inc
SELECT * FROM p WHERE id <= 18 OR id >= 1000 ORDER BY id;
SELECT * FROM nk ORDER BY id;
SELECT * FROM ck ORDER BY x, y;

--echo # own changes in a transaction
BEGIN;
UPDATE p SET a = 100 WHERE id = 20;
UPDATE p SET a = a + 1 WHERE id = 20;
SELECT id, a FROM p WHERE id = 20;
DELETE FROM p WHERE id = 20;
UPDATE p SET a = 200 WHERE id = 20;
DELETE FROM p WHERE id = 20;
SELECT id, a FROM p WHERE id = 20;
--source ../include/key_row_writes_count.inc
ROLLBACK;
SELECT id, a FROM p WHERE id = 20;

BEGIN;
UPDATE p SET a = 100 WHERE id = 21;
DELETE FROM p WHERE id = 22;
COMMIT;
--source ../include/key_row_writes_count.inc
SELECT id, a FROM p WHERE id IN (21, 22) ORDER BY id;

--echo # rows the transaction inserted itself
BEGIN;
INSERT INTO p (id, a, u) VALUES (500, 1, 500);
UPDATE p SET a = 2 WHERE id = 500;
UPDATE p SET a = 3 WHERE id = 23;
SELECT id, a FROM p WHERE id IN (23, 500) ORDER BY id;
DELETE FROM p WHERE id = 500;
COMMIT;
--source ../include/key_row_writes_count.inc
SELECT id, a FROM p WHERE id IN (23, 500) ORDER BY id;

BEGIN;
DELETE FROM p WHERE id = 24;
INSERT INTO p (id, a, u) VALUES (24, 24, 2424);
UPDATE p SET a = 2400 WHERE id = 24;
COMMIT;
--source ../include/key_row_writes_count.inc
SELECT id, a, u FROM p WHERE id = 24;

--echo # savepoints
BEGIN;
UPDATE p SET a = 1 WHERE id = 25;
--error 0,ER_CHECK_NOT_IMPLEMENTED
SAVEPOINT s1;
UPDATE p SET a = 2 WHERE id = 25;
--error 0,ER_SP_DOES_NOT_EXIST
ROLLBACK TO SAVEPOINT s1;
SELECT id, a FROM p WHERE id = 25;
COMMIT;
SELECT id, a FROM p WHERE id = 25;

--echo # autocommit off
SET autocommit = 0;
UPDATE p SET a = 26 WHERE id = 26;
DELETE FROM p WHERE id = 27;
ROLLBACK;
UPDATE p SET a = 28 WHERE id = 28;
COMMIT;
SET autocommit = 1;
--source ../include/key_row_writes_count.inc
SELECT id, a FROM p WHERE id BETWEEN 26 AND 28 ORDER BY id;

--echo # prepared statements
PREPARE su FROM 'UPDATE p SET a = ? WHERE id = ?';
PREPARE sd FROM 'DELETE FROM p WHERE id = ?';
SET @a = 290, @id = 29;
EXECUTE su USING @a, @id;
SET @id = 30;
EXECUTE sd USING @id;
DEALLOCATE PREPARE su;
DEALLOCATE PREPARE sd;
--source ../include/key_row_writes_count.inc
SELECT id, a FROM p WHERE id IN (29, 30) ORDER BY id;

SELECT COUNT(*), SUM(id), SUM(a), SUM(LENGTH(s)), SUM(d), SUM(nn), SUM(u) FROM p;
