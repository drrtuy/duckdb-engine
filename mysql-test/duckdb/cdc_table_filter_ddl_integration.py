import json
import os
from pathlib import Path
import queue
import signal
import subprocess
import sys
import threading
import time
import traceback

import cdc_plugin_integration as c
import cdc_table_filter_integration as f


SELECTION = 'cdc_test.t,cdc_test.incoming,crm.*'
SESSIONS = []
JOURNAL = 'SELECT * FROM _duckdb_cdc.ddl_recovery'


class Session:
    def __init__(self):
        self.proc = subprocess.Popen(c.client('target'), stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1)
        self.lines = queue.Queue()
        self.count = 0
        self.reader = threading.Thread(target=self.read, daemon=True)
        self.reader.start()
        SESSIONS.append(self)

    def read(self):
        for line in self.proc.stdout:
            self.lines.put(line.rstrip('\n'))
        self.lines.put(None)

    def execute(self, query):
        self.count += 1
        marker = 'filter_ddl_lock_' + str(self.count)
        self.proc.stdin.write(query + "; SELECT '" + marker + "';\n")
        self.proc.stdin.flush()
        while True:
            line = self.lines.get(timeout=15)
            if line is None or line.startswith('ERROR '):
                raise RuntimeError('lock session failed: ' + repr(line))
            if line == marker:
                return

    def close(self):
        try:
            if self.proc.poll() is None:
                self.proc.stdin.close()
                self.proc.wait(timeout=10)
        finally:
            if self.proc.poll() is None:
                self.proc.kill()
                self.proc.wait(timeout=10)
            self.reader.join(timeout=10)
            self.proc.stdout.close()
            self.proc.stdin.close()


def wait_query(query, expected):
    deadline = time.monotonic() + 20
    while time.monotonic() < deadline:
        actual = c.sql('target', query)
        if actual == expected:
            return
        c.status()
        time.sleep(0.02)
    raise AssertionError(query + ': ' + repr(actual) + ' != ' + repr(expected))


def exists(table):
    database, name = table.split('.')
    return ("SELECT COUNT(*) FROM information_schema.TABLES WHERE TABLE_SCHEMA='" +
            database + "' AND TABLE_NAME='" + name + "'")


def catalog():
    return c.sql('target', "SELECT TABLE_SCHEMA,TABLE_NAME,COLUMN_NAME,COLUMN_TYPE,"
                 "IS_NULLABLE,COALESCE(COLUMN_DEFAULT,'<NULL>') FROM information_schema.COLUMNS "
                 "WHERE TABLE_SCHEMA IN ('cdc_test','crm','otherdb','otherdb2') "
                 "ORDER BY TABLE_SCHEMA,TABLE_NAME,ORDINAL_POSITION")


def source(query):
    c.sql('source', 'USE otherdb; ' + query)


def setup():
    c.setup()
    initial = f.head()
    c.sql('source', 'SET SESSION sql_log_bin=0; CREATE DATABASE crm; '
          'CREATE TABLE crm.clients(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
          'INSERT INTO crm.clients VALUES(1,11),(2,22),(3,33); '
          'CREATE DATABASE otherdb; CREATE DATABASE otherdb2; '
          'CREATE TABLE otherdb.ignored(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
          'INSERT INTO otherdb.ignored VALUES(1,111),(2,222),(3,333)')
    c.check('bootstrap preserves source coordinates', f.head(), initial)
    c.sql('target', 'CREATE DATABASE crm; '
          'CREATE TABLE crm.clients(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=DuckDB; '
          'INSERT INTO crm.clients VALUES(1,11),(2,22),(3,33)')
    f.configure(SELECTION)
    c.enable()
    f.drain('initial filtered binding')
    c.check('initial empty journal', c.sql('target', JOURNAL), [])


def crash():
    proc = c.SERVERS.pop('target')
    proc.kill()
    proc.wait(timeout=20)
    c.check('owned target SIGKILL', proc.returncode, -signal.SIGKILL)
    for session in SESSIONS:
        session.close()


def restart(name):
    c.start('target')
    c.enable()
    f.drain(name)
    c.check(name + ' journal cleared', c.sql('target', JOURNAL), [])


def create_w():
    source('CREATE TABLE crm.w(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
           'INSERT INTO crm.w VALUES(1,21)')
    f.SELECTED = ('cdc_test.t', 'crm.clients', 'crm.w')
    f.drain('qualified selected CREATE uses DuckDB')
    c.check('created target engine', [engine.upper() for engine in c.sql('target',
            "SELECT ENGINE FROM information_schema.TABLES WHERE TABLE_SCHEMA='crm' AND TABLE_NAME='w'")], ['DUCKDB'])


