SELECT @v:=1, id, k, v FROM p WHERE id = 1;
SELECT @v:=1, id, k, v FROM p WHERE id = 5000;
SELECT @v:=1, id, k, v FROM p WHERE id = 0;
SELECT @v:=1, id, k, v FROM p WHERE id = 5001;
SELECT @v:=1, v FROM p WHERE id = 2500;
SELECT @v:=1, p.* FROM p WHERE id = 77;
SELECT @v:=1, id, v FROM b WHERE id = -9223372036854775808;
SELECT @v:=1, id, v FROM b WHERE id = 9223372036854775807;
SELECT @v:=1, id, v FROM b WHERE id = -1;
SELECT @v:=1, id, v FROM m WHERE id = 16777215;
SELECT @v:=1, id, v FROM s WHERE id = -32768;
SELECT @v:=1, COUNT(*), SUM(p.k), SUM(LENGTH(p.v)) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.a;
SELECT @v:=1, o.id, p.v FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.a WHERE o.id <= 5 ORDER BY o.id;

--echo # own changes in a transaction
BEGIN;
UPDATE p SET v = 'own5' WHERE id = 5;
DELETE FROM p WHERE id = 6;
UPDATE p SET id = 7007 WHERE id = 7;
INSERT INTO p VALUES (8008, 8, 'new8008');
SELECT @v:=1, id, v FROM p WHERE id = 5;
SELECT @v:=1, id, v FROM p WHERE id = 6;
SELECT @v:=1, id, v FROM p WHERE id = 7;
SELECT @v:=1, id, v FROM p WHERE id = 7007;
SELECT @v:=1, id, v FROM p WHERE id = 8008;
SELECT @v:=1, COUNT(*), SUM(LENGTH(p.v)) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.a;
ROLLBACK;
SELECT @v:=1, id, v FROM p WHERE id = 5;
SELECT @v:=1, id, v FROM p WHERE id = 6;
SELECT @v:=1, id, v FROM p WHERE id = 7;
SELECT @v:=1, id, v FROM p WHERE id = 7007;
SELECT @v:=1, id, v FROM p WHERE id = 8008;

BEGIN;
UPDATE p SET v = 'kept5' WHERE id = 5;
DELETE FROM p WHERE id = 6;
COMMIT;
SELECT @v:=1, id, v FROM p WHERE id = 5;
SELECT @v:=1, id, v FROM p WHERE id = 6;

--echo # snapshot of an open transaction against committed changes of another
--connect (c1, localhost, root,, $db)
--connect (c2, localhost, root,, $db)
--connection c1
BEGIN;
SELECT @v:=1, id, v FROM p WHERE id = 10;
--connection c2
UPDATE p SET v = 'c2_10' WHERE id = 10;
DELETE FROM p WHERE id = 11;
UPDATE p SET id = 9012 WHERE id = 12;
INSERT INTO p VALUES (9013, 13, 'c2_9013');
--connection c1
SELECT @v:=1, id, v FROM p WHERE id = 10;
SELECT @v:=1, id, v FROM p WHERE id = 11;
SELECT @v:=1, id, v FROM p WHERE id = 12;
SELECT @v:=1, id, v FROM p WHERE id = 9012;
SELECT @v:=1, id, v FROM p WHERE id = 9013;
COMMIT;
SELECT @v:=1, id, v FROM p WHERE id = 10;
SELECT @v:=1, id, v FROM p WHERE id = 11;
SELECT @v:=1, id, v FROM p WHERE id = 12;
SELECT @v:=1, id, v FROM p WHERE id = 9012;
SELECT @v:=1, id, v FROM p WHERE id = 9013;
--disconnect c1
--disconnect c2
--connection default
SELECT COUNT(*), SUM(id), SUM(LENGTH(v)) FROM p;
