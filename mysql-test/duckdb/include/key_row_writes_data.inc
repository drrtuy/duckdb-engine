eval CREATE TABLE p (id INT NOT NULL PRIMARY KEY, a INT, s VARCHAR(20),
  d DECIMAL(10,2), dt DATETIME(6), tm TIME, b BLOB, f DOUBLE, u INT,
  nn INT NOT NULL DEFAULT 0, UNIQUE KEY (u)) ENGINE=$engine;
INSERT INTO p SELECT seq, seq % 10, CONCAT('s', seq), seq * 1.5,
  '2020-01-01 00:00:00' + INTERVAL seq MINUTE, SEC_TO_TIME(seq * 61),
  REPEAT('b', seq % 5), seq / 4, seq, seq FROM seq_1_to_200;
eval CREATE TABLE q (id INT NOT NULL PRIMARY KEY, x INT) ENGINE=$engine;
INSERT INTO q SELECT seq, seq * 100 FROM seq_1_to_5;
SET @rw_req= @@GLOBAL.duckdb_require_primary_key;
SET GLOBAL duckdb_require_primary_key= OFF;
eval CREATE TABLE nk (id INT NOT NULL, a INT) ENGINE=$engine;
SET GLOBAL duckdb_require_primary_key= @rw_req;
INSERT INTO nk SELECT seq, seq FROM seq_1_to_5;
eval CREATE TABLE ck (x INT NOT NULL, y INT NOT NULL, a INT,
  PRIMARY KEY (x, y)) ENGINE=$engine;
INSERT INTO ck SELECT seq % 3, seq, seq FROM seq_1_to_9;
