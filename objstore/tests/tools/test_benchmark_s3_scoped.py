"""Offline regression for tools/benchmark_s3.py, default mode and the opt-in scoped mode.

usage: python3 -B test_benchmark_s3_scoped.py

No AWS, no network and no HDF5 build: the h5ls, h5dump and h5stat programs are small fake
scripts that log their argument vector and environment, and that behave like the real
drivers only when the contract is followed (scoped:// needs HDF5_DRIVER=scoped and a plugin
directory holding libh5fd_scoped.so; ROS3 needs --vfd-name=ros3 and no driver variable).
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True
TOOLS = Path(__file__).resolve().parents[2] / 'tools'
sys.path.insert(0, str(TOOLS))
import benchmark_s3 as bench

SCRIPT = TOOLS / 'benchmark_s3.py'
ROOT_O = '488af1eb4e5319ce1da6d6bca4a10fc378d074383017a150a5ee9ca7073f37ed'
ROOT_P = '72eb21b5b381dc63b94f26c719051a9b6fec59d05fa4c497b2592581dd899eed'
LIN_O = 'experiments/objperf/1798632415383/original/lineage'
LIN_P = 'experiments/objperf/1798632415383/paged/lineage'
BUCKET = 'gheber-hdf5-objstore-test'

FAKE = r'''#!%(python)s
import json, os, sys
tool = os.path.basename(sys.argv[0])
args = sys.argv[1:]
target = args[-1]
mode = os.environ.get('FAKE_MODE', '')
with open(os.environ['FAKE_LOG'], 'a') as f:
    f.write(json.dumps(dict(tool=tool, args=args, cwd=os.getcwd(),
                            env={k: v for k, v in os.environ.items()
                                 if k.startswith(('HDF5_', 'AWS_', 'HTTPS_'))})) + '\n')
scoped = target.startswith('scoped://')
driver = os.environ.get('HDF5_DRIVER')
if scoped:
    plugin = os.path.join(os.environ.get('HDF5_PLUGIN_PATH', '/nonexistent'), 'libh5fd_scoped.so')
    healthy = driver == 'scoped' and os.path.exists(plugin) and not any(a.startswith('--vfd') for a in args)
    if mode == 'fallback':
        pass  # a broken build that answers without the plugin
    elif not healthy or mode == 'scopedfail':
        sys.stderr.write('unable to open file\n'); sys.exit(1)
else:
    if driver or '--vfd-name=ros3' not in args:
        sys.stderr.write('ros3 contract violated\n'); sys.exit(1)
if tool == 'h5ls':
    if mode == 'empty': sys.exit(0)
    if mode == 'null': print('/empty Dataset {0}'); sys.exit(0)
    sys.stdout.write('/ Group\n/g Group\n/g/a\\ b Dataset {300/Inf}\n/g/m Dataset {40, 6}\n/g/s Dataset {SCALAR}\n')
    if mode == 'partial': sys.exit(1)
elif tool == 'h5stat':
    sys.stdout.write('Filename: %%s\nFile information\n\t# of unique groups: 2\n' %% target)
elif '-d' in args:
    if mode == 'filter': sys.stderr.write('HDF5-DIAG: required filter not registered\n')
    print('HDF5 "%%s" {' %% target)
    for i in range(args.count('-d') - (mode == 'missing')):
        print('DATA {')
        if mode != 'blank' or i != 1: print('   (0): 0')
        print('}')
    print('}')
else:
    sys.stdout.write('HDF5 "%%s" {\nGROUP "/" {\n}\n}\n' %% target)
if scoped and mode == 'diff' and tool == 'h5stat':
    sys.stdout.write('extra\n')
'''


def snap(pair, lineage, root):
    return '--snapshot=%s=%s/%s' % (pair, lineage, root)


class Base(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self._tmp.cleanup)
        self.tmp = Path(self._tmp.name)
        self.build = self.tmp / 'build'
        self.bindir = self.build / 'hdf5-prefix' / 'bin'
        self.bindir.mkdir(parents=True)
        for t in ('h5ls', 'h5dump', 'h5stat'):
            p = self.bindir / t
            p.write_text(FAKE % dict(python=sys.executable))
            p.chmod(0o755)
        (self.build / 'plugin').mkdir()
        (self.build / 'plugin' / 'libh5fd_scoped.so').write_bytes(b'')
        self.log = self.tmp / 'calls.jsonl'

    def run_bench(self, *args, mode='', env=None):
        e = dict(os.environ, FAKE_LOG=str(self.log), FAKE_MODE=mode, HDF5_DRIVER='ambient-driver',
                 HDF5_PLUGIN_PATH='/ambient/plugins', AWS_ACCESS_KEY_ID='ambient-key',
                 AWS_PROFILE='ambient-profile', HDF5_OBJSTORE_STATS='ambient')
        e.update(env or {})
        out = self.tmp / 'out'
        r = subprocess.run([sys.executable, '-B', str(SCRIPT), '--build', str(self.build), '--out', str(out), *args],
                           env=e, capture_output=True, text=True, timeout=60, cwd=self.tmp)
        return r, out

    def calls(self):
        return [json.loads(l) for l in self.log.read_text().splitlines()] if self.log.exists() else []


class Helpers(unittest.TestCase):
    def test_parse_snapshot_keeps_slashes_in_lineage(self):
        self.assertEqual(bench.parse_snapshot('ATL03=%s/%s' % (LIN_O, ROOT_O)), ('ATL03', LIN_O, ROOT_O))
        self.assertEqual(bench.parse_snapshot('banana=a/' + ROOT_P), ('banana', 'a', ROOT_P))

    def test_parse_snapshot_rejects(self):
        for bad in ('ATL03=a/' + '0' * 64, *('ATL03=a' + c + 'b/' + ROOT_O for c in '=@+,'),
                    'ATL03', 'nope=a/' + ROOT_O, 'ATL03=' + ROOT_O, 'ATL03=/' + ROOT_O, 'ATL03=a//' + ROOT_O,
                    'ATL03=a/' + ROOT_O[:-1], 'ATL03=a/' + ROOT_O.upper(), 'ATL03=../x/' + ROOT_O,
                    'ATL03=a/./b/' + ROOT_O, 'ATL03=a b/' + ROOT_O, 'ATL03=a:b/' + ROOT_O, 'ATL03=a/b'):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                bench.parse_snapshot(bad)

    def test_driver_limits(self):
        with self.assertRaises(ValueError):
            bench.parse_snapshot('ATL03=' + 'a' * 4097 + '/' + ROOT_O)
        self.assertFalse(bench.BUCKET_RE.fullmatch('a..b'))
        self.assertTrue(bench.REGION_RE.fullmatch('local1'))
        self.assertFalse(bench.REGION_RE.fullmatch('r' * 64))

    def test_scoped_uri(self):
        self.assertEqual(bench.scoped_uri('b', 'us-east-2', 'x/y/z', ROOT_O), 'scoped://b/us-east-2/x/y/z/' + ROOT_O)

    def test_medians_skip_unequal_and_failed_rows(self):
        rows = [dict(pair='p', step='h5ls', equal=True, ros3=1.0, scoped=2.0),
                dict(pair='p', step='h5ls', equal=True, ros3=3.0, scoped=4.0),
                dict(pair='p', step='h5ls', equal=True, ros3=5.0, scoped=6.0),
                dict(pair='p', step='h5ls', equal=False, ros3=99.0, scoped=0.1),
                dict(pair='p', step='h5ls', driver='scoped', status='failed', seconds=0.0)]
        m = bench.medians(rows)
        self.assertEqual(m, [dict(pair='p', step='h5ls', n=3, ros3=3.0, scoped=4.0, ratio=4.0 / 3.0)])

    def test_first_difference(self):
        self.assertEqual(bench.first_difference(b'a\nb\n', b'a\nb\n'), 'none')
        self.assertIn('line 2', bench.first_difference(b'a\nb\n', b'a\nc\n'))


class ScopedMode(Base):
    ARGS = ['--compare', 'scoped', '--pair', 'ATL03', snap('ATL03', LIN_O, ROOT_O), snap('page8mib', LIN_P, ROOT_P)]

    def test_two_atl03_files(self):
        r, out = self.run_bench(*self.ARGS, '--repeats', '2', '--profile', 'hdf5-objstore')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        calls = self.calls()
        # Control run with a hidden plugin, then 2 pairs x 2 repeats x 4 steps x 2 drivers.
        self.assertEqual(len(calls), 1 + 2 * 2 * 4 * 2)
        scoped = [c for c in calls[1:] if c['args'][-1].startswith('scoped://')]
        ros3 = [c for c in calls[1:] if c['args'][-1].startswith('s3://')]
        self.assertEqual((len(scoped), len(ros3)), (16, 16))
        targets = {c['args'][-1] for c in scoped}
        self.assertEqual(targets, {'scoped://%s/us-east-2/%s/%s' % (BUCKET, LIN_O, ROOT_O),
                                   'scoped://%s/us-east-2/%s/%s' % (BUCKET, LIN_P, ROOT_P)})
        plugins = str((self.build / 'plugin').resolve())
        for c in scoped:
            self.assertFalse([a for a in c['args'] if a.startswith('--vfd')], c)
            self.assertEqual(c['env']['HDF5_DRIVER'], 'scoped')
            self.assertEqual(c['env']['HDF5_PLUGIN_PATH'], plugins)
            self.assertEqual(c['env']['AWS_PROFILE'], 'hdf5-objstore')
            self.assertNotIn('AWS_ACCESS_KEY_ID', c['env'])
            self.assertNotIn('HDF5_OBJSTORE_STATS', c['env'])
        for c in ros3:
            self.assertIn('--vfd-name=ros3', c['args'])
            for k in ('HDF5_DRIVER', 'HDF5_PLUGIN_PATH', 'HDF5_OBJSTORE_STATS', 'AWS_ACCESS_KEY_ID'):
                self.assertNotIn(k, c['env'])
            self.assertEqual(c['env']['AWS_PROFILE'], 'hdf5-objstore')
        # The control hides the plugin, so no other driver can have answered for the scoped name.
        self.assertEqual(calls[0]['env']['HDF5_PLUGIN_PATH'], str(out / 'no-plugin'))
        self.assertFalse(list((out / 'no-plugin').iterdir()))

    def test_report(self):
        r, out = self.run_bench(*self.ARGS, '--repeats', '2')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        report = json.loads((out / 'summary.json').read_text())
        self.assertTrue(report['ok'] and report['no_plugin_control_refused'])
        self.assertEqual(report['profile'], 'hdf5-objstore')
        self.assertEqual(report['snapshots'], {'ATL03': '%s/%s' % (LIN_O, ROOT_O), 'page8mib': '%s/%s' % (LIN_P, ROOT_P)})
        self.assertEqual(len(report['rows']), 2 * 2 * 4)
        self.assertTrue(all(x['equal'] for x in report['rows']))
        orders = {(x['rep'], tuple(x['order'])) for x in report['rows']}
        self.assertEqual(orders, {(0, ('ros3', 'scoped')), (1, ('scoped', 'ros3'))})
        self.assertEqual(len(report['medians']), 2 * 4)
        for m in report['medians']:
            self.assertEqual(m['n'], 2)
            self.assertAlmostEqual(m['ratio'], m['scoped'] / m['ros3'])
        self.assertIn('scoped/ros', r.stdout)

    def test_same_arguments_for_both_drivers(self):
        r, out = self.run_bench(*self.ARGS)
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        by = {}
        for c in self.calls()[1:]:
            drv = 'scoped' if c['args'][-1].startswith('scoped') else 'ros3'
            by.setdefault(drv, []).append([c['tool']] + [a for a in c['args'][:-1] if not a.startswith('--vfd')])
        self.assertEqual(by['scoped'], by['ros3'])
        first = [x for x in by['ros3'] if x[0] == 'h5dump' and '-d' in x][0]
        self.assertEqual(first[:3], ['h5dump', '-A', '0'])
        self.assertEqual(first.count('-d'), 4)  # three datasets, one split across two slabs
        self.assertIn('--enable-error-stack=2', first)
        self.assertIn('/g/a b', first)  # h5ls escapes the space, the dump selection does not

    def test_normalized_outputs_equal_and_stored(self):
        r, out = self.run_bench(*self.ARGS, '--workload', 'structure')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        d = out / 'ATL03-0'
        self.assertIn(ROOT_O, (d / 'h5stat-scoped').read_text())  # raw output is kept
        self.assertEqual(len(list(d.glob('*.err'))), 6)

    def test_first100_alone_lists_over_ros3_untimed(self):
        r, out = self.run_bench(*self.ARGS, '--workload', 'first100')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        calls = self.calls()
        # Control, then per pair one untimed ROS3 listing and the two timed dumps.
        self.assertEqual([c['tool'] for c in calls], ['h5ls'] + ['h5ls', 'h5dump', 'h5dump'] * 2)
        self.assertTrue(calls[1]['args'][-1].startswith('s3://'))
        report = json.loads((out / 'summary.json').read_text())
        self.assertEqual([x['step'] for x in report['rows']], ['first100'] * 2)

    def test_discovery_failure_never_dumps(self):
        for workload in ('all', 'first100'):
            for mode in ('empty', 'null', 'partial'):
                with self.subTest(workload=workload, mode=mode):
                    d = self.tmp / 'out' / 'ATL03-0'
                    d.mkdir(parents=True, exist_ok=True)
                    (d / 'h5ls-ros3').write_text('/stale Dataset {9}\n')
                    start = len(self.calls())
                    r, out = self.run_bench(*self.ARGS, '--workload', workload, mode=mode)
                    self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
                    calls = self.calls()[start:]
                    self.assertFalse(any('-d' in c['args'] or '-A' in c['args'] for c in calls))
                    self.assertEqual(sum(c['tool'] == 'h5ls' and '--vfd-name=ros3' in c['args'] for c in calls), 2)
                    report = json.loads((out / 'summary.json').read_text())
                    self.assertFalse(report['ok'])
                    self.assertNotIn('first100', {m['step'] for m in report['medians']})

    def test_matching_but_invalid_dumps_fail(self):
        for mode in ('blank', 'missing', 'filter'):
            with self.subTest(mode=mode):
                r, out = self.run_bench(*self.ARGS, '--workload', 'first100', mode=mode)
                self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
                report = json.loads((out / 'summary.json').read_text())
                self.assertFalse(report['ok'])
                self.assertEqual(report['medians'], [])
                self.assertEqual([row['status'] for row in report['rows']], ['failed'] * 4)

    def test_mismatch_fails_and_is_not_timed(self):
        r, out = self.run_bench(*self.ARGS, mode='diff')
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        self.assertIn('equal=False', r.stdout)
        self.assertIn('DIFF ATL03 0 h5stat line 4', r.stdout)
        report = json.loads((out / 'summary.json').read_text())
        self.assertFalse(report['ok'])
        self.assertNotIn('h5stat', {m['step'] for m in report['medians']})
        self.assertIn('h5ls', {m['step'] for m in report['medians']})

    def test_possible_fallback_aborts_before_timing(self):
        r, out = self.run_bench(*self.ARGS, mode='fallback')
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('fallback possible', r.stderr + r.stdout)
        self.assertEqual(len(self.calls()), 1)
        self.assertFalse((out / 'summary.json').exists())

    def test_scoped_failure_is_recorded_not_timed(self):
        r, out = self.run_bench(*self.ARGS, '--workload', 'structure', mode='scopedfail')
        self.assertEqual(r.returncode, 1, r.stdout + r.stderr)
        report = json.loads((out / 'summary.json').read_text())
        self.assertFalse(report['ok'])
        failed = [x for x in report['rows'] if x.get('status') == 'failed']
        self.assertEqual(len(failed), 6)  # 3 steps x 2 pairs
        self.assertTrue(all(x['driver'] == 'scoped' and x['rc'] == 1 for x in failed))
        self.assertEqual(report['medians'], [])


class ScopedRefusals(Base):
    def refuse(self, *args, text):
        r, out = self.run_bench(*args)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn(text, r.stderr)
        self.assertEqual(self.calls(), [])
        self.assertFalse(out.exists())

    def test_positive_limits(self):
        for flag in ('--timeout', '--repeats'):
            for value in ('0', '-1'):
                with self.subTest(flag=flag, value=value):
                    self.refuse(flag, value, text='must be positive')

    def test_missing_snapshot(self):
        self.refuse('--compare', 'scoped', '--pair', 'ATL03', snap('ATL03', LIN_O, ROOT_O), text='needs --snapshot for page8mib')

    def test_snapshot_without_scoped_mode(self):
        self.refuse(snap('ATL03', LIN_O, ROOT_O), text='need --compare scoped')

    def test_unselected_snapshot(self):
        self.refuse('--compare', 'scoped', '--pair', 'banana', snap('ATL03', LIN_O, ROOT_O), snap('banana', 'x', ROOT_P),
                    text='unselected pair ATL03')

    def test_duplicate_snapshot(self):
        self.refuse('--compare', 'scoped', '--pair', 'banana', snap('banana', 'x', ROOT_O), snap('banana', 'y', ROOT_P),
                    text='two snapshots for banana')

    def test_bad_snapshot(self):
        self.refuse('--compare', 'scoped', '--pair', 'banana', snap('banana', 'x', 'beef'), text='64 lowercase hex')

    def test_missing_plugin(self):
        (self.build / 'plugin' / 'libh5fd_scoped.so').unlink()
        self.refuse('--compare', 'scoped', '--pair', 'banana', snap('banana', 'x', ROOT_O), text='no libh5fd_scoped')

    def test_index_stats_rejected(self):
        self.refuse('--compare', 'scoped', '--pair', 'banana', snap('banana', 'x', ROOT_O), '--index-stats',
                    text='objstore driver only')

    def test_bad_bucket(self):
        self.refuse('--compare', 'scoped', '--pair', 'banana', snap('banana', 'x', ROOT_O), '--scoped-bucket', 'a/b',
                    text='invalid')


class DefaultMode(Base):
    def test_defaults_are_unchanged(self):
        r, out = self.run_bench('--pair', 'banana', '--workload', 'structure')
        # The fake has no objstore driver, so the objstore side fails; the ros3 side and the calls are what matter.
        calls = self.calls()
        self.assertEqual([c['tool'] for c in calls], ['h5ls', 'h5ls', 'h5stat', 'h5stat', 'h5dump', 'h5dump'])
        ros, obj = calls[0], calls[1]
        self.assertEqual(ros['args'][:2], ['--vfd-name=ros3', '-r'])
        self.assertTrue(ros['args'][-1].endswith('Banana-1_UDAR_NWDF_v2.h5'))
        self.assertEqual(obj['args'][0], '--vfd-name=objstore')
        self.assertTrue(obj['args'][1].startswith('--vfd-info=commit=7d90443c'))
        self.assertTrue(obj['args'][-1].endswith('Banana-1_UDAR_NWDF_v2.h5os'))
        for c in (ros, obj):
            self.assertEqual(c['env']['AWS_PROFILE'], 'hdf5-objstore')
            self.assertEqual(c['env']['AWS_REGION'], 'us-east-2')
            self.assertEqual(c['env']['HDF5_OBJSTORE_STATS'], '1')
            self.assertEqual(c['env']['HDF5_PLUGIN_PATH'], str(self.build.resolve() / 'plugins'))
        self.assertNotIn('HDF5_OBJSTORE_INDEX_STATS', ros['env'])
        self.assertEqual(r.returncode, 1)
        self.assertIsInstance(json.loads((out / 'summary.json').read_text()), list)

    def test_default_summary_keys(self):
        # Replace the objstore side by a ros3-compatible fake: same output, so the rows are produced.
        for t in ('h5ls', 'h5dump', 'h5stat'):
            p = self.bindir / t
            p.write_text(p.read_text().replace("if driver or '--vfd-name=ros3' not in args:",
                                               "if '--vfd-name=ros3' not in args and '--vfd-name=objstore' not in args:"))
        r, out = self.run_bench('--pair', 'banana', '--workload', 'structure')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        rows = json.loads((out / 'summary.json').read_text())
        self.assertEqual(sorted(rows[0]), ['datasets', 'equal', 'objstore', 'pair', 'rep', 'ros3', 'step'])
        self.assertIn('obj/ros=', r.stdout)

    def test_scoped_flags_not_accepted_by_default(self):
        r, _ = self.run_bench('--scoped-plugins', str(self.build / 'plugin'))
        self.assertNotEqual(r.returncode, 0)
        self.assertEqual(self.calls(), [])


if __name__ == '__main__':
    unittest.main()
