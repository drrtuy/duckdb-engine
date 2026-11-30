import json
import queue
import signal
import subprocess
import threading
import time
import traceback

import cdc_plugin_integration as c
import cdc_table_filter_integration as f
import cdc_table_filter_ddl_integration as d


SESSIONS = []
STOPPED = None


class Session(d.Session):
    def __init__(self, node):
        self.log = (c.ROOT / (node + '-fault-session-' + str(len(SESSIONS)) + '.log')).open('a')
        self.proc = subprocess.Popen(c.client(node), stdin=subprocess.PIPE,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                                     text=True, bufsize=1)
        self.lines = queue.Queue()
        self.count = 0
        self.reader = threading.Thread(target=self.read, daemon=True)
        SESSIONS.append(self)
        self.reader.start()

    def read(self):
        for line in self.proc.stdout:
            self.log.write(line)
            self.log.flush()
            self.lines.put(line.rstrip('\n'))
        self.lines.put(None)

    def execute(self, query):
        c.SUMMARY['commands'].append(query)
        super().execute(query)

    def close(self):
        try:
            super().close()
        finally:
            self.log.close()


def durability():
    values = c.sql('source', 'SELECT @@global.sync_binlog,@@global.innodb_flush_log_at_trx_commit; '
                   'SET GLOBAL sync_binlog=1; SET GLOBAL innodb_flush_log_at_trx_commit=1; '
                   'SELECT @@global.sync_binlog,@@global.innodb_flush_log_at_trx_commit')
    c.SUMMARY.setdefault('source_durability', []).append(values)
    c.check('owned source durable commits configured', values[-1], '1\t1')


def mixed(amount):
    return (f'BEGIN; UPDATE cdc_test.t SET v=v+{amount}*id; '
            f'UPDATE crm.clients SET v=v+{amount + 2}*id; '
            f'UPDATE otherdb.ignored SET v=v+{amount + 4}*id; ')


def source_rows():
    return dict(f.rows('source'), ignored=c.sql('source', 'SELECT * FROM otherdb.ignored ORDER BY id'))


def stable(name, rows, checkpoint):
    c.check(name + ' target SQL available', c.sql('target', 'SELECT 1'), ['1'])
    c.check(name + ' selected rows unchanged', f.rows('target'), rows)
    c.check(name + ' checkpoint unchanged', f.checkpoint(), checkpoint)
    f.excluded_unchanged(name)


def kill(node):
    proc = c.SERVERS[node]
    c.SUMMARY.setdefault('faults', []).append({'node': node, 'pid': proc.pid, 'signal': 'SIGKILL'})
    proc.kill()
    proc.wait(timeout=20)
    c.SERVERS.pop(node)
    c.check('owned ' + node + ' SIGKILL', proc.returncode, -signal.SIGKILL)


def pause_source():
    global STOPPED
    before, checkpoint = f.rows('target'), f.checkpoint()
    c.SUMMARY['pause_source_head'] = c.source_head()
    STOPPED = c.SERVERS['source']
    try:
        STOPPED.send_signal(signal.SIGSTOP)
        c.SUMMARY.setdefault('faults', []).append({'node': 'source', 'pid': STOPPED.pid, 'signal': 'SIGSTOP'})
        time.sleep(3)
        c.wait_state('CONNECTING')
        stable('paused source', before, checkpoint)
    finally:
        STOPPED.send_signal(signal.SIGCONT)
        STOPPED = None
    c.sql('source', mixed(5) + 'COMMIT')
    f.drain('SIGCONT automatic reconnect exactly once')


def uncommitted_crashes():
    for cycle in range(2):
        name = 'uncommitted source crash ' + str(cycle + 1)
        before, checkpoint, original = f.rows('target'), f.checkpoint(), source_rows()
        c.SUMMARY.setdefault('uncommitted_source_heads', []).append(c.source_head())
        session = Session('source')
        try:
            session.execute(mixed(1001 + cycle * 100) + 'SELECT 1')
            kill('source')
        finally:
            session.close()
        c.wait_state('CONNECTING')
        stable(name + ' offline', before, checkpoint)
        c.start('source')
        durability()
        c.check(name + ' all source increments rolled back', source_rows(), original)
        c.sql('source', mixed(17 + cycle * 10) + 'COMMIT')
        f.drain(name + ' automatic reconnect new commit exactly once')


def combined_crash():
    f.drain('before combined crash')
    before, checkpoint = f.rows('target'), f.checkpoint()
    held = Session('target')
    try:
        held.execute('LOCK TABLES _duckdb_cdc.checkpoints WRITE')
        c.sql('source', ''.join(mixed(41 + i * 2) + 'COMMIT; ' for i in range(20)))
        committed = source_rows()
        c.SUMMARY['committed_backlog_head'] = c.source_head()
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            values = c.status()
            if (int(values['duckdb_cdc_received']) - int(values['duckdb_cdc_applied']) >= 20 and
                    values['duckdb_cdc_apply_stage'] == 'APPLYING'):
                break
            time.sleep(0.02)
        else:
            raise TimeoutError('durable backlog not blocked in checkpoint SQL: ' + repr(values))
        c.check('durable backlog checkpoint SQL active', values['duckdb_cdc_apply_stage'], 'APPLYING')
        kill('target')
        kill('source')
    finally:
        held.close()
    c.start('target')
    stable('combined crash before enable', before, checkpoint)
    c.sql('target', 'SET GLOBAL duckdb_cdc_enabled=ON')
    values = c.wait_state('CONNECTING')
    c.check('source verification gates filtered recovery', values['duckdb_cdc_metrics_ready'], '0')
    stable('target first while source offline', before, checkpoint)
    time.sleep(0.2)
    c.check('offline recovery stays not ready', c.status()['duckdb_cdc_metrics_ready'], '0')
    stable('offline replay still gated', before, checkpoint)
    c.start('source')
    durability()
    c.check('all committed source backlog survives SIGKILL', source_rows(), committed)
    f.drain('combined crash durable backlog replay exactly once')


def main():
    d.setup()
    durability()
    pause_source()
    uncommitted_crashes()
    combined_crash()
    c.SUMMARY['quiescent_rows'] = f.rows('target')
    c.SUMMARY['final_source_head'] = c.source_head()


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
        actions = ([lambda: STOPPED.send_signal(signal.SIGCONT)] if STOPPED is not None else [])
        actions += [session.close for session in SESSIONS]
        actions += [lambda node=node: c.stop(node) for node in reversed(list(c.SERVERS))]
        actions += [handle.close for handle in c.HANDLES]
        for close in actions:
            try:
                close()
            except BaseException:
                code = 1
                c.SUMMARY['status'] = 'fail'
                c.SUMMARY.setdefault('cleanup_errors', []).append(traceback.format_exc())
    (c.ROOT / 'fault-recovery-summary.json').write_text(json.dumps(c.SUMMARY, indent=2) + '\n')
    print(json.dumps({'status': c.SUMMARY['status'], 'checks': len(c.SUMMARY['checks']),
                      'artifacts': str(c.ROOT)}), flush=True)
    raise SystemExit(code)
