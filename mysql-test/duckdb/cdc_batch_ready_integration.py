import json
import time
import traceback

import cdc_plugin_integration as c


def main():
    c.setup()
    before = c.snapshot('source')
    c.stop('target')
    c.COMMANDS['target'] = [arg for arg in c.COMMANDS['target'] if not arg.startswith(
        ('--duckdb-cdc-batch-bytes=', '--duckdb-cdc-batch-timeout-ms='))]
    c.COMMANDS['target'] += ['--duckdb-cdc-batch-bytes=1024', '--duckdb-cdc-batch-timeout-ms=60000']
    c.start('target')
    c.check('restart remains disabled', c.sql('target', 'SELECT @@global.duckdb_cdc_enabled'), ['0'])
    count = 20
    c.sql('source', ('BEGIN; UPDATE cdc_test.t SET v=v+1 WHERE id=1; '
                    'UPDATE cdc_test.u SET v=v+1 WHERE id=1; COMMIT;' * count))
    initial = c.SUMMARY['initial_coordinates']
    events = c.sql('source', "SHOW BINLOG EVENTS IN '" + initial['file'] + "' FROM " + str(initial['position']))
    commits = [line.split('\t')[4] for line in events if line.split('\t')[2].lower() == 'xid']
    c.check('exact source transaction count: ' + repr(events), len(commits), count)
    c.check('last transaction is source head', c.source_head(), [initial['file'], commits[-1]])
    expected = {table: [f'1\t{int(rows[0].split(chr(9))[1]) + count - 1}'] + rows[1:]
                for table, rows in before.items()}
    c.enable()
    deadline = time.monotonic() + 5
    while True:
        values = c.status()
        if int(values['duckdb_cdc_applied']) >= count - 1 and int(values['duckdb_cdc_received']) == count:
            break
        if time.monotonic() >= deadline:
            raise AssertionError('budget-full batch waited for long timer: ' + repr(values))
        time.sleep(0.02)
    deadline = time.monotonic() + 1
    while values['duckdb_cdc_apply_stage'] != 'BATCH_WAIT' and time.monotonic() < deadline:
        time.sleep(0.02)
        values = c.status()
    c.check('full batches apply promptly', values['duckdb_cdc_applied'], str(count - 1))
    c.check('tiny tail waits', values['duckdb_cdc_apply_stage'], 'BATCH_WAIT')
    c.check('one complete transaction per batch', values['duckdb_cdc_batch_records'], '1')
    c.check('payload below budget but two payloads exceed it', 512 < int(values['duckdb_cdc_batch_bytes']) < 1024)
    c.check('all source transactions durable', values['duckdb_cdc_received'], str(count))
    c.check('no RAM buffered transactions', values['duckdb_cdc_buffered_records'], '0')
    c.check('one durable pending tail', values['duckdb_cdc_pending_records'], '1')
    checkpoint = [str(count - 1) + '\t' + initial['file'] + '\t' + commits[-2]]
    c.check('prefix checkpoint', c.sql('target', 'SELECT sequence,file,position FROM _duckdb_cdc.checkpoints'), checkpoint)
    c.check('nineteen updates on target', c.snapshot('target'), expected)
    c.check('twenty updates on source', c.snapshot('source'),
            {table: [f'1\t{int(rows[0].split(chr(9))[1]) + count}'] + rows[1:]
             for table, rows in before.items()})
    deadline = time.monotonic() + 0.2
    while True:
        values = c.status()
        c.check('nonempty tail does not bypass timer',
                [values['duckdb_cdc_applied'], values['duckdb_cdc_pending_records'], values['duckdb_cdc_apply_stage']],
                [str(count - 1), '1', 'BATCH_WAIT'])
        if time.monotonic() >= deadline:
            break
        time.sleep(0.02)
    c.disable()
    values = c.status()
    c.check('stopped tail remains durable and unapplied',
            [values['duckdb_cdc_received'], values['duckdb_cdc_applied'], values['duckdb_cdc_pending_records']],
            [str(count), str(count - 1), '1'])
    c.check('stop preserves prefix checkpoint',
            c.sql('target', 'SELECT sequence,file,position FROM _duckdb_cdc.checkpoints'), checkpoint)
    c.stop('target')
    c.COMMANDS['target'] = [arg.replace('--duckdb-cdc-batch-timeout-ms=60000',
                                      '--duckdb-cdc-batch-timeout-ms=100') for arg in c.COMMANDS['target']]
    c.start('target')
    c.check('restart preserves prefix rows', c.snapshot('target'), expected)
    c.enable()
    values = c.drain('tail replays once after existing-datadir restart')
    c.check('all twenty applied exactly once', values['duckdb_cdc_applied'], str(count))
    c.check('final checkpoint', c.sql('target', 'SELECT sequence,file,position FROM _duckdb_cdc.checkpoints'),
            [str(count) + '\t' + initial['file'] + '\t' + commits[-1]])


if __name__ == '__main__':
    code = 0
    try:
        main()
        c.SUMMARY['status'] = 'pass'
    except BaseException:
        code = 1
        c.SUMMARY['status'] = 'fail'
        c.SUMMARY['traceback'] = traceback.format_exc()
        print(c.SUMMARY['traceback'])
    finally:
        for node in list(c.SERVERS):
            try:
                c.stop(node)
            except BaseException:
                code = 1
                c.SUMMARY['status'] = 'fail'
                c.SUMMARY.setdefault('cleanup_errors', []).append(traceback.format_exc())
        for handle in c.HANDLES:
            handle.close()
        (c.ROOT / 'batch-ready-summary.json').write_text(json.dumps(c.SUMMARY, indent=2))
        print(json.dumps({'status': c.SUMMARY['status'], 'checks': len(c.SUMMARY['checks']), 'artifacts': str(c.ROOT)}))
    raise SystemExit(code)