def positive():
    source('UPDATE cdc_test.t SET v=v+1 WHERE id=1; '
           'CREATE TABLE crm.t(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
           'INSERT INTO crm.t VALUES(1,901); UPDATE crm.clients SET v=v+2 WHERE id=1')
    f.SELECTED = ('cdc_test.t', 'crm.clients', 'crm.t')
    f.drain('DML before and after qualified selected CREATE')
    baseline = c.sql('target', 'SELECT * FROM cdc_test.t ORDER BY id')
    source('ALTER TABLE crm.t ADD COLUMN extra INT NOT NULL DEFAULT 7; '
           'INSERT INTO crm.t VALUES(2,902,8)')
    f.drain('qualified ADD with same basename in different schema')
    c.check('snapshot keys distinguish schema', c.sql('target', 'SELECT * FROM cdc_test.t ORDER BY id'), baseline)
    source('ALTER TABLE crm.t DROP COLUMN extra; UPDATE crm.t SET v=v+3 WHERE id=1')
    f.drain('qualified DROP COLUMN')
    c.sql('source', 'USE crm; ALTER TABLE t ADD COLUMN local_value INT DEFAULT 9; '
          'ALTER TABLE t DROP COLUMN local_value')
    f.drain('unqualified selected DDL uses actual query context')
    source('TRUNCATE TABLE crm.t; INSERT INTO crm.t VALUES(3,903)')
    f.drain('qualified selected TRUNCATE between DML')
    source('RENAME TABLE crm.t TO crm.renamed; INSERT INTO crm.renamed VALUES(4,904)')
    f.SELECTED = ('cdc_test.t', 'crm.clients', 'crm.renamed')
    f.drain('same schema both selected RENAME')
    c.check('rename removes old selected target', c.sql('target', exists('crm.t')), ['0'])
    source('DROP TABLE crm.renamed; UPDATE crm.clients SET v=v+4 WHERE id=2')
    f.SELECTED = ('cdc_test.t', 'crm.clients')
    f.drain('qualified selected DROP')
    c.check('selected DROP removes target', c.sql('target', exists('crm.renamed')), ['0'])
    before_catalog = catalog()
    held = Session()
    held.execute('LOCK TABLES _duckdb_cdc.ddl_recovery WRITE')
    source('UPDATE cdc_test.t SET v=v+5 WHERE id=2; '
           'CREATE TABLE otherdb.skip(id INT PRIMARY KEY,v INT) ENGINE=InnoDB; '
           'ALTER TABLE otherdb.skip ADD COLUMN extra INT DEFAULT 7; '
           'ALTER TABLE otherdb.skip DROP COLUMN extra; '
           'INSERT INTO otherdb.skip VALUES(1,1); TRUNCATE TABLE otherdb.skip; '
           'RENAME TABLE otherdb.skip TO otherdb2.skip; DROP TABLE otherdb2.skip; '
           'ALTER TABLE cdc_test.u ADD COLUMN extra INT DEFAULT 8; '
           'ALTER TABLE cdc_test.u DROP COLUMN extra; '
           'UPDATE otherdb.ignored SET v=v+9 WHERE id=1; '
           'UPDATE crm.clients SET v=v+6 WHERE id=3')
    f.drain('supported excluded DDL drains while target journal WRITE locked')
    c.check('excluded DDL never changes target catalog', catalog(), before_catalog)
    c.check('second excluded schema absent', c.sql('target',
            "SELECT TABLE_NAME FROM information_schema.TABLES WHERE TABLE_SCHEMA='otherdb2'"), [])
    held.execute('UNLOCK TABLES')
    held.close()
    c.check('excluded DDL leaves no journal', c.sql('target', JOURNAL), [])


