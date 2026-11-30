import unittest

from cdc_benchmark_stats import parse_workload


def report(transactions=100, tps='99.50', read=0, write=400, other=200,
           ignored=0, reconnects=0):
    return f'''[ 1s ] thds: 32 tps: 10.00 qps: 60.00 (r/w/o: 0.00/40.00/20.00) err/s: 0.00 reconn/s: 0.00
SQL statistics:
    queries performed:
        read:                            {read}
        write:                           {write}
        other:                           {other}
        total:                           600
    transactions:                        {transactions}    ({tps} per sec.)
    queries:                             600    (597.00 per sec.)
    ignored errors:                       {ignored}      (0.00 per sec.)
    reconnects:                          {reconnects}      (0.00 per sec.)

General statistics:
    total time:                          1.0050s
    total number of events:               {transactions}

Latency (ms):
         min:                                    1.00
         avg:                                    2.00
         max:                                    4.00
         95th percentile:                        3.00
'''


class WorkloadStatsTest(unittest.TestCase):
    def test_exact_zero_error_contract(self):
        self.assertEqual(parse_workload(report(), ''), {
            'transactions': 100, 'achieved_tps': 99.5,
            'queries': {'read': 0, 'write': 400, 'other': 200},
            'ignored_errors': 0, 'reconnects': 0, 'retry_codes': {},
            'extra_queries': {'write': 0, 'other': 0}, 'valid': True, 'errors': []})

    def test_prior_64_client_1600_tps_counts_require_retry_evidence(self):
        text = report(transactions=961387, tps='1599.80', write=3845550,
                      other=1922776, ignored=2)
        self.assertIn('retry_log_count_mismatch', parse_workload(text, '')['errors'])
        result = parse_workload(text, 'CDC_RETRY sql_errno=1213 thread=17\n' * 2)
        self.assertTrue(result['valid'], result)
        self.assertEqual(result['extra_queries'], {'write': 2, 'other': 2})
        self.assertEqual(result['retry_codes'], {'1213': 2})

    def test_explicit_rollback_hook_counts(self):
        result = parse_workload(report(transactions=961387, write=3845550,
                                       other=1922778, ignored=2),
                                'CDC_RETRY sql_errno=1020 thread=0\n'
                                'CDC_RETRY sql_errno=1205 thread=31\n')
        self.assertTrue(result['valid'], result)
        self.assertEqual(result['extra_queries'], {'write': 2, 'other': 4})
        self.assertEqual(result['retry_codes'], {'1020': 1, '1205': 1})

    def test_retry_boundaries(self):
        for write in (400, 408):
            for other in (200, 204):
                with self.subTest(write=write, other=other):
                    result = parse_workload(report(write=write, other=other, ignored=2),
                                            'CDC_RETRY sql_errno=1213 thread=17\n' * 2)
                    self.assertTrue(result['valid'], result)

    def test_outside_query_bounds(self):
        for ignored in (0, 2):
            for key, count in [('write', 399), ('write', 401 + 4 * ignored),
                               ('other', 199), ('other', 201 + 2 * ignored)]:
                with self.subTest(ignored=ignored, key=key, count=count):
                    result = parse_workload(report(ignored=ignored, **{key: count}),
                                            'CDC_RETRY sql_errno=1213 thread=17\n' * ignored)
                    self.assertIn('query_shape_' + key + '_outside_retry_bounds', result['errors'])
                    self.assertFalse(result['valid'])

    def test_mysql_zero_affected_dml(self):
        result = parse_workload(report(write=399, other=201), '', mysql_counters=True)
        self.assertTrue(result['valid'], result)
        self.assertEqual(result['inferred_zero_affected_dml'], 1)
        self.assertEqual(result['successful_retry_dml_queries'], 0)
        self.assertFalse(parse_workload(report(write=399, other=201), '')['valid'])

    def test_mysql_reused_fixture_report(self):
        text = report(transactions=1199410, tps='1998.99', write=4796193,
                      other=2400297, ignored=9)
        result = parse_workload(text, 'CDC_RETRY sql_errno=1213 thread=7\n' * 9,
                                mysql_counters=True)
        self.assertTrue(result['valid'], result)
        self.assertEqual(result['inferred_zero_affected_dml'], 1459)
        self.assertEqual(result['successful_retry_dml_queries'], 12)

    def test_mysql_counter_conservation(self):
        for write, other in ((399, 200), (400, 201), (400, 199), (401, 200), (299, 301)):
            with self.subTest(write=write, other=other):
                self.assertFalse(parse_workload(report(write=write, other=other), '',
                                                mysql_counters=True)['valid'])

    def test_mysql_retry_prefix_bounds(self):
        logs = 'CDC_RETRY sql_errno=1213 thread=0\n' * 2
        self.assertTrue(parse_workload(report(write=407, other=205, ignored=2), logs,
                                       mysql_counters=True)['valid'])
        for write, other in ((400, 200), (408, 205), (400, 203)):
            with self.subTest(write=write, other=other):
                self.assertFalse(parse_workload(report(write=write, other=other, ignored=2), logs,
                                                mysql_counters=True)['valid'])

    def test_unknown_retry(self):
        result = parse_workload(report(ignored=1), 'CDC_RETRY sql_errno=2006 thread=17\n')
        self.assertFalse(result['valid'])
        self.assertEqual(result['retry_codes'], {'2006': 1})
        self.assertIn('unknown_retry_sql_errno_2006', result['errors'])

    def test_malformed_retry_lines(self):
        for line in ('CDC_RETRY sql_errno=-1213 thread=17',
                     'CDC_RETRY sql_errno=1213 thread=-1',
                     'CDC_RETRY sql_errno=1213', 'CDC_RETRY sql_errno=x thread=17',
                     'CDC_RETRY sql_errno=1213 thread=17 trailing',
                     'prefix CDC_RETRY sql_errno=1213 thread=17', 'unrelated error'):
            with self.subTest(line=line):
                result = parse_workload(report(ignored=1), line + '\n')
                self.assertFalse(result['valid'])
                self.assertIn('malformed_retry_log_line', result['errors'])

    def test_retry_line_count(self):
        for ignored, lines in ((0, 1), (1, 0), (1, 2)):
            with self.subTest(ignored=ignored, lines=lines):
                result = parse_workload(report(ignored=ignored),
                                        'CDC_RETRY sql_errno=1213 thread=17\n' * lines)
                self.assertFalse(result['valid'])
                self.assertIn('retry_log_count_mismatch', result['errors'])

    def test_reads_and_reconnects(self):
        for key, error in [('read', 'unexpected_reads'), ('reconnects', 'unexpected_reconnects')]:
            with self.subTest(key=key):
                result = parse_workload(report(**{key: 1}), '')
                self.assertFalse(result['valid'])
                self.assertIn(error, result['errors'])

    def test_missing_final_report_and_trailer(self):
        for text in ('', '[ 1s ] transactions: 100 (99.50 per sec.)\n',
                     report().split('General statistics:')[0],
                     report() + '\nSQL statistics:\n'):
            with self.subTest(text=text):
                result = parse_workload(text, '')
                self.assertFalse(result['valid'])
                self.assertIn('missing_or_malformed_total_time', result['errors'])

    def test_only_last_summary(self):
        result = parse_workload(report(read=7, ignored=3) + report(), '')
        self.assertTrue(result['valid'], result)
        result = parse_workload(report() + report(read=7), '')
        self.assertFalse(result['valid'])
        self.assertEqual(result['queries']['read'], 7)

    def test_missing_negative_or_malformed_fields(self):
        for key in ('transactions', 'tps', 'read', 'write', 'other', 'ignored', 'reconnects'):
            for value in ('', '-1', 'nan', '1x', '1' * 5000):
                with self.subTest(key=key, value=value[:10]):
                    result = parse_workload(report(**{key: value}), '')
                    self.assertFalse(result['valid'])
                    self.assertTrue(result['errors'])

    def test_zero_transactions_or_throughput(self):
        for kwargs in ({'transactions': 0}, {'tps': '0.00'}):
            with self.subTest(kwargs=kwargs):
                self.assertFalse(parse_workload(report(**kwargs), '')['valid'])

    def test_total_time_must_be_positive_and_finite(self):
        for value in ('-1', '0', 'nan', '1' * 5000):
            with self.subTest(value=value[:10]):
                result = parse_workload(report().replace('1.0050s', value + 's'), '')
                self.assertFalse(result['valid'])

    def test_duplicate_summary_field_is_invalid(self):
        result = parse_workload(report() + '    read: 0\n', '')
        self.assertFalse(result['valid'])
        self.assertIsNone(result['queries']['read'])


if __name__ == '__main__':
    unittest.main()
