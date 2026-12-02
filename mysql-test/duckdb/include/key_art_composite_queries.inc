SELECT @v:=1, w, d, o, n, i, amt FROM ol WHERE w = 2 AND d = 3 AND o = 100 AND n = 2;
SELECT @v:=1, w, d, o, n, i, amt FROM ol WHERE w = 2 AND d = 3 AND o = 100 ORDER BY n;
SELECT @v:=1, COUNT(*), SUM(amt), SUM(i) FROM ol WHERE w = 1 AND d = 2;
SELECT @v:=1, COUNT(*), SUM(i) FROM ol WHERE w = 3 AND d = 4 AND o BETWEEN 100 AND 120;
SELECT @v:=1, COUNT(*), SUM(i) FROM ol WHERE w = 3 AND d = 4 AND o > 100 AND o < 120;
SELECT @v:=1, COUNT(*), SUM(i) FROM ol WHERE w = 3 AND d = 4 AND o >= 495;
SELECT @v:=1, COUNT(*), SUM(i) FROM ol WHERE w = 3 AND d = 4 AND o < 3;
SELECT @v:=1, COUNT(*) FROM ol WHERE w = 3 AND d = 4 AND o = 100 AND n > 1;
SELECT @v:=1, COUNT(*) FROM ol WHERE w = 9 AND d = 1;
SELECT @v:=1, w, i, q FROM st WHERE w = 2 AND i = 4000;
SELECT @v:=1, w, i, q FROM st WHERE w = -5 AND i = 4294967295;
SELECT @v:=1, w, i, q FROM st WHERE w = -5 AND i = 0;
SELECT @v:=1, w, i, q FROM st WHERE w = 2147483647 AND i = 7;
SELECT @v:=1, w, i, q FROM st WHERE w = -5 ORDER BY i;
SELECT @v:=1, COUNT(*), SUM(q) FROM st WHERE w = 1 AND i BETWEEN 10 AND 900;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 5001;
SELECT @v:=1, w, d, id, c FROM ord FORCE INDEX (kc) WHERE w = 1 AND d = 2 AND c = 77 ORDER BY id;
SELECT @v:=1, w, d, id, c, dt FROM ord FORCE INDEX (kc) WHERE w = 2 AND d = 5 AND c = 120 AND id > 1000 ORDER BY id;
SELECT @v:=1, COUNT(*) FROM ord FORCE INDEX (kc) WHERE w = 2 AND d = 5 AND c BETWEEN 10 AND 20;
SELECT @v:=1, COUNT(*), SUM(id) FROM ord FORCE INDEX (kq) WHERE q2 = 7;
SELECT @v:=1, COUNT(*) FROM ord FORCE INDEX (kq) WHERE q2 IS NULL;
SELECT @v:=1, d, x, v FROM dk WHERE d = '2020-01-05' AND x = -1.25;
SELECT @v:=1, d, x, v FROM dk WHERE d = '2020-01-05' ORDER BY x;
SELECT @v:=1, COUNT(*), SUM(v) FROM dk WHERE d = '2020-02-01' AND x BETWEEN -2 AND 1;
SELECT @v:=1, COUNT(*), SUM(v) FROM dk WHERE d BETWEEN '2020-01-10' AND '2020-01-12';
SELECT @v:=1, COUNT(DISTINCT st.i), SUM(st.q) FROM ol STRAIGHT_JOIN st FORCE INDEX (PRIMARY) ON st.w = ol.w AND st.i = ol.i WHERE ol.w = 2 AND ol.d = 1 AND ol.o >= 200 AND ol.o < 220 AND st.q < 50;
SELECT @v:=1, COUNT(*), SUM(o.c) FROM ol STRAIGHT_JOIN ord o FORCE INDEX (PRIMARY) ON o.w = ol.w AND o.d = ol.d AND o.id = ol.o WHERE ol.w = 1 AND ol.d = 1 AND ol.o < 200;
SELECT i, amt FROM ol WHERE w = 2 AND d = 3 AND o = 100 AND n = 2;
SELECT SUM(amt) FROM ol WHERE w = 2 AND d = 3 AND o = 100;
SELECT id FROM ord WHERE w = 1 AND d = 3 AND c = 33 ORDER BY id DESC LIMIT 1;
SELECT q FROM st WHERE i = 4000 AND w = 2;
SELECT MIN(o) FROM ol WHERE w = 1 AND d = 4;

--echo # own changes in a transaction
BEGIN;
UPDATE st SET q = 999 WHERE w = 1 AND i = 10;
DELETE FROM st WHERE w = 1 AND i = 11;
UPDATE st SET i = 9012 WHERE w = 1 AND i = 12;
UPDATE ol SET amt = 5.55 WHERE w = 1 AND d = 1 AND o = 5;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 10;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 11;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 12;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 9012;
SELECT @v:=1, COUNT(*), SUM(amt) FROM ol WHERE w = 1 AND d = 1 AND o = 5;
ROLLBACK;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 10;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 11;
SELECT @v:=1, w, i, q FROM st WHERE w = 1 AND i = 12;
SELECT @v:=1, COUNT(*), SUM(amt) FROM ol WHERE w = 1 AND d = 1 AND o = 5;

--echo # snapshot of an open transaction against committed changes of another
--connect (c1, localhost, root,, $db)
--connect (c2, localhost, root,, $db)
--connection c1
BEGIN;
SELECT @v:=1, w, i, q FROM st WHERE w = 3 AND i = 20;
--connection c2
UPDATE st SET q = -1 WHERE w = 3 AND i = 20;
DELETE FROM st WHERE w = 3 AND i = 21;
UPDATE st SET w = 4 WHERE w = 3 AND i = 22;
DELETE FROM ol WHERE w = 3 AND d = 2 AND o = 7;
UPDATE ord SET c = 299 WHERE w = 1 AND d = 1 AND id = 10;
--connection c1
SELECT @v:=1, w, i, q FROM st WHERE w = 3 AND i = 20;
SELECT @v:=1, w, i, q FROM st WHERE w = 3 AND i = 21;
SELECT @v:=1, w, i, q FROM st WHERE w = 3 AND i = 22;
SELECT @v:=1, w, i, q FROM st WHERE w = 4 AND i = 22;
SELECT @v:=1, COUNT(*) FROM ol WHERE w = 3 AND d = 2 AND o = 7;
SELECT @v:=1, id, c FROM ord FORCE INDEX (kc) WHERE w = 1 AND d = 1 AND c = 299 ORDER BY id;
COMMIT;
SELECT @v:=1, w, i, q FROM st WHERE w = 3 AND i = 20;
SELECT @v:=1, w, i, q FROM st WHERE w = 3 AND i = 21;
SELECT @v:=1, w, i, q FROM st WHERE w = 4 AND i = 22;
SELECT @v:=1, COUNT(*) FROM ol WHERE w = 3 AND d = 2 AND o = 7;
SELECT @v:=1, id, c FROM ord FORCE INDEX (kc) WHERE w = 1 AND d = 1 AND c = 299 ORDER BY id;
--disconnect c1
--disconnect c2
--connection default
SELECT COUNT(*), SUM(q), SUM(i) FROM st;
SELECT COUNT(*), SUM(c) FROM ord;
