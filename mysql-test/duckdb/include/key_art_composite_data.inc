eval CREATE TABLE ol (w INT NOT NULL, d TINYINT NOT NULL, o INT NOT NULL, n SMALLINT NOT NULL, i INT NOT NULL, amt DECIMAL(6,2), PRIMARY KEY (w, d, o, n)) ENGINE=$engine;
INSERT INTO ol SELECT 1 + s.seq % 3, 1 + (s.seq div 3) % 4, s.seq div 12, n.seq, (s.seq * 37 + n.seq) % 5000 + 1, (s.seq * n.seq) % 1000 / 10 FROM seq_0_to_5999 s, seq_1_to_4 n WHERE n.seq <= 1 + s.seq % 4;
eval CREATE TABLE st (w INT NOT NULL, i INT UNSIGNED NOT NULL, q INT, PRIMARY KEY (w, i)) ENGINE=$engine;
INSERT INTO st SELECT w.seq, i.seq, (w.seq * 7 + i.seq * 13) % 100 FROM seq_1_to_3 w, seq_1_to_5000 i;
INSERT INTO st VALUES (-5, 0, 1), (-5, 4294967295, 2), (2147483647, 7, 3);
eval CREATE TABLE ord (w INT NOT NULL, d INT NOT NULL, id INT NOT NULL, c INT NOT NULL, q2 INT, dt DATE NOT NULL, PRIMARY KEY (w, d, id), KEY kc (w, d, c, id), KEY kq (q2)) ENGINE=$engine;
INSERT INTO ord SELECT 1 + seq % 2, 1 + (seq div 2) % 5, seq, (seq * 11) % 300, IF(seq % 3 = 0, NULL, seq % 50), '2021-01-01' + INTERVAL seq % 400 DAY FROM seq_1_to_4000;
eval CREATE TABLE dk (d DATE NOT NULL, x DECIMAL(10,2) NOT NULL, v INT, PRIMARY KEY (d, x)) ENGINE=$engine;
INSERT INTO dk SELECT '2020-01-01' + INTERVAL seq % 60 DAY, (seq % 7) - 3.25, seq FROM seq_1_to_420;
