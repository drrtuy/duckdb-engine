from unittest.mock import patch

import cdc_plugin_integration as c


def event(start, kind, end):
    return 'source-bin.000002\t' + str(start) + '\t' + kind + '\t24491\t' + str(end) + '\tfixture'


def check(filename, position, events, expected):
    with patch.object(c, 'sql', side_effect=[[filename + '\t' + str(position)], events]) as query:
        actual = c.source_head()
        if actual != [filename, str(expected)]:
            raise AssertionError(repr((filename, position, events, actual, expected)))
        floor = 100 if filename == 'source-bin.000001' else 4
        if query.call_count != 2 or not query.call_args.args[1].endswith(' FROM ' + str(floor)):
            raise AssertionError('source head did not preserve bootstrap floor')


if __name__ == '__main__':
    c.SUMMARY['initial_coordinates'] = {'file': 'source-bin.000001', 'position': 100}
    metadata = [event(4, 'Format_desc', 257), event(257, 'Gtid_list', 300),
                event(300, 'Binlog_checkpoint', 344)]
    committed = metadata + [event(344, 'Gtid', 386), event(550, 'Xid', 581)]
    check('source-bin.000002', 625, committed + [event(581, 'Binlog_checkpoint', 625)], 581)
    check('source-bin.000002', 581, committed + [event(581, 'Binlog_checkpoint', 625)], 581)
    check('source-bin.000002', 344, metadata, 4)
    check('source-bin.000001', 144, [event(100, 'Binlog_checkpoint', 144)], 100)
    check('source-bin.000002', 700, committed + [event(581, 'Ignorable', 700)], 700)
    check('source-bin.000002', 581, committed, 581)
    check('source-bin.000002', 700, committed + [event(581, 'Query', 700)], 700)
    check('source-bin.000001', 100, [], 100)
    print('CDC source head: 8 checks passed')
