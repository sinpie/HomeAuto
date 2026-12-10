"""HomePanel/energy.cpp (the energy tab's data and calculations) on the PC: parsing of ELOG / EDAY / ENERGY lines,
the KST calendar, today's use, the recent rate, the month's start, the daily average, the month-end forecast, the
graph points and the request order. The definitions are the ones agreed with the Android tab app.

Builds tools/energy_test.cpp with g++ (WSL on Windows); skipped when no g++ is there.
"""
import datetime as dt
import os
import shutil
import subprocess
import tempfile
import unittest

try:
    from test_lancap_proto import ROOT, compiler, wsl_path
except ImportError:
    from tools.test_lancap_proto import ROOT, compiler, wsl_path

KST = dt.timezone(dt.timedelta(hours=9))


def at(y, mo, d, h=0, mi=0):
    return int(dt.datetime(y, mo, d, h, mi, tzinfo=KST).timestamp())


class EnergyTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        tc = compiler()
        if tc is None:
            raise unittest.SkipTest('no g++ (install it in WSL to run this test)')
        cls.dir = tempfile.mkdtemp(prefix='etest_')
        exe = os.path.join(cls.dir, 'energy_test')
        r = subprocess.run(tc + ['g++', '-O1', '-Wall', '-Wextra', '-std=c++17', '-o', wsl_path(exe),
                                 wsl_path(os.path.join(ROOT, 'tools', 'energy_test.cpp')),
                                 wsl_path(os.path.join(ROOT, 'HomePanel', 'energy.cpp'))],
                           capture_output=True, text=True, encoding='utf-8', errors='replace')
        if r.returncode:
            raise RuntimeError('g++: ' + r.stderr)
        cls.warnings = r.stderr.strip()
        cls.p = subprocess.Popen(tc + [wsl_path(exe)], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)

    @classmethod
    def tearDownClass(cls):
        cls.p.stdin.close(); cls.p.wait(10)
        shutil.rmtree(cls.dir, ignore_errors=True)

    def ask(self, line):
        self.p.stdin.write(line + '\n'); self.p.stdin.flush()
        return self.p.stdout.readline().strip()

    def setUp(self):
        self.ask('CLEAR')

    def line(self, text):
        return self.ask('LINE ' + text).split()

    def view(self, kind, now):
        return dict(kv.split('=') for kv in self.ask(f'VIEW {kind} {now}').split())

    def elog(self, t, e='-', g='-', w='-', h='-', tt='-'):
        return self.line(f'ELOG|S|{t}|{e}|{g}|{w}|{h}|{tt}')

    def test_builds_without_warnings(self):
        self.assertEqual(self.warnings, '')

    def test_calendar(self):
        self.assertEqual(self.ask(f'YMD {at(2026, 12, 10, 23, 59)}'), f'20261210 {at(2026, 12, 10)}')
        self.assertEqual(self.ask(f'YMD {at(2026, 12, 11, 0, 0)}'), f'20261211 {at(2026, 12, 11)}')
        self.assertEqual(self.ask('EPOCH 20270101'), str(at(2027, 1, 1)))
        for ym, days in [(202402, 29), (202602, 28), (210002, 28), (200002, 29), (202612, 31), (202611, 30), (202613, 0)]:
            self.assertEqual(self.ask(f'DAYS {ym}'), str(days), ym)

    def test_parsing(self):
        t = at(2026, 12, 10, 12)
        self.assertEqual(self.elog(t, '65939.4', '91.4', '2199.1', '1483.1', '13.67')[:3], ['1', '1', '0'])
        self.assertEqual(self.elog(t, '65939.4', '91.4', '2199.1', '1483.1', '13.67')[1], '0')   # the same again
        self.assertEqual(self.elog(t, '65939.5', '91.4', '2199.1', '1483.1', '13.67')[1], '1')   # corrected
        for bad in [f'ELOG|S|{t}|1e5|-|-|-|-', f'ELOG|S|{t}|1.|-|-|-|-', f'ELOG|S|{t}|.5|-|-|-|-', f'ELOG|S|{t}|--|-|-|-|-',
                    f'ELOG|S|{t}|1|2|3|4', f'ELOG|S|{t}|1|2|3|4|5|6', f'ELOG|S|x{t}|1|2|3|4|5', 'ELOG|S|99|1|2|3|4|5',
                    f'ELOG|S|{t}| 1|2|3|4|5', 'EDAY|S|20261301|1|2|3|4|5', 'EDAY|S|20260230|1|2|3|4|5',
                    'ENERGY|202613|E|1|2|kWh', 'ENERGY|202612|X|1|2|kWh', 'ENERGY|202612|E|1|2|', 'ENERGY|202612|E|1|2|kWhkWh',
                    'ENERGY|2026120|E|1|2|kWh', 'ELOG|S']:
            self.assertEqual(self.line(bad)[1], '0', bad)
        self.assertEqual(self.line('ELOG|END|3')[:5], ['1', '0', '1', '0', '0'])
        self.assertEqual(self.line('EDAY|FAIL|busy')[:5], ['1', '0', '2', '1', '1'])
        self.assertEqual(self.line('ENERGY|202612|FAIL|server')[:6], ['1', '0', '3', '1', '0', '202612'])
        self.assertEqual(self.line('PING')[0], '0')
        self.assertEqual(self.line('-1.5|x')[0], '0')
        self.assertEqual(self.line('ENERGY|202612|E|-1.5|65939.4|kWh')[1], '1')   # a negative value is a number

    def test_order_and_capacity(self):
        base = at(2026, 12, 8)
        for i in [3, 1, 2, 0]:   # out of order: kept sorted
            self.elog(base + i * 600, str(i))
        self.assertEqual(self.view(0, base + 3600)['latest'], '3.0000')
        for i in range(4, 330):   # more than kept: the oldest go
            r = self.elog(base + i * 600, str(i))
        self.assertEqual(r[6], '320')
        self.assertEqual(self.elog(base, '0')[1], '0')   # older than everything kept: dropped
        for d in range(1, 31):
            self.line(f'EDAY|S|202611{d:02d}|{d}|-|-|-|-')
        for d in range(1, 32):
            r = self.line(f'EDAY|S|202612{d:02d}|{30 + d}|-|-|-|-')
        self.assertEqual(r[7], '61')
        for d in range(1, 12):
            r = self.line(f'EDAY|S|202701{d:02d}|{61 + d}|-|-|-|-')
        self.assertEqual(r[7], '72')

    def test_today(self):
        self.elog(at(2026, 12, 9, 23, 50), '100.0')
        self.elog(at(2026, 12, 10, 0, 10), '100.5')
        self.elog(at(2026, 12, 10, 12), '103.0')
        v = self.view(0, at(2026, 12, 10, 12, 5))
        self.assertEqual(v['today'], '3.0000')               # from the last sample before midnight
        self.assertEqual(self.view(0, at(2026, 12, 11, 0, 5))['today'], 'nan')   # nothing today yet
        self.ask('CLEAR')
        self.elog(at(2026, 12, 10, 0, 10), '100.5')
        self.elog(at(2026, 12, 10, 12), '103.0')
        self.assertEqual(self.view(0, at(2026, 12, 10, 12, 5))['today'], '2.5000')   # else the first after midnight
        self.elog(at(2026, 12, 10, 12, 10), '1.0')   # meter replaced
        v = self.view(0, at(2026, 12, 10, 12, 15))
        self.assertEqual((v['today'], v['reset']), ('-99.5000', '1'))

    def test_rate_and_stale(self):
        t0 = at(2026, 12, 10, 9)
        for i, val in enumerate(['100', '100', '101', '101', '101', '103']):
            self.elog(t0 + i * 600, val)
        v = self.view(0, t0 + 3600)
        self.assertEqual((v['rate'], v['changed'], v['stale']), ('4.0000', str(t0 + 3000), '0'))   # 2 in 30 min
        self.elog(t0 + 3600, '103')
        v = self.view(0, t0 + 3700)
        self.assertEqual((v['rate'], v['stale']), ('4.0000', '1'))   # "갱신 없음" next to the last rate
        self.ask('CLEAR')
        self.elog(t0, '100'); self.elog(t0 + 600, '101')
        self.assertEqual(self.view(0, t0 + 700)['rate'], 'nan')   # one change: no interval yet
        self.elog(t0 + 1200, '-')   # not read: skipped, not a change
        self.elog(t0 + 1800, '102')
        self.assertEqual(self.view(0, t0 + 1900)['rate'], '3.0000')   # 1 in 20 min (changes at +10 and +30 min)

    def test_month_average_forecast(self):
        now = at(2026, 12, 10, 12)
        self.line('ENERGY|202612|E|171.7|65939.4|kWh')
        self.line('ENERGY|202612|G|3.1|87.7|m3')
        self.line('ENERGY|202612|END|2')
        self.line('ENERGY|202611|E|520.0|65767.7|kWh')
        self.line('ENERGY|202611|END|1')
        for d, val in [(3, 65800.0), (5, 65830.0), (10, 65900.0)]:
            self.line(f'EDAY|S|202612{d:02d}|{val}|-|-|-|-')
        self.elog(now - 600, '65939.4')
        v = self.view(0, now)
        self.assertEqual(v['start'], '65767.7000')
        self.assertEqual(v['month'], '171.7000')
        self.assertEqual(v['avg'], '14.2857')                    # (65900 - 65800) / 7 days (3rd..10th)
        self.assertEqual(v['forecast'], f'{171.7 + 100 / 7 * 21.5:.4f}')   # 21.5 days left
        self.assertEqual(v['last'], '520.0000')
        self.assertEqual(v['unit'], 'kWh')
        self.assertEqual(self.view(1, now)['unit'], 'm3')
        self.assertEqual(self.view(4, now)['unit'], 'm3?')        # default until ENERGY says
        # the 7-day window: the 2nd is 8 days back, not counted
        self.line('EDAY|S|20261202|65700|-|-|-|-')
        self.assertEqual(self.view(0, now)['avg'], '14.2857')
        # less than 2 days apart: not enough data
        self.ask('CLEAR')
        self.line('EDAY|S|20261209|10|-|-|-|-'); self.line('EDAY|S|20261210|12|-|-|-|-')
        self.assertEqual(self.view(0, now)['avg'], 'nan')
        # last month's end counts: on the 2nd, the 25th of November .. the 2nd
        self.ask('CLEAR')
        self.line('EDAY|S|20261125|100|-|-|-|-'); self.line('EDAY|S|20261202|170|-|-|-|-')
        self.assertEqual(self.view(0, at(2026, 12, 2, 8))['avg'], '10.0000')

    def test_bad_month_lines_keep_what_is_there(self):
        now = at(2026, 12, 10, 12)
        self.line('ENERGY|202612|E|171.7|65939.4|kWh'); self.line('ENERGY|202611|E|520.0|65767.7|kWh')
        self.line('ENERGY|202610|FAIL|server')        # a month not kept: fails, takes no slot
        self.line('ENERGY|202610|E|x|1|kWh')          # a bad line of another month
        self.line('ENERGY|202610|Q|1|1|kWh')
        v = self.view(0, now)
        self.assertEqual((v['start'], v['last']), ('65767.7000', '520.0000'))
        self.line('ENERGY|202701|E|1.0|66000.0|kWh')  # a good line of a new month: the oldest goes
        self.assertEqual(self.view(0, at(2027, 1, 2))['last'], '171.7000')

    def test_no_forecast_when_the_meter_fell(self):
        now = at(2026, 12, 10, 12)
        self.line('ENERGY|202612|E|171.7|65939.4|kWh')
        for d, val in [(3, 65800.0), (5, 100.0), (10, 170.0)]:   # replaced on the 5th
            self.line(f'EDAY|S|202612{d:02d}|{val}|-|-|-|-')
        v = self.view(0, now)
        self.assertEqual((v['avg'], v['forecast']), ('nan', 'nan'))
        self.ask('CLEAR')
        self.line('EDAY|S|20261205|100|-|-|-|-'); self.line('EDAY|S|20261209|140|-|-|-|-')
        self.elog(now, '5')   # fell after the newest day
        self.assertEqual(self.view(0, now)['avg'], 'nan')

    def test_missing_and_partial_rounds(self):
        now = at(2026, 12, 10, 12)
        self.assertEqual(self.ask(f'MISSING {now} 111'), str(2 | 4 | 8))
        self.assertEqual(self.ask(f'MISSING {now} 100'), '0')          # ELOG is pushed: never missing
        self.line('EDAY|S|20261209|1|-|-|-|-')
        self.assertEqual(self.ask(f'MISSING {now} 010'), '2')          # yesterday's is not today's
        self.assertEqual(self.ask(f'MISSING {at(2026, 12, 10, 1, 0)} 010'), '0')   # before 01:05 the 9th is the day
        self.line('EDAY|S|20261210|2|-|-|-|-')
        self.line('ENERGY|202612|E|1|2|kWh')                           # no END yet: still missing
        self.line('ENERGY|202611|E|1|2|kWh'); self.line('ENERGY|202611|END|1')
        self.assertEqual(self.ask(f'MISSING {now} 111'), '4')
        self.ask(f'START {255 & ~4}')                                  # only this month is asked
        self.assertEqual(self.ask(f'NEXT 1 {now} 111'), 'ENERGY|2026|12')
        self.ask('SENT 1'); self.line('ENERGY|202612|END|1'); self.ask('ANSWER 2')
        self.assertEqual(self.ask(f'NEXT 3 {now} 111'), '-')
        self.assertEqual(self.ask(f'MISSING {now} 111'), '0')

    def test_month_turned(self):
        dec, jan = at(2026, 12, 31, 12), at(2027, 1, 1, 0, 10)
        self.line('ENERGY|202612|E|500|66000|kWh'); self.line('ENERGY|202612|END|1')
        self.line('ENERGY|202701|E|0|66010|kWh'); self.line('ENERGY|202701|END|1')
        self.assertEqual(self.ask(f'MISSING {dec} 001'), '8')      # November was never read
        self.assertEqual(self.ask(f'MISSING {jan} 001'), '0')      # December counts as read...
        self.ask(f'TURNED {jan}')
        self.assertEqual(self.ask(f'MISSING {jan} 001'), '8')      # ...until the month turned
        self.line('ENERGY|202612|E|510|66010|kWh'); self.line('ENERGY|202612|END|1')
        self.assertEqual(self.ask(f'MISSING {jan} 001'), '0')

    def test_month_without_day_one(self):
        now = at(2026, 12, 10, 12)
        self.line('EDAY|S|20261205|500|-|-|-|-')
        self.elog(now, '560')
        v = self.view(0, now)
        self.assertEqual((v['start'], v['base'], v['first'], v['month']), ('nan', '500.0000', '1', '60.0000'))
        self.assertEqual(self.ask(f'GRAPH 0 {now}'), '2 4.0000,0.0000 9.5000,60.0000')

    def test_graph(self):
        now = at(2026, 12, 10, 12)
        self.line('ENERGY|202612|E|171.7|65939.4|kWh')
        for d, val in [(3, 65800.0), (5, 65830.0)]:
            self.line(f'EDAY|S|202612{d:02d}|{val}|-|-|-|-')
        self.line('EDAY|S|20261130|65700|-|-|-|-')   # last month: not in this month's line
        self.elog(now, '65939.4')
        pts = self.ask(f'GRAPH 0 {now}').split()
        self.assertEqual(pts[0], '4')
        self.assertEqual(pts[1], '0.0000,0.0000')
        self.assertEqual(pts[2], '2.0000,32.3000e')   # day 1 -> first record: an estimate
        self.assertEqual(pts[3], '4.0000,62.3000')
        self.assertEqual(pts[4], '9.5000,171.7000')
        self.line('EDAY|S|20261201|65768|-|-|-|-')   # day 1's own sample: nothing estimated
        self.assertNotIn('e', self.ask(f'GRAPH 0 {now}'))

    def test_requests(self):
        now = at(2026, 12, 10, 12)
        caps = '111'
        self.ask('START')
        self.assertEqual(self.ask(f'NEXT 1000 {now} {caps}'), 'ELOG|0')
        self.assertEqual(self.ask(f'NEXT 1000 {now} {caps}'), 'ELOG|0')   # nothing changes until it is sent
        self.ask('SENT 1000')
        self.assertEqual(self.ask(f'NEXT 2000 {now} {caps}'), '-')       # one at a time
        self.elog(now, '1')
        self.line('ELOG|END|1'); self.assertEqual(self.ask('ANSWER 2500'), '1 1')
        self.assertEqual(self.ask(f'NEXT 2600 {now} {caps}'), 'EDAY|0')
        self.ask('SENT 2600')
        self.assertEqual(self.ask(f'NEXT 17599 {now} {caps}'), '-')
        self.assertEqual(self.ask(f'NEXT 17600 {now} {caps}'), 'ENERGY|2026|12')   # 15 s without an answer: next
        self.ask('SENT 17600')
        self.line('ENERGY|202611|END|0'); self.assertEqual(self.ask('ANSWER 18000'), '2 1')   # another month: not ours
        self.line('ENERGY|202612|FAIL|busy'); self.assertEqual(self.ask('ANSWER 18000'), '2 1')
        self.assertEqual(self.ask(f'NEXT 27999 {now} {caps}'), '-')                 # busy: again after 10 s
        self.assertEqual(self.ask(f'NEXT 28001 {now} {caps}'), 'ENERGY|2026|12')
        self.ask('SENT 28001')
        self.line('ENERGY|202612|FAIL|busy'); self.assertEqual(self.ask('ANSWER 29000'), '3 1')   # only once
        self.assertEqual(self.ask(f'NEXT 29001 {now} {caps}'), 'ENERGY|2026|11')
        self.ask('SENT 29001')
        self.line('ENERGY|202611|END|5'); self.assertEqual(self.ask('ANSWER 30000'), '4 1')
        self.assertEqual(self.ask(f'NEXT 30001 {now} {caps}'), '-')
        self.assertEqual(self.ask('ANSWER 30002'), '4 0')   # finished
        # next connect: from the newest sample and day kept; only what CAPS lists
        self.line('EDAY|S|20261210|5|-|-|-|-')
        self.ask('START')
        self.assertEqual(self.ask(f'NEXT 1 {now} 010'), 'EDAY|20261210')
        self.ask('START')
        self.assertEqual(self.ask(f'NEXT 1 {now} 100'), f'ELOG|{now}')
        self.ask('START')
        self.assertEqual(self.ask(f'NEXT 1 {at(2027, 1, 2)} 001'), 'ENERGY|2027|01')
        self.ask('SENT 1'); self.line('ENERGY|202701|END|0'); self.ask('ANSWER 2')
        self.assertEqual(self.ask(f'NEXT 3 {at(2027, 1, 2)} 001'), 'ENERGY|2026|12')   # January -> December


if __name__ == '__main__':
    unittest.main()
