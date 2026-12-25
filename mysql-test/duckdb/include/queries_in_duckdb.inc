# The queries of queries_in_duckdb.test on tables of $engine
--echo # $engine
eval CREATE TABLE u (id INT PRIMARY KEY, s VARCHAR(40), n INT, d DATE, dt DATETIME, tm TIME, y YEAR, b VARCHAR(40) COLLATE utf8mb4_bin, p DECIMAL(10,2)) ENGINE=$engine;
INSERT INTO u VALUES (1,'O\'Brien',5,'2024-01-01','2024-01-01 10:00:00','100:00:00',2024,'a\\b',1.5),
  (2,'line\nb\tc',6,'2024-02-01','2024-02-01 23:00:00','01:00:00',1999,'10%',2), (3,'50% off',7,NULL,NULL,NULL,NULL,'10\\%',3),
  (4,'5_x',-1,'2024-01-01','2024-01-01 10:00:00','100:00:00',2001,'x"y',-1.5), (5,'say "hi"',0,'2024-01-01','2024-01-01 00:00:00',NULL,2020,'٣ é Я',0),
  (6,'c:\\dir',3,NULL,NULL,NULL,2020,' a1',9);
eval CREATE TABLE t2 (id INT PRIMARY KEY, z INT(6) ZEROFILL, zu INT UNSIGNED ZEROFILL, js LONGTEXT, d DATE) ENGINE=$engine;
INSERT INTO t2 VALUES (1,5,7,'{"a": 1}','2024-01-05'), (2,42,0,'{"a": 2.5}','2024-12-30'), (3,NULL,NULL,NULL,NULL), (4,0,1234567,'{"b": 3}','2023-01-01');
select id from u where s='O\'Brien';
select id from u where s="O'Brien";
select id from u where s="say \"hi\"";
select id from u where s='say "hi"' or s="say ""hi""";
select id from u where s='line\nb\tc';
select id from u where s="c:\\dir";
select id from u where s like '50\% %';
select id from u where s like '%\_%';
select id from u where s like "%\\\\%";
select id from u where b like '10\\%';
select id from u where b like '10\%';
select id from u where b like '%\\\\%';
select id from u where b like '%\\%';
select id from u where s not like '%\_x' order by id;
select id from u where s like concat('5','\_','%');
select id from u where s like '5|_x' escape '|';
select "it's" x, 'a\qb', '\%', '\_', 'a''b', "a""b" from u where id=1;
select id from u where b="x\"y" and s<>"";
select count(*) as "n" from u;
select id, nullif(nullif(nullif(nullif(n,5),6),7),0) from u order by id;
select id, nullif(nullif(nullif(s,'c:\\dir'),'5_X'),'50% OFF') from u order by id;
select id, nullif(nullif(p,1.5),'2') from u order by id;
select id from u where nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(nullif(n=round(0),14),13),12),11),10),9),8),7),6),5),4),3),2),1);
select id, nullif(nullif(d,'2024-02-01'),'2024-03-01'), nullif(nullif(y,2020),1999) from u order by id;
select n & ~4, ~n from u order by id;
select id from u where ~n = -6;
select id from u where ~n in (18446744073709551610, 5) or ~n between 1 and 18446744073709551609 order by id;
select id from u where n & ~4 = 1 order by id;
select avg(hour(dt)) from u;
select concat('Y',y), ifnull(y,'-') from u order by id;
select id from u where b regexp '[[:digit:]]' order by id;
select id from u where b regexp '\\d' order by id;
select id from u where b regexp '^\\s' order by id;
select id from u where b regexp '[[:space:][:digit:]]{2}' order by id;
select id from u where b regexp '[[:alpha:]] [[:alpha:]]$' order by id;
select id from u where s regexp '^\\w+$' or s regexp '[^[:alnum:] ]' order by id;
select id from u where s regexp '[:,;%]' order by id;
select id, regexp_replace(s,'[[:space:]]+','_'), regexp_substr(b,'\\w+'), regexp_instr(s,'\\W') from u order by id;
select id from u where (n,s)=(5,'o\'brien');
select id from u where (n,d) in ((5,'2024-01-01'),(6,'2024-02-01')) order by id;
select id from u where (n,s)<>(5,'x') order by id;
select id from u where (y,id)>(2020,5) order by id;
select id from u where n <=> null or d <=> null order by id;
select z+1 a, zu*2 b, z=5, z in (5,42), z>'5' from t2 order by id;
select sum(z), count(distinct z), avg(zu) from t2 where z between 5 and 50;
select id from t2 where json_extract(js,'\$.a') in (1,2.5) order by id;
select date_format(d,'%x-%v'), date_format(d,'%X-%V'), date_format(d,'%u %U') from t2 order by id;
select date_format(d,'%Y-%u') w, count(*) from t2 group by w order by w;
select timestampdiff(day,'2024-01-01',d), timestampdiff(hour,d,'2024-06-01 12:00:00') from t2 order by id;
select id, greatest(s,'O'), least('O\'BRIEN',s) from u order by id;
select id from u where greatest(s,'C:\\DIR') = 'c:\\dir' or least('A',s) < 'A' order by id;
select sum(~n & 1), bit_or(~n & 3), sum(n & ~1) from u;
select id, ~n | 3, ~n >> 1, ~n & 3 | 1 from u order by id;
select id from u where s in (select s from u where id > 2 except select b from u) order by id;
select id from u where s not in (select 'O\'BRIEN' from u intersect select s from u) order by id;
select id from u where b not in (select 'A\\B' from u except select s from u) order by id;
select extract(hour from cast(dt as time)) h from u where id=1;
select id, mod(p/7,1), (p/7) % 0.1, p/3 div 1 from u order by id;
select id, cast(s as binary), hex(cast(b as binary)) from u order by id;
select id, s, count(*) from u group by id, s order by id;
select t2.id, s, b, sum(z) from t2 join u on u.id = t2.id group by t2.id, s, b order by t2.id;
select a.id, u.s, count(*) from t2 a left join u on u.id = a.id and u.n > 5 group by a.id, u.s order by a.id;
select count(*) from (select s from u intersect all select upper(b) from u) q;
select count(*) from (select s from u union all select s from u except all select upper(s) from u) q;
select id, dt + interval 1.5 hour, d - interval 2.5 day from u order by id;
eval CREATE TABLE f (id INT PRIMARY KEY, x VARCHAR(20), f VARCHAR(20)) ENGINE=$engine;
INSERT INTO f VALUES (1,'2024-05-06','%Y-%m-%d'), (2,'06.05.24','%d.%m.%y'), (3,'x','%Y-%m-%d'), (4,NULL,NULL);
select id, str_to_date(x, f) from f order by id;
DROP TABLE f;
--echo # Written or grouped in another way than in DuckDB
select 'a'"b", "a"'b', s"41" from u where id=1;
select id from u where (id,b) in ((1,'x'),(2,0)) order by id;
select id from u where (id,b) not in ((1,'x'),(2,0)) order by id;
select id from u where b like '%\\' order by id;
select 3 ^ ~n from u order by id;
select id from u where n = 5 <=> 1 order by id;
select hex(x) from (select max(b'1000001') x from u) q;
select b'1000001' x from u where id=1;
select id from u where s = nullif('5_X ','5_x');
select id from u where s = nullif('5_X ','5_y');
--echo # EXTRACT without a TIME longer than a day
delete from u where hour(tm) > 23;
select id, extract(hour from tm), extract(hour_minute from tm) from u order by id;
DROP TABLE u, t2;
--echo # The date 0000-00-00 and years of two digits
eval CREATE TABLE z (id INT PRIMARY KEY, d DATE, dt DATETIME, s VARCHAR(9)) ENGINE=$engine;
INSERT INTO z VALUES (1,'2001-04-15','2001-04-15 10:00:00','a');
select week(d), month(dt), weekday(d), last_day(d), date_format(dt,'%m') from z where s="a";
select id from z where d between "2001-4-15" and "01-4-15";
select id from z where dt < '1-1-1';
SET sql_mode= '';
--disable_warnings
INSERT INTO z VALUES (2,'0000-00-00','0000-00-00','b');
--enable_warnings
SET sql_mode= DEFAULT;
select id, week(d), month(dt), weekday(d), dayofweek(d), dayofyear(d), last_day(d), quarter(d), to_days(d), yearweek(dt), date_format(dt,'%Y %m') from z order by id;
select id, year(d), d, ifnull(d,1) from z where d = '0000-00-00' or month(d) = 0 order by id;
DROP TABLE z;