def recovery(ambiguous=False):
    create_w()
    held = Session()
    held.execute('START TRANSACTION; SELECT id FROM crm.w LIMIT 1')
    source('TRUNCATE TABLE crm.w')
    wait_query('SELECT done FROM _duckdb_cdc.ddl_recovery', ['0'])
    crash()
    restart('qualified prepared TRUNCATE recovered')
    source('INSERT INTO crm.w VALUES(1,22)')
    f.drain('DML after recovered TRUNCATE')
    held = Session()
    held.execute('LOCK TABLES _duckdb_cdc.checkpoints WRITE')
    source('ALTER TABLE crm.w ADD COLUMN extra INT DEFAULT 7')
    wait_query('SELECT done FROM _duckdb_cdc.ddl_recovery', ['1'])
    crash()
    restart('qualified completed ALTER recovered without duplicate ADD')
    before = f.checkpoint()
    held = Session()
    held.execute('START TRANSACTION; SELECT id FROM crm.w LIMIT 1')
    source('ALTER TABLE crm.w ADD COLUMN unconfirmed INT DEFAULT 11' if ambiguous else
           'RENAME TABLE crm.w TO crm.x')
    wait_query('SELECT done FROM _duckdb_cdc.ddl_recovery', ['0'])
    journal = Session()
    journal.execute('LOCK TABLES _duckdb_cdc.ddl_recovery WRITE')
    held.execute('ROLLBACK')
    wait_query("SELECT COUNT(*) FROM information_schema.COLUMNS WHERE TABLE_SCHEMA='crm' "
               "AND TABLE_NAME='w' AND COLUMN_NAME='unconfirmed'" if ambiguous else exists('crm.x'), ['1'])
    wait_query('SELECT unconfirmed FROM crm.w ORDER BY id' if ambiguous else
               'SELECT COUNT(*) FROM crm.x', ['11'] if ambiguous else ['1'])
    crash()
    c.start('target')
    c.check('unmarked recovery journal persists', c.sql('target', 'SELECT done FROM _duckdb_cdc.ddl_recovery'), ['0'])
    if ambiguous:
        preserved = c.sql('target', JOURNAL)
        before_rows, before_catalog = f.rows('target'), catalog()
        c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=ON')
        values = c.wait_state('ERROR', allow_error=True)
        c.check('unmarked ALTER fails closed', 'ambiguous DDL recovery' in values['duckdb_cdc_error'])
        c.check('ambiguous ALTER preserves checkpoint', f.checkpoint(), before)
        c.check('ambiguous ALTER preserves full journal', c.sql('target', JOURNAL), preserved)
        c.check('ambiguous ALTER preserves rows', f.rows('target'), before_rows)
        c.check('ambiguous ALTER preserves catalog', catalog(), before_catalog)
        return
    f.SELECTED = ('cdc_test.t', 'crm.clients', 'crm.x')
    c.enable()
    f.drain('qualified executed RENAME recovered without marker')
    c.check('RENAME recovery journal cleared', c.sql('target', JOURNAL), [])
    source('INSERT INTO crm.x VALUES(2,23,8)')
    f.drain('DML resumes after qualified RENAME recovery')


def rejection(scenario):
    if scenario == 'cross-schema':
        create_w()
    c.disable()
    before_rows, before_catalog = f.rows('target'), catalog()
    before_checkpoint, before_journal = f.checkpoint(), c.sql('target', JOURNAL)
    if scenario == 'prefix':
        source('UPDATE cdc_test.t SET v=v+101 WHERE id=1; '
               'UPDATE crm.clients SET v=v+103 WHERE id=1')
        prefix_head = f.head()
        before_rows = f.rows('source')
    statements = {
        'rename-out': ('RENAME TABLE cdc_test.t TO cdc_test.outside', 'selection boundary'),
        'rename-in': ('RENAME TABLE otherdb.ignored TO cdc_test.incoming', 'selection boundary'),
        'cross-schema': ('RENAME TABLE crm.w TO cdc_test.incoming', 'cross-schema'),
        'modify': ('ALTER TABLE otherdb.ignored MODIFY COLUMN v BIGINT NOT NULL', 'unsupported'),
        'prefix': ('ALTER TABLE otherdb.ignored MODIFY COLUMN v BIGINT NOT NULL', 'unsupported'),
    }
    statement, diagnostic = statements[scenario]
    source(statement)
    c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=ON')
    values = c.wait_state('ERROR', allow_error=True)
    c.check(scenario + ' precise diagnostic', diagnostic in values['duckdb_cdc_error'], True)
    c.check(scenario + ' target rows', f.rows('target'), before_rows)
    c.check(scenario + ' target catalog unchanged', catalog(), before_catalog)
    c.check(scenario + ' no planning journal', c.sql('target', JOURNAL), before_journal)
    if scenario == 'prefix':
        c.check('prior DML committed at barrier', c.sql('target',
                'SELECT file,position FROM _duckdb_cdc.checkpoints'), ['\t'.join(prefix_head)])
        c.check('prefix checkpoint advanced', f.checkpoint() != before_checkpoint)
    else:
        c.check(scenario + ' checkpoint unchanged', f.checkpoint(), before_checkpoint)
    f.excluded_unchanged(scenario)


