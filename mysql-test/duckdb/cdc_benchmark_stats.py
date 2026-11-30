import math
import re


def parse_workload(report: str, retry_log: str, *, mysql_counters=False) -> dict:
    errors = []
    result = {'transactions': None, 'achieved_tps': None,
              'queries': dict.fromkeys(('read', 'write', 'other')),
              'ignored_errors': None, 'reconnects': None, 'retry_codes': {},
              'extra_queries': dict.fromkeys(('write', 'other')),
              'valid': False, 'errors': errors}
    sections = re.split(r'^SQL statistics:[ \t]*$', report, flags=re.M)
    summary = sections[-1] if len(sections) > 1 else ''
    if not summary:
        errors.append('missing_final_summary')
    number = r'[0-9]+(?:\.[0-9]+)?'
    rate = r'[ \t]+\((' + number + r') per sec\.\)'

    def field(name, pattern, convert=int):
        matches = re.findall(r'^[ \t]*' + pattern + r'[ \t]*$', summary, re.M)
        try:
            if len(matches) == 1:
                value = convert(matches[0])
                if not isinstance(value, float) or math.isfinite(value):
                    return value
        except (ValueError, OverflowError):
            pass
        errors.append('missing_or_malformed_' + name)
        return None

    tx_pattern = r'transactions:[ \t]+([0-9]+)' + rate
    result['transactions'] = field('transactions', tx_pattern, lambda m: int(m[0]))
    result['achieved_tps'] = field('achieved_tps', tx_pattern, lambda m: float(m[1]))
    for key in result['queries']:
        result['queries'][key] = field('queries_' + key, key + r':[ \t]+([0-9]+)')
    for key, label in [('ignored_errors', 'ignored errors'), ('reconnects', 'reconnects')]:
        result[key] = field(key, label + r':[ \t]+([0-9]+)' + rate, lambda m: int(m[0]))
    duration = field('total_time', r'total time:[ \t]+(' + number + r')s', float)
    for key, value in [('transactions', result['transactions']),
                       ('achieved_tps', result['achieved_tps']), ('total_time', duration)]:
        if value is not None and value <= 0:
            errors.append('nonpositive_' + key)
    retry_lines = [line for line in retry_log.splitlines() if line.strip()]
    for line in retry_lines:
        match = re.fullmatch(r'CDC_RETRY sql_errno=([0-9]+) thread=([0-9]+)', line)
        if not match:
            errors.append('malformed_retry_log_line')
            continue
        code = match[1]
        result['retry_codes'][code] = result['retry_codes'].get(code, 0) + 1
        if code not in ('1213', '1020', '1205'):
            errors.append('unknown_retry_sql_errno_' + code)
    if result['ignored_errors'] is not None and len(retry_lines) != result['ignored_errors']:
        errors.append('retry_log_count_mismatch')
    if result['reconnects'] not in (None, 0):
        errors.append('unexpected_reconnects')
    if result['queries']['read'] not in (None, 0):
        errors.append('unexpected_reads')
    for key, factor in [('write', 4), ('other', 2)]:
        count = result['queries'][key]
        if count is not None and result['transactions'] is not None:
            extra = count - factor * result['transactions']
            result['extra_queries'][key] = extra
            retries = result['ignored_errors']
            if not mysql_counters and retries is not None and not 0 <= extra <= factor * retries:
                errors.append('query_shape_' + key + '_outside_retry_bounds')
    counts = (result['transactions'], result['ignored_errors'],
              result['queries']['write'], result['queries']['other'])
    if mysql_counters and all(value is not None for value in counts):
        transactions, retries, writes, other = counts
        unchanged = other - 2 * (transactions + retries)
        prefix = writes + other - 6 * transactions - 2 * retries
        result['inferred_zero_affected_dml'] = unchanged
        result['successful_retry_dml_queries'] = prefix
        if not 0 <= unchanged <= transactions + retries:
            errors.append('mysql_zero_affected_dml_outside_workload_bounds')
        if not 0 <= prefix <= 4 * retries:
            errors.append('mysql_total_queries_outside_retry_bounds')
    result['valid'] = not errors
    return result
