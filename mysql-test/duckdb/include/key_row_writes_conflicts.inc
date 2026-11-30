--connect (c1, localhost, root,, key_d)
--connect (c2, localhost, root,, key_d)
--echo # update against an uncommitted update
--connection c1
BEGIN;
eval UPDATE p SET a = 1001 WHERE id = $rw_base + 1;
--connection c2
BEGIN;
--error 1296
eval UPDATE p SET a = 1002 WHERE id = $rw_base + 1;
--error 1296
eval SELECT id, a FROM p WHERE id = $rw_base + 1;
ROLLBACK;
--connection c1
COMMIT;
eval SELECT id, a FROM p WHERE id = $rw_base + 1;

--echo # delete against an uncommitted delete
--connection c1
BEGIN;
eval DELETE FROM p WHERE id = $rw_base + 2;
--connection c2
BEGIN;
--error 1296
eval DELETE FROM p WHERE id = $rw_base + 2;
ROLLBACK;
--connection c1
COMMIT;
eval SELECT COUNT(*) FROM p WHERE id = $rw_base + 2;

--echo # update against an update committed after the snapshot
--connection c2
BEGIN;
eval SELECT id, a FROM p WHERE id = $rw_base + 3;
--connection c1
eval UPDATE p SET a = 1003 WHERE id = $rw_base + 3;
--connection c2
--error 1296
eval UPDATE p SET a = 1004 WHERE id = $rw_base + 3;
--disable_abort_on_error
COMMIT;
--enable_abort_on_error
eval SELECT id, a FROM p WHERE id = $rw_base + 3;

--echo # update against an uncommitted delete
--connection c1
BEGIN;
eval DELETE FROM p WHERE id = $rw_base + 4;
--connection c2
BEGIN;
eval UPDATE p SET a = 1005 WHERE id = $rw_base + 4;
COMMIT;
--connection c1
COMMIT;
eval SELECT id, a FROM p WHERE id = $rw_base + 4;

--echo # delete against an uncommitted update
--connection c1
BEGIN;
eval UPDATE p SET a = 1006 WHERE id = $rw_base + 5;
--connection c2
BEGIN;
eval DELETE FROM p WHERE id = $rw_base + 5;
COMMIT;
--connection c1
COMMIT;
eval SELECT id, a FROM p WHERE id = $rw_base + 5;

--echo # statements after a conflict in the same transaction
--connection c1
BEGIN;
eval UPDATE p SET a = 1007 WHERE id = $rw_base + 6;
--connection c2
BEGIN;
eval UPDATE p SET a = 1008 WHERE id = $rw_base + 7;
--error 1296
eval UPDATE p SET a = 1008 WHERE id = $rw_base + 6;
--error 1296
eval UPDATE p SET a = 1009 WHERE id = $rw_base + 8;
--disable_abort_on_error
COMMIT;
--enable_abort_on_error
--connection c1
COMMIT;
eval SELECT id, a FROM p WHERE id BETWEEN $rw_base + 6 AND $rw_base + 8 ORDER BY id;
--disconnect c1
--disconnect c2
--connection default