def unverified_recovery():
    create_w()
    before_rows, before_checkpoint, before_catalog = f.rows('target'), f.checkpoint(), catalog()
    held = Session()
    held.execute('START TRANSACTION; SELECT id FROM crm.w LIMIT 1')
    source('TRUNCATE TABLE crm.w')
    wait_query('SELECT done FROM _duckdb_cdc.ddl_recovery', ['0'])
    before_journal = c.sql('target', JOURNAL)
    crash()
    c.stop('source')
    original_root = c.ROOT
    replacement = original_root / 'replacement-source'
    replacement.mkdir()
    original_mode = os.environ.get('CDC_TEST_SOURCE_CASE_MODE')
    try:
        c.ROOT = replacement
        os.environ['CDC_TEST_SOURCE_CASE_MODE'] = '1'
        c.start('source', ['--log-bin=' + str(replacement / 'source-bin'),
                '--ssl-cert=' + str(c.TLS / 'server-cert.pem'),
                '--ssl-key=' + str(c.TLS / 'server-key.pem'),
                '--ssl-ca=' + str(c.TLS / 'cacert.pem')])
        c.sql('source', "CREATE USER 'cdc'@'127.0.0.1' IDENTIFIED BY '" + c.PASSWORD +
              "' REQUIRE SSL; GRANT REPLICATION SLAVE ON *.* TO 'cdc'@'127.0.0.1'")
        c.check('replacement source case mode', c.sql('source', 'SELECT @@lower_case_table_names'), ['1'])
    finally:
        c.ROOT = original_root
        if original_mode is None:
            os.environ.pop('CDC_TEST_SOURCE_CASE_MODE', None)
        else:
            os.environ['CDC_TEST_SOURCE_CASE_MODE'] = original_mode
    c.start('target')
    c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=ON')
    values = c.wait_state('ERROR', allow_error=True)
    c.check('source verification precedes journal replay', 'lower_case_table_names' in values['duckdb_cdc_error'])
    c.check('unverified recovery remains not ready', values['duckdb_cdc_metrics_ready'], '0')
    c.check('unverified recovery preserves rows', f.rows('target'), before_rows)
    c.check('unverified recovery preserves catalog', catalog(), before_catalog)
    c.check('unverified recovery preserves checkpoint', f.checkpoint(), before_checkpoint)
    c.check('unverified recovery preserves journal', c.sql('target', JOURNAL), before_journal)


def folded():
    for node in ('source', 'target'):
        c.check(node + ' folded mode', c.sql(node, 'SELECT @@lower_case_table_names'), ['1'])
    source('CREATE TABLE CRM.W(id INT PRIMARY KEY,v INT NOT NULL) ENGINE=InnoDB; '
           'INSERT INTO CRM.W VALUES(1,41); ALTER TABLE CRM.W ADD COLUMN extra INT DEFAULT 7')
    f.SELECTED = ('cdc_test.t', 'crm.clients', 'crm.w')
    f.drain('uppercase qualified DDL resolves folded catalog')
    c.disable()
    f.configure('CRM.*,CDC_TEST.INCOMING,CDC_TEST.T,crm.w')
    c.enable()
    f.drain('canonical case folded restart')
    source('ALTER TABLE CRM.W DROP COLUMN extra; RENAME TABLE CRM.W TO CRM.X')
    f.SELECTED = ('cdc_test.t', 'crm.clients', 'crm.x')
    f.drain('folded existing catalog lookup after restart')


def main():
    setup()
    scenario = sys.argv[1] if len(sys.argv) > 1 else 'primary'
    if scenario == 'primary':
        positive()
        recovery()
    elif scenario == 'ambiguous':
        recovery(ambiguous=True)
    elif scenario == 'folded':
        folded()
    elif scenario == 'unverified':
        unverified_recovery()
    else:
        rejection(scenario)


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
        for close in ([session.close for session in SESSIONS] +
                      [lambda node=node: c.stop(node) for node in reversed(list(c.SERVERS))] +
                      [handle.close for handle in c.HANDLES]):
            try:
                close()
            except BaseException:
                code = 1
                c.SUMMARY['status'] = 'fail'
                c.SUMMARY.setdefault('cleanup_errors', []).append(traceback.format_exc())
    if code == 0 and len(sys.argv) == 1:
        for scenario in ('rename-out', 'rename-in', 'cross-schema', 'modify', 'prefix',
                         'ambiguous', 'folded', 'unverified'):
            env = dict(os.environ)
            env['CDC_TEST_SOURCE_CASE_MODE'] = env['CDC_TEST_TARGET_CASE_MODE'] = '1' if scenario == 'folded' else '0'
            result = subprocess.run([sys.executable, '-B', str(Path(__file__).resolve()), scenario],
                                    env=env, capture_output=True, text=True)
            c.SUMMARY.setdefault('isolated_scenarios', []).append({
                'scenario': scenario, 'returncode': result.returncode,
                'stdout': result.stdout, 'stderr': result.stderr})
            print(result.stdout, end='', flush=True)
            if result.returncode:
                code = 1
                c.SUMMARY['status'] = 'fail'
    (c.ROOT / 'table-filter-ddl-summary.json').write_text(json.dumps(c.SUMMARY, indent=2) + '\n')
    print(json.dumps({'status': c.SUMMARY['status'], 'checks': len(c.SUMMARY['checks']),
                      'artifacts': str(c.ROOT)}), flush=True)
    raise SystemExit(code)
