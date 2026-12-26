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
INSERT INTO u (id,n) SELECT seq+6, NULLIF(CAST(seq AS SIGNED) % 5, 0)-2 FROM seq_1_to_4096;
select n from u where id<=16 intersect select n from u where id>16 order by 1;
select n from u where id<=16 intersect all select n from u where id>16 order by 1;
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
--echo # Dates, numbers and bytes that are kept as text
eval CREATE TABLE x (id INT PRIMARY KEY, a VARCHAR(30), h VARCHAR(30), z DATE, dt DATETIME(3), ts TIMESTAMP NULL, vb VARBINARY(20), b8 BIT(8), n INT, big BIGINT, st ENUM('new','paid','done')) ENGINE=$engine;
INSERT INTO x VALUES (1,'2024-01-31','2024-01-31 10:20:30','2024-01-31','2024-01-31 10:20:30','2024-01-31 10:20:30','Ab',b'101',15,-155,'paid'),
  (2,'2024-2-9','2024-02-09 00:00:00','2024-02-09','2024-02-09','2024-02-09','aB9',b'1',-5,1234567890123,'new'), (3,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL,NULL),
  (4,'2024-03-01','2024-03-01 23:59:59','2024-03-01','2024-03-01 23:59:59','2024-03-01 23:59:59','',b'11111111',50,55,'done');
select id, cast(a as date), cast(h as datetime), date(h), cast(h as time), datediff(a,'2024-01-01'), datediff(z,h), to_days(a), yearweek(a) from x order by id;
select id from x where z=a order by id;
select id from x where ts=h and z in (a,'2024-02-09') order by id;
select x.id, y.id from x join x y on x.z=y.a order by 1, 2;
select count(*) from x join (select concat(z) t, count(*) n from x group by t) y on x.z=cast(y.t as date);
select sum(datediff(dt,cast(t as date))) from (select dt, concat(z) t from x) q;
select date(concat(z)) k, count(*) from x group by k order by k;
select id, unix_timestamp(dt), unix_timestamp(h) from x order by id;
select id, concat(vb,'x'), cast(vb as char), concat_ws('-',vb,id) from x order by id;
select id from x where b8=b'101' or b8<>b'1' order by id;
select id, round(big,-2), round(n,-1), strcmp(n,'15'), strcmp(a,n), strcmp(n,3), strcmp('AB9',vb), from_base64(to_base64(a)) from x order by id;
select avg(bit_count(id)), avg(ord(a)), max(ord(a)) from x;
select id, a regexp '[[:punct:]]', h regexp '^[[:punct:][:digit:][:space:]]+$', concat(a,'+') regexp '[[:punct:]]$', a regexp '[[:xdigit:]]{4}' from x order by id;
select st, group_concat(distinct n order by n desc), group_concat(distinct a order by a separator '|') from x group by st order by st;
SET group_concat_max_len= 11;
--disable_warnings
select group_concat(a order by id), group_concat(distinct 'éé' separator '') from x;
--enable_warnings
SET group_concat_max_len= DEFAULT;
select x.id, y.id from x join x y on x.id=y.id+1 where x.st<>y.st and x.id<100 order by 1, 2;
select id, ifnull(z,''), coalesce(ts,'none'), if(n>5,z,'-'), length(ifnull(z,'')) from x order by id;
select ifnull(z,'') k, count(*) from x where ifnull(z,'')<>'2024-02-09' group by k order by k;
select sum(ifnull(n,'07')), avg(concat(n)) from x;
select id, median(n) over (), median(n/4) over (partition by n>0) from x order by id;
--echo # One text that DuckDB would read in another way
INSERT INTO x (id, a, z, vb) VALUES (5,'20240301','2024-03-01',x'00ff');
select id, cast(a as date) from x order by id;
select id, cast(a as date) from x where id<5 order by id;
select id from x where z=a order by id;
select id, hex(concat(vb,'x')) from x order by id;
select sum(st), avg(st) from x;
select id, concat(median(n) over ()) from x where id<5 order by id;
with recursive r as (select 1 n union all select n+1 from r where n<5) select sum(n) from r;
DROP TABLE x;
--echo # Texts that are equal
eval CREATE TABLE e (id INT PRIMARY KEY, s VARCHAR(20), g VARCHAR(20) COLLATE utf8mb4_general_ci, n VARCHAR(20) COLLATE utf8mb4_uca1400_nopad_ai_ci, c VARCHAR(20) COLLATE utf8mb4_uca1400_as_cs, w VARCHAR(20) COLLATE utf8mb4_german2_ci) ENGINE=$engine;
INSERT INTO e (id, s) VALUES (1,'a'), (2,'A '), (3,'ä'), (4,'ae'), (5,'æ'), (6,'ß'), (7,'ss'), (8,'s'), (9,''), (10,' '), (11,'a\t'), (12,'aя'), (13,'Aя '), (14,'1'), (15,'１'), (16,'a-b'), (17,'ab'), (18,NULL), (19,'😀'), (20,'😁');
UPDATE e SET g=s, n=s, c=s, w=s;
select min(id), count(*) from e group by s order by 1;
select min(id), count(*) from e group by g order by 1;
select min(id), count(*) from e group by n order by 1;
select min(id), count(*) from e group by c order by 1;
select min(id), count(*) from e group by w order by 1;
select x.id, y.id from e x join e y on x.s=y.s and x.id<y.id order by 1, 2;
select count(*) from (select s from e except select s from e where id%2) q;
DROP TABLE e;
