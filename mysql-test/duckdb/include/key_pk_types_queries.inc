--echo # composite (INT, BIGINT UNSIGNED)
SELECT @v:=1, a, b, v FROM ii WHERE a = 7 AND b = 7;
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE a = 7;
SELECT @v:=1, a, b, v FROM ii WHERE a = 7 AND b > 1000 ORDER BY b;
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE a BETWEEN 3 AND 5;
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE (a, b) > (48, 1900);
SELECT @v:=1, a, b FROM ii WHERE a IN (1, 2) AND b IN (51, 52, 1952) ORDER BY a, b;
SELECT @v:=1, a, b FROM ii WHERE a = 3 AND b BETWEEN 100 AND 18446744073709550000 ORDER BY b;
--echo # composite (INT, VARCHAR uca1400_ai_ci)
SELECT @v:=1, a, s, v FROM iv WHERE a = 3 AND s = 'SS3';
SELECT @v:=1, a, s, v FROM iv WHERE a = 3 AND s = 'BB31';
SELECT @v:=1, a, s, v FROM iv WHERE a = 3 ORDER BY v;
SELECT @v:=1, a, s FROM iv WHERE a = 2 AND s > 'ab' ORDER BY v;
SELECT @v:=1, a, s FROM iv WHERE a IN (1, 4) AND s IN ('BB1', 'SSE4', 'ß2', 'x 3', 'äC8', 'ss4') ORDER BY v;
SELECT @v:=1, COUNT(*) FROM iv WHERE s = 'SS3';
--echo # VARCHAR utf8mb4_general_ci
SELECT @v:=1, k, v FROM vc WHERE k = 'ABC';
SELECT @v:=1, k, v FROM vc WHERE k = 'abe';
SELECT @v:=1, k FROM vc WHERE k = 'äbf';
SELECT @v:=1, k, v FROM vc WHERE k > 'abd' ORDER BY v;
SELECT @v:=1, k, v FROM vc WHERE k IN ('x', 'Y', '', 's', '😁') ORDER BY v;
SELECT @v:=1, k FROM vc WHERE k = 'o''neil';
SELECT @v:=1, k, v FROM vc WHERE k BETWEEN 'ab' AND 'abe' ORDER BY v;
SELECT @v:=1, k, v FROM vc WHERE k < 'b' ORDER BY v;
--echo # VARCHAR utf8mb4_uca1400_ai_ci
SELECT @v:=1, k, v FROM vu WHERE k = 'ABC';
SELECT @v:=1, k, v FROM vu WHERE k = 'abe';
SELECT @v:=1, k FROM vu WHERE k = 'SS';
SELECT @v:=1, k FROM vu WHERE k = 'a';
SELECT @v:=1, k FROM vu WHERE k = 'ae';
SELECT @v:=1, k FROM vu WHERE k = 'ssE';
SELECT @v:=1, k, v FROM vu WHERE k >= 'Ab' AND k < 'b' ORDER BY v;
SELECT @v:=1, k, v FROM vu WHERE k IN ('X', 'sse', 'A', 'AE') ORDER BY v;
--echo # VARCHAR utf8mb4_bin (PAD SPACE)
SELECT @v:=1, HEX(k), v FROM vb WHERE k = 'a';
SELECT @v:=1, HEX(k), v FROM vb WHERE k = 'a  ';
SELECT @v:=1, HEX(k), v FROM vb WHERE k > 'a' ORDER BY v;
SELECT @v:=1, HEX(k), v FROM vb WHERE k IN ('A', 'b', '') ORDER BY v;
SELECT @v:=1, HEX(k), v FROM vb WHERE k BETWEEN 'a' AND 'ab' ORDER BY v;
--echo # VARCHAR utf8mb4_nopad_bin
SELECT @v:=1, HEX(k), v FROM vn WHERE k = 'a';
SELECT @v:=1, HEX(k), v FROM vn WHERE k = 'a ';
SELECT @v:=1, HEX(k), v FROM vn WHERE k >= 'a' ORDER BY v;
--echo # CHAR utf8mb4_unicode_ci
SELECT @v:=1, k, v FROM ch WHERE k = 'ABC';
SELECT @v:=1, k, v FROM ch WHERE k = 'abc  ';
SELECT @v:=1, k, v FROM ch WHERE k > 'abd' ORDER BY v;
SELECT @v:=1, k, v FROM ch WHERE k IN ('a', 'X', 'abd') ORDER BY v;
--echo # VARBINARY and BINARY
SELECT @v:=1, HEX(k), v FROM vbin WHERE k = 0x00;
SELECT @v:=1, HEX(k), v FROM vbin WHERE k = '';
SELECT @v:=1, HEX(k), v FROM vbin WHERE k > 0x00 ORDER BY v;
SELECT @v:=1, HEX(k), v FROM vbin WHERE k IN (0x61, 0x0001, 0xff) ORDER BY v;
SELECT @v:=1, HEX(k), v FROM bin WHERE k = 0x01;
SELECT @v:=1, HEX(k), v FROM bin WHERE k = 0x01000000;
SELECT @v:=1, HEX(k), v FROM bin WHERE k > 0x0101 ORDER BY v;
SELECT @v:=1, HEX(k), v FROM bin WHERE k IN (0x61626364, 0x41) ORDER BY v;
--echo # DATE, DATETIME(6)
SELECT @v:=1, d, t, v FROM dt WHERE d = '2020-01-05' AND t = '2020-01-01 10:59:14.000002';
SELECT @v:=1, COUNT(*), SUM(v) FROM dt WHERE d = '2020-01-05';
SELECT @v:=1, COUNT(*), SUM(v) FROM dt WHERE d BETWEEN '2020-01-03' AND '2020-01-06';
SELECT @v:=1, d, t FROM dt WHERE d = '2020-01-07' AND t > '2020-01-05' ORDER BY t;
SELECT @v:=1, v FROM dt WHERE d IN ('1000-01-01', '9999-12-31') ORDER BY v;
SELECT @v:=1, v FROM dt WHERE d = '9999-12-31' AND t = '9999-12-31 23:59:59.999999';
SELECT @v:=1, COUNT(*) FROM dt WHERE d = '0000-00-00';
SELECT @v:=1, COUNT(*) FROM dt WHERE d > '2020-02-05';
--echo # DECIMAL
SELECT @v:=1, k, v FROM dc WHERE k = 1.125;
SELECT @v:=1, k, v FROM dc WHERE k = -281.250;
SELECT @v:=1, COUNT(*), SUM(v) FROM dc WHERE k BETWEEN -10 AND 10.5;
SELECT @v:=1, k FROM dc WHERE k IN (0, 2.25, 3.3) ORDER BY k;
SELECT @v:=1, k FROM dc WHERE k > 279 ORDER BY k;
SELECT @v:=1, k, v FROM dcw WHERE k = 1234567890123456789012345678.0123456789;
SELECT @v:=1, k, v FROM dcw WHERE k = -0.0000000001;
SELECT @v:=1, k FROM dcw WHERE k < 1 ORDER BY k;
--echo # YEAR
SELECT @v:=1, k, v FROM yr WHERE k = 2000;
SELECT @v:=1, COUNT(*) FROM yr WHERE k BETWEEN 1950 AND 1960;
SELECT @v:=1, k FROM yr WHERE k IN (1901, 2101, 1999) ORDER BY k;
--echo # ENUM, TIME (not pushed to DuckDB, filtered in the handler)
SELECT @v:=1, k, t, v FROM en WHERE k = 'a' AND t = '10:00:00';
SELECT @v:=1, k, v FROM en WHERE k = 'a' ORDER BY t;
SELECT @v:=1, v FROM en WHERE t > '01:00:00' ORDER BY v;
--echo # DML by key
UPDATE ii SET v = v + 1 WHERE a = 3 AND b = 3;
UPDATE ii SET v = -v WHERE a = 4;
DELETE FROM ii WHERE a = 6 AND b BETWEEN 1 AND 300;
SELECT COUNT(*), SUM(v), SUM(b) FROM ii;
UPDATE vu SET v = v * 10 WHERE k = 'abc';
DELETE FROM vu WHERE k = 'Y';
UPDATE vu SET k = 'zz' WHERE k = 'x';
SELECT @v:=1, k, v FROM vu ORDER BY v, k;
UPDATE iv SET v = v + 100 WHERE a = 3 AND s = 'ss3';
DELETE FROM iv WHERE a = 1 AND s > 'x';
SELECT @v:=1, COUNT(*), SUM(v) FROM iv;
UPDATE dt SET v = v + 1000 WHERE d = '2020-01-09';
DELETE FROM dc WHERE k BETWEEN 1 AND 5;
UPDATE vb SET v = v + 10 WHERE k = 'a';
SELECT @v:=1, COUNT(*), SUM(v) FROM dt;
SELECT @v:=1, COUNT(*), SUM(v) FROM dc;
SELECT @v:=1, HEX(k), v FROM vb ORDER BY v;
--echo # prepared statements
PREPARE s FROM 'SELECT a, s, v, @v:=1 FROM iv WHERE a = ? AND s = ?';
SET @a = 3, @b = 'BB31';
EXECUTE s USING @a, @b;
SET @a = 1, @b = 'äc8';
EXECUTE s USING @a, @b;
DEALLOCATE PREPARE s;
--echo # pending writes in a transaction
BEGIN;
INSERT INTO iv VALUES (6, 'new', 1);
UPDATE iv SET v = 77 WHERE a = 6 AND s = 'NEW';
SELECT @v:=1, a, s, v FROM iv WHERE a = 6 AND s = 'new';
DELETE FROM iv WHERE a = 6 AND s = 'new';
SELECT @v:=1, COUNT(*) FROM iv WHERE a = 6 AND s = 'new';
COMMIT;
