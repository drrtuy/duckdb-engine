import json
import os
from pathlib import Path
import select
import signal
import subprocess
import sys
import time
import traceback

import cdc_plugin_integration as c


SELECTION = 'cdc_test.t,crm.*'
SELECTED = ('cdc_test.t', 'crm.clients')
FROZEN_U = ['1\t100', '2\t200', '3\t300']


def rows(node):
    return {table: c.sql(node, 'SELECT * FROM ' + table + ' ORDER BY id')
            for table in SELECTED}


def checkpoint():
    exists = c.sql('target', "SELECT COUNT(*) FROM information_schema.TABLES "
                   "WHERE TABLE_SCHEMA='_duckdb_cdc' AND TABLE_NAME='checkpoints'")
    return (c.sql('target', 'SELECT sequence,file,position FROM _duckdb_cdc.checkpoints')
            if exists == ['1'] else [])


def head():
    return c.source_head()


def excluded_unchanged(name):
    c.check(name + ' excluded u untouched',
            c.sql('target', 'SELECT * FROM cdc_test.u ORDER BY id'), FROZEN_U)
    c.check(name + ' missing excluded targets never created', c.sql('target',
            "SELECT TABLE_SCHEMA,TABLE_NAME FROM information_schema.TABLES WHERE "
            "(TABLE_SCHEMA='cdc_test' AND TABLE_NAME='ignored') OR TABLE_SCHEMA='otherdb'"), [])


def drain(name):
    expected, source_head = rows('source'), head()
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        values = c.status()
        if (values['duckdb_cdc_state'] == 'RUNNING' and
                values.get('duckdb_cdc_metrics_ready') == '1' and
                values['duckdb_cdc_received'] == values['duckdb_cdc_applied'] and
                values.get('duckdb_cdc_buffered_records', '0') == '0' and
                [values['duckdb_cdc_applied_file'], values['duckdb_cdc_applied_position']] == source_head):
            c.check(name + ' selected exact rows', rows('target'), expected)
            c.check(name + ' durable checkpoint at source head', c.sql('target',
                    'SELECT file,position FROM _duckdb_cdc.checkpoints'), ['\t'.join(source_head)])
            excluded_unchanged(name)
            return values
        time.sleep(0.1)
    raise TimeoutError(name + ': ' + repr(values) + '; source head=' + repr(source_head))


def configure(selection=SELECTION, extra=()):
    c.stop('target')
    c.COMMANDS['target'] = [arg for arg in c.COMMANDS['target'] if not arg.startswith((
        '--duckdb-cdc-database=', '--duckdb-cdc-include-tables=',
        '--duckdb-cdc-spool-group-timeout-ms=', '--duckdb-cdc-spool-group-bytes='))]
    c.COMMANDS['target'] += ['--duckdb-cdc-include-tables=' + selection] + list(extra)
    c.start('target')
    c.check('restart remains disabled', c.sql('target', 'SELECT @@global.duckdb_cdc_enabled'), ['0'])


def setup():
    c.setup()
    initial = head()
    c.sql('source', 'SET SESSION sql_log_bin=0; '
          'CREATE TABLE cdc_test.ignored(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
          'INSERT INTO cdc_test.ignored VALUES(1,1000),(2,2000),(3,3000); '
          'CREATE DATABASE crm; '
          'CREATE TABLE crm.clients(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
          'CREATE TABLE crm.bad(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
          'INSERT INTO crm.clients VALUES(1,11),(2,22),(3,33); '
          'CREATE DATABASE otherdb; '
          'CREATE TABLE otherdb.ignored(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
          'INSERT INTO otherdb.ignored VALUES(1,111),(2,222),(3,333)')
    c.check('manual source bootstrap does not move initial head', head(), initial)
    c.sql('target', 'CREATE DATABASE crm; '
          'CREATE TABLE crm.clients(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=DuckDB; '
          'CREATE TABLE crm.bad(id INT PRIMARY KEY,v TINYINT UNSIGNED NOT NULL) ENGINE=DuckDB; '
          'INSERT INTO crm.clients VALUES(1,11),(2,22),(3,33)')
    configure()
    c.check('manual selected bootstrap parity', rows('target'), rows('source'))
    excluded_unchanged('bootstrap')


def expect_error(name, before_rows, before_checkpoint):
    c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=ON')
    values = c.wait_state('ERROR', allow_error=True)
    c.check(name + ' has diagnostic', bool(values['duckdb_cdc_error']))
    c.check(name + ' preserves selected rows', rows('target'), before_rows)
    c.check(name + ' preserves checkpoint', checkpoint(), before_checkpoint)
    excluded_unchanged(name)
    c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=OFF')
    c.wait_state('STOPPED', allow_error=True)


