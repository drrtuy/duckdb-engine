# The database test has latin1 in MariaDB 11.4. Ends with restore_test_db.inc.
--disable_query_log
let $test_db_collation= `SELECT default_collation_name FROM information_schema.schemata WHERE schema_name = 'test'`;
ALTER DATABASE test COLLATE utf8mb4_uca1400_ai_ci;
USE test;
--enable_query_log
