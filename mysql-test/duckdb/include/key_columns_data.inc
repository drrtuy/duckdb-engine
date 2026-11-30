eval CREATE TABLE t (id INT NOT NULL PRIMARY KEY, a INT, s VARCHAR(30) COLLATE utf8mb4_uca1400_ai_ci, b BLOB, d DATE, KEY ka (a)) ENGINE=$engine;
INSERT INTO t SELECT seq, seq % 17, CONCAT('s', seq % 50), REPEAT(CHAR(65 + seq % 26), seq % 300), '2022-01-01' + INTERVAL seq % 90 DAY FROM seq_1_to_1500;
eval CREATE TABLE u (id INT NOT NULL PRIMARY KEY, tid INT, v INT, KEY kt (tid)) ENGINE=$engine;
INSERT INTO u SELECT seq, (seq * 7) % 1500 + 1, seq FROM seq_1_to_600;
