--echo # IN lists: up to 16 keys run as one UNION ALL, more as one IN list
SELECT @v:=1, COUNT(*), SUM(id) FROM sk FORCE INDEX (ks) WHERE s IN ('abc1','ABC2','äbc3','X4','ss','ß','x 0','Abc5','abc6','abc7','x8','x1','äBc2','abc0','zz','','y','abc3 ','x2','äbc5');
SELECT @v:=1, COUNT(*), SUM(id) FROM sk FORCE INDEX (ka) WHERE a IN (1,4,7,10,13,16,19,22,25,28,31,34,37,40,43,46,49,52,55,58);
SELECT @v:=1, COUNT(*), SUM(id) FROM sk FORCE INDEX (ka) WHERE a IN (1, 2, 3) OR a > 30 OR a IS NULL;
SELECT @v:=1, COUNT(*), SUM(id) FROM sk FORCE INDEX (ka) WHERE a BETWEEN 0 AND 1 OR a BETWEEN 2 AND 3 OR a BETWEEN 4 AND 5 OR a BETWEEN 6 AND 7 OR a BETWEEN 8 AND 9 OR a BETWEEN 10 AND 11 OR a BETWEEN 12 AND 13 OR a BETWEEN 14 AND 15 OR a BETWEEN 16 AND 17 OR a BETWEEN 18 AND 19 OR a BETWEEN 20 AND 21 OR a BETWEEN 22 AND 23 OR a BETWEEN 24 AND 25 OR a BETWEEN 26 AND 27 OR a BETWEEN 28 AND 29 OR a BETWEEN 30 AND 31 OR a BETWEEN 32 AND 33 OR a BETWEEN 34 AND 35 OR a BETWEEN 36 AND 37 OR a BETWEEN 38 AND 39;
SELECT @v:=1, k, v FROM vu WHERE k IN ('ABC','x','SSE','a','ae','Y','abe','', 'äbf','q','r','s','t','u','v','w','zz','ß') ORDER BY v;
SELECT @v:=1, k, v FROM vu WHERE k IN ('ABC','x','SSE') ORDER BY v;
SELECT @v:=1, COUNT(*), SUM(v) FROM dt WHERE d IN ('2020-01-01','2020-01-02','2020-01-03','2020-01-04','2020-01-05','2020-01-06','2020-01-07','2020-01-08','2020-01-09','2020-01-10','2020-01-11','2020-01-12','2020-01-13','2020-01-14','2020-01-15','2020-01-16','2020-01-17','2020-01-18');
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE (a, b) IN ((1,1),(2,2),(3,3),(4,4),(5,5),(6,6),(7,7),(8,8),(9,9),(10,10),(11,11),(12,12),(13,13),(14,14),(15,15),(16,16),(17,17),(18,18),(1,51),(2,52),(3,53));
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE (a, b) IN ((1,1),(2,2),(3,53));
--echo # nested loop joins, one lookup per row
SET join_cache_level = 2;
SELECT @v:=1, COUNT(*), SUM(sk.id) FROM sk STRAIGHT_JOIN ii FORCE INDEX (PRIMARY) ON ii.a = sk.a AND ii.b = sk.id WHERE sk.id < 400;
SELECT @v:=1, COUNT(*), SUM(sk.id) FROM ii STRAIGHT_JOIN sk FORCE INDEX (ka) ON sk.a = ii.a WHERE ii.b < 30;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 STRAIGHT_JOIN sk s2 FORCE INDEX (ks) ON s2.s = s1.s WHERE s1.id < 50;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 STRAIGHT_JOIN sk s2 FORCE INDEX (kas) ON s2.a = s1.a AND s2.s = s1.s WHERE s1.id < 500;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 LEFT JOIN sk s2 FORCE INDEX (uu) ON s2.u = s1.id WHERE s1.id < 300;
SELECT @v:=1, COUNT(*), SUM(dt.v) FROM sk STRAIGHT_JOIN dt FORCE INDEX (PRIMARY) ON dt.d = sk.d WHERE sk.id < 100;
SELECT @v:=1, COUNT(*), SUM(dc.v) FROM sk STRAIGHT_JOIN dc FORCE INDEX (PRIMARY) ON dc.k = sk.a WHERE sk.id < 200;
SELECT @v:=1, COUNT(*), SUM(vu.v) FROM sk STRAIGHT_JOIN vu FORCE INDEX (PRIMARY) ON vu.k = sk.s WHERE sk.id < 200;
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE a IN (SELECT a FROM sk WHERE id < 5);
--echo # batched key access, join_cache_level = 6
SET join_cache_level = 6;
SELECT @v:=1, COUNT(*), SUM(sk.id) FROM sk STRAIGHT_JOIN ii FORCE INDEX (PRIMARY) ON ii.a = sk.a AND ii.b = sk.id WHERE sk.id < 400;
SELECT @v:=1, COUNT(*), SUM(sk.id) FROM ii STRAIGHT_JOIN sk FORCE INDEX (ka) ON sk.a = ii.a WHERE ii.b < 30;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 STRAIGHT_JOIN sk s2 FORCE INDEX (ks) ON s2.s = s1.s WHERE s1.id < 50;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 STRAIGHT_JOIN sk s2 FORCE INDEX (kas) ON s2.a = s1.a AND s2.s = s1.s WHERE s1.id < 500;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 LEFT JOIN sk s2 FORCE INDEX (uu) ON s2.u = s1.id WHERE s1.id < 300;
SELECT @v:=1, COUNT(*), SUM(dt.v) FROM sk STRAIGHT_JOIN dt FORCE INDEX (PRIMARY) ON dt.d = sk.d WHERE sk.id < 100;
SELECT @v:=1, COUNT(*), SUM(dc.v) FROM sk STRAIGHT_JOIN dc FORCE INDEX (PRIMARY) ON dc.k = sk.a WHERE sk.id < 200;
SELECT @v:=1, COUNT(*), SUM(vu.v) FROM sk STRAIGHT_JOIN vu FORCE INDEX (PRIMARY) ON vu.k = sk.s WHERE sk.id < 200;
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE a IN (SELECT a FROM sk WHERE id < 5);
--echo # batched key access with hashed keys, join_cache_level = 8
SET join_cache_level = 8;
SELECT @v:=1, COUNT(*), SUM(sk.id) FROM sk STRAIGHT_JOIN ii FORCE INDEX (PRIMARY) ON ii.a = sk.a AND ii.b = sk.id WHERE sk.id < 400;
SELECT @v:=1, COUNT(*), SUM(sk.id) FROM ii STRAIGHT_JOIN sk FORCE INDEX (ka) ON sk.a = ii.a WHERE ii.b < 30;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 STRAIGHT_JOIN sk s2 FORCE INDEX (ks) ON s2.s = s1.s WHERE s1.id < 50;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 STRAIGHT_JOIN sk s2 FORCE INDEX (kas) ON s2.a = s1.a AND s2.s = s1.s WHERE s1.id < 500;
SELECT @v:=1, COUNT(*), SUM(s2.id) FROM sk s1 LEFT JOIN sk s2 FORCE INDEX (uu) ON s2.u = s1.id WHERE s1.id < 300;
SELECT @v:=1, COUNT(*), SUM(dt.v) FROM sk STRAIGHT_JOIN dt FORCE INDEX (PRIMARY) ON dt.d = sk.d WHERE sk.id < 100;
SELECT @v:=1, COUNT(*), SUM(dc.v) FROM sk STRAIGHT_JOIN dc FORCE INDEX (PRIMARY) ON dc.k = sk.a WHERE sk.id < 200;
SELECT @v:=1, COUNT(*), SUM(vu.v) FROM sk STRAIGHT_JOIN vu FORCE INDEX (PRIMARY) ON vu.k = sk.s WHERE sk.id < 200;
SELECT @v:=1, COUNT(*), SUM(v) FROM ii WHERE a IN (SELECT a FROM sk WHERE id < 5);
SET join_cache_level = DEFAULT;
