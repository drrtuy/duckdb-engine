import ast
import copy
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch


TREE = ast.parse(Path(__file__).with_name('cdc_benchmark.py').read_text())
FUNCTIONS = ast.Module(body=[node for node in TREE.body if isinstance(node, ast.FunctionDef)], type_ignores=[])


class ReuseTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.oldroot = Path(self.temp.name) / 'old'
        self.root = Path(self.temp.name) / 'new'
        self.oldroot.mkdir()
        self.root.mkdir()
        self.a = SimpleNamespace(reuse=self.oldroot, batched_only=True, capture_only=False, capture_no_fsync=False,
            rows=10, tables=2, threads=32, rate=2000, seconds=600, drain_seconds=180, table_filter=True,
            batch_timeout_ms=1000, spool_group_timeout_ms=1000, spool_group_bytes=4194304,
            source_server='/usr/sbin/mariadbd', target_server='/usr/sbin/mariadbd')
        self.metrics = {'duckdb_cdc_' + side + suffix: value for side in ('received', 'applied')
                        for suffix, value in (('', '100'), ('_file', 'source-bin.000003'), ('_position', '456'))}
        self.old = {'status': 'pass', 'clean_shutdown': True, 'arguments': dict(vars(self.a), plugin='/build/ha_duckdb.so'),
            'settings': {'targets': ['batched']}, 'versions': {'source': '13.2.2-log', 'batched': '13.2.2'},
            'snapshot_position': ['source-bin.000001', '123'], 'final_source_head': ['source-bin.000003', '456'],
            'final_metrics': {'batched': self.metrics},
            'hashes': {'final': {str(n): {'source': 'a' * 64, 'batched': 'a' * 64} for n in (1, 2)}}, 'commands': []}
        self.old['arguments']['reuse'] = None
        for node in ('source', 'batched'):
            (self.oldroot / node).mkdir()
            cmd = ['/usr/sbin/mariadbd', '--no-defaults', '--datadir=' + str(self.oldroot / node)]
            cmd += ['--' + key + '=' + str(self.oldroot / (node + suffix)) for key, suffix in
                    (('socket', '.sock'), ('pid-file', '.pid'), ('log-error', '.err'))]
            if node == 'source':
                cmd += ['--log-bin=' + str(self.oldroot / 'source-bin')]
            else:
                (self.oldroot / 'batched-spool').mkdir()
                cmd += ['--plugin-dir=/build', '--duckdb-cdc-spool-directory=' + str(self.oldroot / 'batched-spool'),
                        '--duckdb-cdc-source-file=source-bin.000001', '--duckdb-cdc-source-position=123']
            self.old['commands'].append(cmd)
        self.ns = dict(globals(), a=self.a, root=self.root, plugin=Path('/build/ha_duckdb.so'),
                       targets=['batched'], summary={}, servers={}, password='test')
        exec(compile(FUNCTIONS, str(Path(__file__).with_name('cdc_benchmark.py')), 'exec'), self.ns)

    def saved(self):
        (self.oldroot / 'summary.json').write_text(json.dumps(self.old))
        return self.ns['reuse_fixture']()

    def test_commands_only_rewrite_log_endpoints(self):
        self.old['commands'].insert(0, ['mariadb-install-db', '--datadir=' + str(self.oldroot / 'source')])
        old, commands = self.saved()
        for node, cmd in commands.items():
            original = next(c for c in old['commands'] if c[0] == '/usr/sbin/mariadbd' and '--datadir=' + str(self.oldroot / node) in c)
            changed = [(left, right) for left, right in zip(original, cmd) if left != right]
            self.assertEqual(len(changed), 3)
            self.assertEqual({left.split('=')[0] for left, right in changed}, {'--socket', '--pid-file', '--log-error'})
            self.assertTrue(all(str(self.root) in right for left, right in changed))
        self.assertEqual(self.ns['summary']['reuse']['baseline_checkpoints']['batched']['duckdb_cdc_applied'], '100')

    def test_reject_profile_changes(self):
        for key in ('rows', 'tables', 'threads', 'rate', 'seconds', 'table_filter', 'batch_timeout_ms',
                    'spool_group_timeout_ms', 'spool_group_bytes'):
            with self.subTest(key=key):
                saved = self.old['arguments'][key]
                self.old['arguments'][key] = None
                with self.assertRaisesRegex(RuntimeError, 'profile differs'):
                    self.saved()
                self.old['arguments'][key] = saved

    def test_reject_unsafe_fixtures(self):
        original = copy.deepcopy(self.old)
        mutations = [lambda: self.old.update(status='fail'), lambda: self.old.update(clean_shutdown=False),
            lambda: self.old['commands'].append(self.old['commands'][0]),
            lambda: self.old['commands'][1].remove('--plugin-dir=/build'),
            lambda: self.old['hashes']['final']['1'].update(batched='b' * 64),
            lambda: self.old['final_metrics']['batched'].update(duckdb_cdc_received='101')]
        for mutation in mutations:
            self.old = copy.deepcopy(original)
            mutation()
            with self.assertRaises(RuntimeError):
                self.saved()
        self.old = original
        (self.oldroot / 'source.pid').write_text(str(os.getpid()))
        with self.assertRaisesRegex(RuntimeError, 'PID is still running'):
            self.saved()

    def test_reject_live_socket(self):
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
            server.bind(str(self.oldroot / 'source.sock'))
            server.listen(1)
            with self.assertRaisesRegex(RuntimeError, 'socket is still running'):
                self.saved()

    def test_checkpoint_and_journal(self):
        for responses, succeeds in [(['0', '100\tsource-bin.000003\t456', '0'], True),
                (['1'], False), (['0', '99\tsource-bin.000003\t456'], False),
                (['0', '100\tsource-bin.000003\t456', '1'], False)]:
            self.ns['summary'] = {'reuse': {}}
            self.ns['sql'] = Mock(side_effect=responses)
            if succeeds:
                self.ns['reuse_checkpoint'](self.old)
            else:
                with self.assertRaises(RuntimeError):
                    self.ns['reuse_checkpoint'](self.old)

    def test_hashes_must_match_retained_final_not_just_each_other(self):
        digest = hashlib.sha256(b'rows').hexdigest()
        self.ns.update(spawn=Mock(), client=lambda node: [node], logfile=Mock(),
                       pump=lambda proc, consume: consume(b'rows'), save=Mock())
        expected = {str(n): {'source': digest, 'batched': digest} for n in (1, 2)}
        self.ns['verify'](['source', 'batched'], 'bootstrap', expected)
        expected['2']['source'] = expected['2']['batched'] = 'b' * 64
        with self.assertRaisesRegex(RuntimeError, 'hash mismatch'):
            self.ns['verify'](['source', 'batched'], 'bootstrap', expected)

    def test_main_reuse_has_no_bootstrap_and_counts_from_checkpoint(self):
        self.saved()
        _, commands = self.ns['reuse_fixture']()
        metrics = dict(self.metrics, duckdb_cdc_received='115', duckdb_cdc_applied='115',
            duckdb_cdc_applied_file='source-bin.000005', duckdb_cdc_applied_position='789',
            duckdb_cdc_buffered_records='0', duckdb_cdc_pending_records='0')
        row = {'time': time.time(), 'targets': {'batched': metrics}}
        def sql(node, query):
            if query.startswith('SELECT COUNT(*) FROM cdc_bench.'):
                return '10'
            if query == 'SELECT VERSION()':
                return self.old['versions'][node]
            if 'batch_timeout_ms' in query:
                return '1000\t4194304'
            if 'include_tables' in query:
                return 'cdc_bench.*'
            if 'spool_group_timeout_ms' in query:
                return '1000\t4194304'
            self.assertIn(query, ('SHOW SLAVE STATUS', 'SET GLOBAL duckdb_cdc_enabled=ON'))
            return ''
        mocks = {name: Mock() for name in ('guard', 'boot', 'spawn', 'save', 'verify', 'reuse_checkpoint', 'quiescent_since')}
        self.ns.update(mocks)
        parsed = Mock(return_value={'transactions': 12, 'achieved_tps': 2000, 'errors': []})
        self.ns.update(resources=lambda: {}, reuse_fixture=lambda: (self.old, commands),
            launch=lambda node, cmd: self.ns['servers'].update({node: None}), sql=sql,
            head=lambda: ['source-bin.000004', '4'], fence=lambda: ['source-bin.000005', '789'],
            sample=lambda phase: row, convergence=lambda samples, node: {},
            parse_workload=parsed,
            target_specs=[('batched', 24594, 24595, 4194304)])
        (self.root / 'workload-sysbench.out').write_text('mock')
        (self.root / 'workload-sysbench.err').write_text('')
        self.ns['run'] = Mock()
        with patch.object(Path, 'stat', return_value=SimpleNamespace(st_size=1, st_mtime_ns=2)):
            self.ns['main']()
        parsed.assert_called_once_with('mock', '', mysql_counters=True)
        self.assertEqual(self.ns['summary']['expected_records_including_fence_rotation'], 115)
        self.assertEqual(self.ns['summary']['snapshot_position'], ['source-bin.000001', '123'])
        self.assertEqual(self.ns['summary']['status'], 'pass')
        self.assertEqual(self.ns['run'].call_count, 1)
        self.assertEqual(self.ns['run'].call_args.args[0][-1], 'run')
        mocks['boot'].assert_not_called()
        mocks['spawn'].assert_not_called()
        mocks['quiescent_since'].assert_not_called()
        self.assertEqual(mocks['verify'].call_args_list[0].args[2], self.old['hashes']['final'])
        self.assertIn("con:query('ROLLBACK')", (self.root / 'workload.lua').read_text())


if __name__ == '__main__':
    unittest.main()