def crash_replay():
    before_rows, before_checkpoint = rows('target'), checkpoint()
    holder = subprocess.Popen(c.client('target') + ['-e',
        "LOCK TABLES _duckdb_cdc.checkpoints WRITE; SELECT 'LOCKED'; DO SLEEP(60)"],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    try:
        if not select.select([holder.stdout], [], [], 10)[0] or holder.stdout.readline().strip() != 'LOCKED':
            raise RuntimeError('checkpoint lock was not acquired')
        c.sql('source', 'BEGIN; UPDATE cdc_test.t SET v=v+47 WHERE id=1; '
              'UPDATE crm.clients SET v=v+53 WHERE id=1; '
              'UPDATE cdc_test.ignored SET v=v+59 WHERE id=1; COMMIT')
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            values = c.status()
            if values['duckdb_cdc_apply_stage'] == 'APPLYING' and int(values['duckdb_cdc_pending_records']) > 0:
                break
            time.sleep(0.02)
        else:
            raise TimeoutError('applier did not reach locked checkpoint')
        time.sleep(0.1)
        c.check('applier still active before crash', c.status()['duckdb_cdc_apply_stage'], 'APPLYING')
        c.SERVERS['target'].kill()
        c.SERVERS['target'].wait(timeout=20)
        c.check('owned target killed for recovery test', c.SERVERS['target'].returncode, -signal.SIGKILL)
        holder.wait(timeout=10)
    finally:
        if holder.poll() is None:
            holder.terminate()
            holder.wait(timeout=10)
    c.start('target')
    c.check('crash rolls back selected rows', rows('target'), before_rows)
    c.check('crash rolls back checkpoint', checkpoint(), before_checkpoint)
    c.enable()
    drain('crash replays durable selected projection exactly once')


def blocked_ddl(table):
    before_rows, before_checkpoint = rows('target'), checkpoint()
    c.sql('source', 'ALTER TABLE ' + table + ' MODIFY COLUMN v BIGINT NOT NULL')
    values = c.wait_state('ERROR', allow_error=True)
    c.check('DDL block has diagnostic', bool(values['duckdb_cdc_error']))
    c.check('DDL block preserves selected rows', rows('target'), before_rows)
    c.check('DDL block preserves checkpoint', checkpoint(), before_checkpoint)
    excluded_unchanged('DDL block')
    c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=OFF')
    c.wait_state('STOPPED', allow_error=True)


def main():
    setup()
    if '--case-folded' in sys.argv:
        for node in ('source', 'target'):
            c.check(node + ' folded case mode', c.sql(node, 'SELECT @@lower_case_table_names'), ['1'])
        configure('CDC_TEST.T,CrM.*')
        c.sql('source', 'BEGIN; UPDATE CDC_TEST.T SET v=v+61 WHERE id=1; '
              'UPDATE CRM.CLIENTS SET v=v+67 WHERE id=1; '
              'UPDATE CDC_TEST.IGNORED SET v=v+71 WHERE id=1; COMMIT')
        c.enable()
        drain('matching case modes apply mixed-case selection')
        c.disable()
        configure('crm.*,cdc_test.t,CRM.CLIENTS')
        c.enable()
        drain('case-folded canonical binding resumes')
        return
    if '--case-mismatch' in sys.argv:
        c.check('fresh source case mode', c.sql('source', 'SELECT @@lower_case_table_names'), ['1'])
        c.check('fresh target case mode', c.sql('target', 'SELECT @@lower_case_table_names'), ['0'])
        before_rows, initial_head = rows('target'), head()
        c.sql('source', 'UPDATE cdc_test.t SET v=v+123 WHERE id=1')
        c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=ON')
        values = c.wait_state('ERROR', allow_error=True)
        c.check('case mismatch diagnostic', 'lower_case_table_names' in values['duckdb_cdc_error'])
        c.check('case mismatch preserves rows', rows('target'), before_rows)
        c.check('case mismatch never advances checkpoint',
                checkpoint() in ([], ['0\t' + '\t'.join(initial_head)]))
        excluded_unchanged('case mismatch')
        c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=OFF')
        c.wait_state('STOPPED', allow_error=True)
        return

    if len(sys.argv) == 1:
        before_rows, before_checkpoint = rows('target'), checkpoint()
        configure(SELECTION, ['--duckdb-cdc-database=cdc_test'])
        expect_error('database plus include rejected before binding', before_rows, before_checkpoint)
        configure('   ')
        expect_error('explicit whitespace include rejected before binding', before_rows, before_checkpoint)
        configure('', ['--duckdb-cdc-database=cdc_test'])
        expect_error('explicit empty include cannot enable unfiltered legacy mode', before_rows, before_checkpoint)
        configure()

    c.sql('source', 'BEGIN; UPDATE cdc_test.t SET v=v+1 WHERE id=1; '
          'UPDATE cdc_test.ignored SET v=v+1 WHERE id=1; '
          'UPDATE crm.clients SET v=v+2 WHERE id=2; COMMIT')
    c.enable()
    drain('mixed cross database transaction')
    if '--minimal-image' in sys.argv:
        before_rows, before_checkpoint = rows('target'), checkpoint()
        c.sql('source', 'SET SESSION binlog_row_image=MINIMAL; UPDATE cdc_test.t SET v=v+777 WHERE id=1')
        values = c.wait_state('ERROR', allow_error=True)
        c.check('partial selected image diagnostic', 'FULL row images' in values['duckdb_cdc_error'])
        c.check('partial selected image preserves rows', rows('target'), before_rows)
        c.check('partial selected image preserves checkpoint', checkpoint(), before_checkpoint)
        return
    if '--ddl-selected' in sys.argv:
        blocked_ddl('cdc_test.t')
        return

    before_rows, before_checkpoint = rows('target'), checkpoint()
    c.sql('source', 'BEGIN; UPDATE cdc_test.u SET v=v+10; '
          'UPDATE cdc_test.ignored SET v=v+10; COMMIT; '
          'BEGIN; INSERT INTO otherdb.ignored VALUES(4,444); '
          'UPDATE otherdb.ignored SET v=v+1 WHERE id=1; '
          'DELETE FROM otherdb.ignored WHERE id=2; COMMIT')
    drain('fully excluded transactions advance checkpoint')
    c.check('fully excluded transactions preserve selected rows', rows('target'), before_rows)
    c.check('fully excluded checkpoint advanced', checkpoint() != before_checkpoint)

    c.sql('source', 'UPDATE cdc_test.t AS t JOIN cdc_test.ignored AS i ON t.id=i.id '
          'SET t.v=t.v+7,i.v=i.v+9 WHERE t.id=1')
    drain('multi table statement with excluded final row event')
    c.sql('source', 'BEGIN; '
          'INSERT INTO cdc_test.t VALUES(10,100); INSERT INTO crm.clients VALUES(10,101); '
          'INSERT INTO cdc_test.ignored VALUES(10,1000); INSERT INTO cdc_test.u VALUES(10,1000); '
          'UPDATE cdc_test.t SET id=11,v=110 WHERE id=10; '
          'UPDATE crm.clients SET id=11,v=111 WHERE id=10; '
          'UPDATE cdc_test.ignored SET id=11,v=1110 WHERE id=10; '
          'UPDATE cdc_test.u SET id=11,v=1110 WHERE id=10; COMMIT')
    drain('selected and excluded insert update primary key')
    c.sql('source', 'BEGIN; DELETE FROM cdc_test.t WHERE id=11; '
          'DELETE FROM crm.clients WHERE id=11; DELETE FROM cdc_test.ignored WHERE id=11; '
          'DELETE FROM cdc_test.u WHERE id=11; COMMIT')
    drain('selected and excluded delete')

    before_rows, before_checkpoint = rows('target'), checkpoint()
    source_before = rows('source')
    c.sql('source', 'BEGIN; UPDATE cdc_test.t SET v=v+999; '
          'UPDATE cdc_test.ignored SET v=v+999; UPDATE crm.clients SET v=v+999; ROLLBACK')
    c.check('source rollback leaves selected rows unchanged', rows('source'), source_before)
    drain('source rollback')
    c.check('source rollback leaves target unchanged', rows('target'), before_rows)
    c.check('source rollback leaves checkpoint unchanged', checkpoint(), before_checkpoint)
    c.sql('source', 'FLUSH BINARY LOGS; UPDATE crm.clients SET v=v+13 WHERE id=1')
    drain('rotation refreshes selected and excluded maps')

    c.disable()
    before_rows = rows('target')
    c.sql('source', 'BEGIN; UPDATE cdc_test.t SET v=v+17 WHERE id=2; '
          'UPDATE cdc_test.ignored SET v=v+17 WHERE id=2; COMMIT')
    c.check('OFF does not apply', rows('target'), before_rows)
    c.enable()
    drain('OFF ON catches up')
    c.disable()
    c.stop('target')
    c.sql('source', 'BEGIN; UPDATE crm.clients SET v=v+19 WHERE id=3; '
          'UPDATE otherdb.ignored SET v=v+19 WHERE id=3; COMMIT')
    c.start('target')
    c.enable()
    drain('restart catches up from original configuration')
    c.disable()

    configure('crm.clients,cdc_test.t,crm.*,cdc_test.t,crm.*')
    c.enable()
    drain('canonical equivalent reordered duplicate redundant wildcard selection resumes')
    c.disable()
    before_rows, before_checkpoint = rows('target'), checkpoint()
    c.sql('source', 'BEGIN; UPDATE cdc_test.t SET v=v+41 WHERE id=3; '
          'UPDATE cdc_test.ignored SET v=v+43 WHERE id=3; '
          'INSERT INTO crm.bad VALUES(1,256); COMMIT')
    expect_error('target column mismatch rolls back selected projection', before_rows, before_checkpoint)
    c.check('failed target table remains empty', c.sql('target', 'SELECT * FROM crm.bad'), [])
    c.sql('target', 'RENAME TABLE crm.bad TO crm.bad_wrong; '
          'CREATE TABLE crm.bad(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=DuckDB')
    c.enable()
    drain('repaired target replays failed projection once')
    c.check('replayed secondary selected table exact row', c.sql('target', 'SELECT * FROM crm.bad'), ['1\t256'])
    c.disable()
    before_rows, before_checkpoint = rows('target'), checkpoint()
    configure(SELECTION, ['--duckdb-cdc-spool-group-timeout-ms=60000',
                          '--duckdb-cdc-spool-group-bytes=4194304'])
    c.enable()
    c.sql('source', 'BEGIN; UPDATE cdc_test.t SET v=v+23 WHERE id=1; '
          'UPDATE crm.clients SET v=v+29 WHERE id=1; '
          'UPDATE cdc_test.ignored SET v=v+31 WHERE id=1; COMMIT; '
          'UPDATE otherdb.ignored SET v=v+37 WHERE id=1')
    deadline = time.monotonic() + 15
    while time.monotonic() < deadline:
        values = c.status()
        if int(values['duckdb_cdc_buffered_records']) == 2:
            break
        time.sleep(0.02)
    else:
        raise TimeoutError('two complete source transactions not buffered: ' + repr(values))
    c.disable()
    values = c.status()
    c.check('stop makes selected and excluded backlog durable',
            int(values['duckdb_cdc_received']) - int(values['duckdb_cdc_applied']), 2)
    c.check('durable backlog not applied on stop', rows('target'), before_rows)
    c.check('durable backlog checkpoint unchanged on stop', checkpoint(), before_checkpoint)

    configure('cdc_test.t')
    expect_error('changed selection rejects durable backlog', before_rows, before_checkpoint)
    configure('crm.*,cdc_test.t,crm.clients,cdc_test.t')
    c.enable()
    drain('restored canonical selection drains durable backlog without silently skipping')
    c.check('backlog changes selected rows after restore', rows('target') != before_rows)
    crash_replay()
    blocked_ddl('cdc_test.ignored')


if __name__ == '__main__':
    code = 0
    try:
        main()
        c.SUMMARY['status'] = 'pass'
    except BaseException:
        code = 1
        c.SUMMARY['status'] = 'fail'
        c.SUMMARY['error'] = traceback.format_exc()
        print(c.SUMMARY['error'], flush=True)
    finally:
        for node in reversed(list(c.SERVERS)):
            try:
                c.stop(node)
            except BaseException:
                code = 1
                c.SUMMARY['status'] = 'fail'
                c.SUMMARY.setdefault('cleanup_errors', []).append(traceback.format_exc())
        for handle in c.HANDLES:
            handle.close()
    if code == 0 and len(sys.argv) == 1:
        for scenario in ('--case-mismatch', '--case-folded', '--ddl-selected', '--minimal-image'):
            env = dict(os.environ)
            env['CDC_TEST_SOURCE_CASE_MODE'] = '1' if scenario in ('--case-mismatch', '--case-folded') else '0'
            env['CDC_TEST_TARGET_CASE_MODE'] = '1' if scenario == '--case-folded' else '0'
            result = subprocess.run([sys.executable, '-B', str(Path(__file__).resolve()), scenario],
                                    env=env, capture_output=True, text=True)
            c.SUMMARY.setdefault('isolated_scenarios', []).append({
                'scenario': scenario, 'returncode': result.returncode,
                'stdout': result.stdout, 'stderr': result.stderr})
            print(result.stdout, end='', flush=True)
            if result.returncode:
                code = 1
                c.SUMMARY['status'] = 'fail'
    (c.ROOT / 'table-filter-summary.json').write_text(json.dumps(c.SUMMARY, indent=2) + '\n')
    print(json.dumps({'status': c.SUMMARY['status'], 'checks': len(c.SUMMARY['checks']),
                      'artifacts': str(c.ROOT)}), flush=True)
    raise SystemExit(code)
