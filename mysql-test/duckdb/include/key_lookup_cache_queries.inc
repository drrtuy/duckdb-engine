--echo # ascending outer keys: windows of the primary key
SELECT @v:=1, COUNT(*), SUM(p.v), SUM(p.k) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.id;
SELECT @v:=1, COUNT(*), SUM(p.v) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.id + 1000 WHERE o.id % 3 = 0;
--echo # random outer keys: whole-table cache after repeated misses
SELECT @v:=1, COUNT(*), SUM(p.v) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.a;
SELECT @v:=1, COUNT(*), SUM(p.v), SUM(p.id) FROM o STRAIGHT_JOIN p FORCE INDEX (kk) ON p.k = o.a;
SELECT @v:=1, COUNT(*), SUM(p.v) FROM o LEFT JOIN p FORCE INDEX (kk) ON p.k = o.a;
SELECT @v:=1, COUNT(*) FROM o WHERE NOT EXISTS (SELECT 1 FROM p FORCE INDEX (kk) WHERE p.k = o.a);
--echo # collated strings and dates through the cache
SELECT @v:=1, COUNT(*), SUM(vs.v) FROM o STRAIGHT_JOIN vs FORCE INDEX (PRIMARY) ON vs.s = o.s;
SELECT @v:=1, COUNT(*), SUM(dk.v) FROM o STRAIGHT_JOIN dk FORCE INDEX (PRIMARY) ON dk.d = o.d AND dk.n = o.id % 7;
SELECT @v:=1, COUNT(*), SUM(dk.v) FROM o STRAIGHT_JOIN dk FORCE INDEX (PRIMARY) ON dk.d = o.d;
--echo # composite key, prefix lookups with an ascending last part
SELECT @v:=1, COUNT(*), SUM(ol.amt) FROM o STRAIGHT_JOIN ol FORCE INDEX (PRIMARY) ON ol.w = 1 AND ol.d = 2 AND ol.o = o.id;
SELECT @v:=1, COUNT(*), SUM(ol.amt) FROM o STRAIGHT_JOIN ol FORCE INDEX (PRIMARY) ON ol.w = 1 + o.id % 2 AND ol.d = 3 AND ol.o = o.id AND ol.n = 1;
--echo # statements that write the looked-up table do not use the cache
UPDATE o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.id SET p.v = p.v + o.id WHERE o.id < 800;
UPDATE p p1 STRAIGHT_JOIN p p2 FORCE INDEX (PRIMARY) ON p2.id = p1.id + 1 SET p1.v = p2.v WHERE p1.id < 500;
DELETE p FROM o STRAIGHT_JOIN p FORCE INDEX (kk) ON p.k = o.a WHERE o.id < 100;
INSERT INTO vs SELECT CONCAT('n', o.id), p.v FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.id WHERE o.id < 300;
SELECT @v:=1, COUNT(*), SUM(v), SUM(k) FROM p;
SELECT @v:=1, COUNT(*), SUM(v) FROM vs;
--echo # reads in a transaction after own writes
BEGIN;
UPDATE p SET v = v * 2 WHERE id <= 1500;
SELECT @v:=1, COUNT(*), SUM(p.v) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.id;
ROLLBACK;
SELECT @v:=1, COUNT(*), SUM(p.v) FROM o STRAIGHT_JOIN p FORCE INDEX (PRIMARY) ON p.id = o.id;
