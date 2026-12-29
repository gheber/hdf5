"""Regression test for the objperf CLI (read, write, update and commit modes).

usage: test_objperf.py /path/to/objperf

Uses only temporary directories and local files. The paired-read tests (sec2 against sec2)
need a dataset: they generate it with h5py and numpy and are skipped when those are missing.
The objperf write base file is empty, so it cannot serve as a read source.
"""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

OBJPERF = None
SCHEMA = 'objperf.result'
TIMER_KEYS = ['open', 'read', 'write', 'close', 'decide', 'publish', 'free']
NULL_COUNTERS = ['requests', 'bytes_read', 'bytes_written', 'cache_hits', 'cache_misses', 'retries']
ELEMENTS = 4096

try:
    import h5py
    import numpy
except ImportError:
    h5py = None

# Optional: validate every JSONL record against the schema when jsonschema is installed.
try:
    import jsonschema
except ImportError:
    jsonschema = None
VALIDATOR = None


def run(*args, expect=0):
    p = subprocess.run([OBJPERF, *args], capture_output=True, text=True, timeout=300)
    if expect is not None and p.returncode != expect:
        raise AssertionError('rc=%d (want %d) args=%s\nstdout:\n%s\nstderr:\n%s' %
                             (p.returncode, expect, args, p.stdout, p.stderr))
    return p


def records(p):
    rows = [json.loads(line) for line in p.stdout.splitlines()]
    for r in rows:
        assert r['schema'] == SCHEMA and r['schema_version'] == 1, r
        if VALIDATOR is not None:
            VALIDATOR.validate(r)
    assert rows and len({r['run_id'] for r in rows}) == 1
    return rows


def kinds(rows):
    return [r['record'] for r in rows]


def check_envelope_timers(t, nulls):
    assert list(t) == TIMER_KEYS, t
    for k in TIMER_KEYS:
        if k in nulls:
            assert t[k] is None, (k, t)
        else:
            assert isinstance(t[k], float) and t[k] >= 0, (k, t)


class WriteModes(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.store = str(Path(self.tmp.name) / 'run')

    def write_args(self, mode, updates, fmt):
        a = ['--mode=' + mode, '--store=' + self.store, '--elements=%d' % ELEMENTS,
             '--update-elements=16', '--format=' + fmt]
        if updates is not None:
            a.append('--updates=%d' % updates)
        return a

    def test_write_jsonl(self):
        rows = records(run(*self.write_args('write', 2, 'jsonl')))
        self.assertEqual(kinds(rows), ['run'] + ['transaction'] * 3 +
                         ['verified'] * 3 + ['summary'])
        meta = rows[0]['metadata']
        self.assertEqual(meta['tool'], 'objperf')
        self.assertEqual(meta['time_unit'], 'seconds')
        self.assertIn('--mode=write', meta['argv'])
        tx = rows[1:4]
        self.assertEqual([t['version'] for t in tx], [0, 1, 2])
        self.assertEqual(len({t['commit'] for t in tx}), 3)
        self.assertEqual([t['elements'] for t in tx], [ELEMENTS, 16, 16])
        self.assertEqual([t['start'] for t in tx], [0, 0, 16])
        for t in tx:
            self.assertEqual(t['mode'], 'write')
            check_envelope_timers(t['timers_s'], nulls={'read'})
            c = t['counters']
            self.assertEqual(c['logical_bytes'], t['elements'] * 4)
            for k in ['eoa_bytes', 'eof_bytes', 'store_dir_bytes']:
                self.assertGreater(c[k], 0)
            self.assertIsInstance(c['store_dir_bytes_delta'], int)
            for k in NULL_COUNTERS:
                self.assertIsNone(c[k], k)
        self.assertGreater(tx[0]['counters']['store_dir_bytes_delta'], 0)
        ver = rows[4:7]
        self.assertEqual([v['commit'] for v in ver], [t['commit'] for t in tx])
        self.assertTrue(all(v['ok'] and v['elements'] == ELEMENTS for v in ver))
        self.assertEqual(rows[-1]['verified'], 3)
        self.assertIs(rows[-1]['ok'], True)
        for d in ('store', 'external', 'journal'):
            self.assertTrue((Path(self.store) / d).is_dir(), d)

    def test_write_zero_updates_default(self):
        rows = records(run(*self.write_args('write', None, 'jsonl')))
        self.assertEqual(kinds(rows), ['run', 'transaction', 'verified', 'summary'])
        self.assertEqual(rows[-1]['verified'], 1)

    def test_update_mode_seed_untimed(self):
        rows = records(run(*self.write_args('update', 2, 'jsonl')))
        tx = [r for r in rows if r['record'] == 'transaction']
        # Version 0 is seeded untimed and not reported, but it is verified.
        self.assertEqual([t['version'] for t in tx], [1, 2])
        self.assertEqual(len([r for r in rows if r['record'] == 'verified']), 3)
        for t in tx:
            self.assertEqual(t['mode'], 'update')
            check_envelope_timers(t['timers_s'], nulls={'read'})
        self.assertEqual(rows[-1]['verified'], 3)

    def test_update_mode_default_one_update(self):
        rows = records(run(*self.write_args('update', None, 'jsonl')))
        self.assertEqual([r['version'] for r in rows if r['record'] == 'transaction'], [1])

    def test_commit_mode_timer_nulls(self):
        rows = records(run(*self.write_args('commit', 2, 'jsonl')))
        tx = [r for r in rows if r['record'] == 'transaction']
        self.assertEqual([t['version'] for t in tx], [1, 2])
        for t in tx:
            self.assertEqual(t['mode'], 'commit')
            # Staging is untimed: only publish and free carry values.
            check_envelope_timers(t['timers_s'], nulls={'open', 'read', 'write', 'close', 'decide'})
        verified = [r for r in rows if r['record'] == 'verified']
        self.assertEqual([v['version'] for v in verified], [0, 1, 2])
        self.assertEqual(rows[-1]['verified'], 3)

    def test_text_output(self):
        p = run(*self.write_args('update', 1, 'text'))
        lines = p.stdout.splitlines()
        self.assertTrue(lines[0].startswith('version=1 commit='), lines[0])
        self.assertIn('write_ms=', lines[0])
        self.assertEqual([l.split()[0] for l in lines[1:3]], ['verified', 'verified'])
        self.assertEqual(lines[-1], 'result verified=2 ok')
        self.assertFalse(any(l.startswith('{') for l in lines))

    def test_jsonl_argv_not_leaking_query(self):
        rows = records(run(*self.write_args('write', 0, 'jsonl')))
        for a in rows[0]['metadata']['argv']:
            self.assertNotIn('?', a)

    def test_existing_directory_refused_and_untouched(self):
        for name, content in (('empty', None), ('full', 'x')):
            with self.subTest(name):
                d = Path(self.tmp.name) / name
                d.mkdir()
                if content:
                    (d / 'keep').write_text(content)
                before = sorted(x.name for x in d.iterdir())
                p = run('--mode=write', '--store=%s' % d, expect=1)
                self.assertIn('refusing to reuse existing directory', p.stderr)
                self.assertEqual(p.stdout, '')
                self.assertEqual(sorted(x.name for x in d.iterdir()), before)
                if content:
                    self.assertEqual((d / 'keep').read_text(), content)

    def test_existing_file_refused(self):
        f = Path(self.tmp.name) / 'afile'
        f.write_text('data')
        p = run('--mode=commit', '--store=%s' % f, expect=1)
        self.assertIn('write failed', p.stderr)
        self.assertEqual(f.read_text(), 'data')

    def test_second_run_on_same_store_refused(self):
        run(*self.write_args('write', 0, 'text'))
        before = sorted(str(p.relative_to(self.store)) for p in Path(self.store).rglob('*'))
        run(*self.write_args('write', 0, 'text'), expect=1)
        after = sorted(str(p.relative_to(self.store)) for p in Path(self.store).rglob('*'))
        self.assertEqual(before, after)

    def test_missing_parent_fails_without_creating(self):
        target = Path(self.tmp.name) / 'nope' / 'run'
        run('--mode=write', '--store=%s' % target, expect=1)
        self.assertFalse(target.parent.exists())


class WriteBadInput(unittest.TestCase):
    def bad(self, *args, msg):
        with tempfile.TemporaryDirectory() as tmp:
            args = [a.replace('@', tmp) for a in args]
            p = run(*args, expect=2)
            self.assertIn(msg, p.stderr)
            self.assertEqual(p.stdout, '')
            self.assertEqual(list(Path(tmp).iterdir()), [], 'store must not be created')

    def test_mode_must_be_first(self):
        # --mode=write after another option falls into the read parser and is rejected.
        with tempfile.TemporaryDirectory() as tmp:
            p = run('--store=%s/s' % tmp, '--mode=write', expect=2)
            self.assertIn('bad argument', p.stderr)
            self.assertEqual(list(Path(tmp).iterdir()), [])

    def test_bad_mode(self):
        p = run('--mode=bogus', expect=2)  # read parser: unknown option
        self.assertIn('bad argument', p.stderr)

    def test_missing_store(self):
        p = run('--mode=write', expect=2)
        self.assertIn('need --store=', p.stderr)

    def test_url_store(self):
        p = run('--mode=write', '--store=s3://bucket/x', expect=2)
        self.assertIn('need --store=', p.stderr)

    def test_unknown_argument(self):
        self.bad('--mode=write', '--store=@/s', '--bogus=1', msg='bad write argument')

    def test_non_numeric_and_negative(self):
        self.bad('--mode=write', '--store=@/s', '--elements=abc', msg='bad write argument')
        self.bad('--mode=write', '--store=@/s', '--elements=-5', msg='bad write argument')
        self.bad('--mode=write', '--store=@/s', '--elements=', msg='bad write argument')

    def test_width_bounds(self):
        for a in (['--elements=100', '--update-elements=100'], ['--update-elements=0'],
                  ['--elements=16777217', '--update-elements=1']):
            self.bad('--mode=write', '--store=@/s', *a, msg='need --store=')

    def test_zero_updates_in_update_and_commit(self):
        for m in ('update', 'commit'):
            self.bad('--mode=' + m, '--store=@/s', '--updates=0', msg='needs --updates >= 1')

    def test_series_size_limit(self):
        # 16777216 + 60 * 1000000 > 2^26; refused in the parser, so nothing large is allocated.
        for m in ('append', 'history', 'mixed'):
            self.bad('--mode=' + m, '--store=@/s', '--elements=16777216', '--updates=60',
                     '--update-elements=1000000', msg='exceeds 67108864')
        # uint32 factors must not wrap in the product
        self.bad('--mode=append', '--store=@/s', '--elements=16777216', '--updates=4294967295',
                 '--update-elements=16777215', msg='exceeds 67108864')


@unittest.skipIf(h5py is None, 'h5py and numpy are not installed')
class PairedRead(unittest.TestCase):
    ROWS, COLS = 64, 8

    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        cls.a = str(d / 'a.h5')
        cls.b = str(d / 'b.h5')
        cls.c = str(d / 'c.h5')
        data = numpy.arange(cls.ROWS * cls.COLS, dtype='<i4').reshape(cls.ROWS, cls.COLS)
        for path, arr in ((cls.a, data), (cls.b, data.copy()), (cls.c, data + 1)):
            with h5py.File(path, 'w') as f:
                f.create_dataset('/d', data=arr)
        with h5py.File(d / 'str.h5', 'w') as f:
            f.create_dataset('/s', data=numpy.array([b'ab', b'cd'], dtype='S2'))
            f.create_dataset('/scalar', data=3)
        cls.strfile = str(d / 'str.h5')

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def read_args(self, fmt='jsonl', a=None, b=None, *extra):
        return ['--dataset=/d', '--a-vfd=sec2', '--a-file=' + (a or self.a), '--a-label=left',
                '--b-vfd=sec2', '--b-file=' + (b or self.b), '--b-label=right',
                '--format=' + fmt, *extra]

    def test_jsonl_verified(self):
        rows = records(run(*self.read_args(), '--rows=4', '--blocks=3', '--stride=10', '--start=2', '--repeats=2'))
        self.assertEqual(kinds(rows), ['run', 'sample', 'sample', 'sample', 'sample', 'summary', 'summary', 'result'])
        run_rec = rows[0]
        self.assertEqual((run_rec['mode'], run_rec['dataset'], run_rec['rows'], run_rec['blocks']),
                         ('read', '/d', 4, 3))
        self.assertEqual((run_rec['start'], run_rec['stride'], run_rec['repeats']), (2, 10, 2))
        samples = [r for r in rows if r['record'] == 'sample']
        # Alternating order per repeat only changes execution order, not record order.
        self.assertEqual([s['label'] for s in samples], ['left', 'right'] * 2)
        for s in samples:
            self.assertIs(s['verified'], True)
            self.assertEqual(s['vfd'], 'sec2')
            check_envelope_timers(s['timers_s'], nulls={'write', 'close', 'decide', 'publish', 'free'})
            self.assertEqual(s['counters']['logical_bytes'], 4 * 3 * self.COLS * 4)
            for k in ['eoa_bytes', 'eof_bytes', 'store_dir_bytes', 'store_dir_bytes_delta'] + NULL_COUNTERS:
                self.assertIsNone(s['counters'][k], k)
        summ = [r for r in rows if r['record'] == 'summary']
        self.assertEqual([s['label'] for s in summ], ['left', 'right'])
        for s in summ:
            self.assertEqual(s['bytes'], 4 * 3 * self.COLS * 4)
            self.assertGreaterEqual(s['median_read_s'], 0)
        self.assertEqual((rows[-1]['errors'], rows[-1]['mismatches'], rows[-1]['status']), (0, 0, 'ok'))

    def test_text_output(self):
        p = run(*self.read_args('text'), '--rows=2', '--repeats=2')
        lines = p.stdout.splitlines()
        self.assertTrue(lines[0].startswith('dataset=/d rows=2 blocks=1'))
        self.assertEqual([l for l in lines if l.endswith(' equal')], ['repeat 0 equal', 'repeat 1 equal'])
        self.assertEqual(len([l for l in lines if l.startswith('summary ')]), 2)
        self.assertEqual(lines[-1], 'result errors=0 mismatches=0 ok')

    def test_redaction_of_secrets(self):
        args = self.read_args('jsonl', b=self.b) + ['--a-info=commit=1;secret_key=hunter2;region=r']
        # sec2 ignores --*-info, so only the serializer's redaction is exercised.
        p = run(*args, '--rows=1')
        self.assertNotIn('hunter2', p.stdout)
        rows = records(p)
        self.assertIn('secret_key=REDACTED',
                      next(a for a in rows[0]['metadata']['argv'] if a.startswith('--a-info')))
        s = [r for r in rows if r['record'] == 'sample'][0]
        self.assertEqual(s['info'], 'commit=1;secret_key=REDACTED;region=r')

    def test_url_query_redacted(self):
        # Location with a query string is not a real file, so the open fails, but the
        # error record must not be reached with secrets and argv must be scrubbed.
        p = run(*self.read_args('jsonl', b=self.b + '?sig=hunter2'), '--rows=1', expect=1)
        self.assertNotIn('hunter2', p.stdout)

    def test_mismatch(self):
        p = run(*self.read_args('jsonl', b=self.c), '--rows=2', '--repeats=2', expect=1)
        rows = records(p)
        self.assertEqual(kinds(rows), ['run', 'mismatch', 'mismatch', 'result'])
        self.assertEqual(rows[1]['first_diff_byte'], 0)
        self.assertIs(rows[1]['shape_equal'], True)
        self.assertEqual(rows[-1]['mismatches'], 2)
        self.assertEqual(rows[-1]['status'], 'FAILED')
        self.assertFalse([r for r in rows if r['record'] in ('sample', 'summary')],
                         'unverified data must not be reported or summarized')

    def test_mismatch_text(self):
        p = run(*self.read_args('text', b=self.c), '--rows=1', '--repeats=1', expect=1)
        self.assertIn('MISMATCH shape_equal=1 first_diff_byte=0', p.stdout)
        self.assertTrue(p.stdout.rstrip().endswith('FAILED'))

    def test_mismatch_in_late_block(self):
        d = Path(self.tmp.name)
        late = d / 'late.h5'
        arr = numpy.arange(self.ROWS * self.COLS, dtype='<i4').reshape(self.ROWS, self.COLS)
        arr[5, 3] += 9
        with h5py.File(late, 'w') as f:
            f.create_dataset('/d', data=arr)
        p = run(*self.read_args('jsonl', b=str(late)), '--rows=8', '--repeats=1', expect=1)
        rows = records(p)
        self.assertEqual(rows[1]['first_diff_byte'], (5 * self.COLS + 3) * 4)

    def test_shape_mismatch(self):
        small = Path(self.tmp.name) / 'small.h5'
        with h5py.File(small, 'w') as f:
            f.create_dataset('/d', data=numpy.arange(32 * self.COLS, dtype='<i4').reshape(32, self.COLS))
        p = run(*self.read_args('jsonl', b=str(small)), '--rows=2', '--repeats=1', expect=1)
        rows = records(p)
        self.assertIs(rows[1]['shape_equal'], False)

    def test_open_failure(self):
        p = run(*self.read_args('jsonl', b=str(Path(self.tmp.name) / 'missing.h5')), '--rows=1',
                '--repeats=2', expect=1)
        rows = records(p)
        self.assertEqual(kinds(rows), ['run', 'error', 'error', 'result'])
        self.assertEqual((rows[1]['a_ok'], rows[1]['b_ok']), (True, False))
        self.assertEqual((rows[-1]['errors'], rows[-1]['status']), (2, 'FAILED'))
        self.assertIn('ERROR right', p.stderr)

    def test_open_failure_text(self):
        p = run(*self.read_args('text', a=str(Path(self.tmp.name) / 'missing.h5')), '--rows=1',
                '--repeats=1', expect=1)
        self.assertIn('repeat 0 left FAILED', p.stdout)

    def test_missing_dataset(self):
        args = self.read_args('jsonl') + ['--dataset=/nope']
        p = run(*args, '--rows=1', expect=1)
        self.assertIn('H5Dopen2 failed', p.stderr)
        self.assertEqual(rows_status(p), 'FAILED')

    def test_selection_out_of_range(self):
        p = run(*self.read_args('jsonl'), '--rows=%d' % (self.ROWS + 1), expect=1)
        self.assertIn('selection exceeds dim 0 extent %d' % self.ROWS, p.stderr)
        p = run(*self.read_args('jsonl'), '--rows=4', '--blocks=3', '--stride=31', expect=1)
        self.assertIn('selection exceeds dim 0 extent', p.stderr)

    def test_max_bytes(self):
        p = run(*self.read_args('jsonl'), '--rows=4', '--max-bytes=100', expect=1)
        self.assertIn('exceeds --max-bytes', p.stderr)
        run(*self.read_args('jsonl'), '--rows=4', '--max-bytes=%d' % (4 * self.COLS * 4))

    def test_unsupported_dataset_types(self):
        p = run('--dataset=/s', '--a-vfd=sec2', '--a-file=' + self.strfile, '--b-vfd=sec2',
                '--b-file=' + self.strfile, '--format=jsonl', expect=1)
        self.assertIn('not an integer or float', p.stderr)
        p = run('--dataset=/scalar', '--a-vfd=sec2', '--a-file=' + self.strfile, '--b-vfd=sec2',
                '--b-file=' + self.strfile, expect=1)
        self.assertIn('scalar or empty', p.stderr)

    def test_read_does_not_modify_inputs(self):
        before = [Path(f).read_bytes() for f in (self.a, self.b)]
        run(*self.read_args('jsonl'), '--rows=8')
        self.assertEqual(before, [Path(f).read_bytes() for f in (self.a, self.b)])


def rows_status(p):
    return records(p)[-1]['status']


class ReadBadInput(unittest.TestCase):
    BASE = ['--dataset=/d', '--a-vfd=sec2', '--a-file=x', '--b-vfd=sec2', '--b-file=y']

    def test_usage_errors(self):
        cases = [
            [],
            self.BASE[1:],                                   # no dataset
            self.BASE + ['--rows=0'],
            self.BASE + ['--blocks=0'],
            self.BASE + ['--repeats=0'],
            ['--dataset=/d', '--a-vfd=sec2', '--a-file=x'],  # no source b
            ['--dataset=/d', '--a-vfd=nfs', '--a-file=x', '--b-vfd=sec2', '--b-file=y'],
            ['--dataset=/d', '--a-vfd=sec2', '--b-vfd=sec2', '--b-file=y'],
            ['--dataset=/d', '--a-vfd=objstore', '--a-file=x', '--b-vfd=sec2', '--b-file=y'],  # no info
        ]
        for args in cases:
            with self.subTest(args=args):
                p = run(*args, expect=2)
                self.assertIn('usage:', p.stderr)
                self.assertEqual(p.stdout, '')

    def test_bad_arguments(self):
        for bad in ('--rows=abc', '--rows=-1', '--rows=', '--rows=1x', '--format=xml', '--wat=1',
                    '--repeats=99999999999999999999999'):
            with self.subTest(bad=bad):
                p = run(*self.BASE, bad, expect=2)
                self.assertIn('bad argument: ' + bad, p.stderr)
                self.assertEqual(p.stdout, '')


class SeriesModes(unittest.TestCase):
    """append, history and mixed: one growing chunked dataset, snapshot v holds E + v * W elements."""
    E, W = 64, 8

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.store = str(Path(self.tmp.name) / 'run')

    def args(self, mode, updates, fmt='jsonl', e=None, w=None):
        return ['--mode=' + mode, '--store=' + self.store, '--elements=%d' % (e or self.E),
                '--update-elements=%d' % (w or self.W), '--updates=%d' % updates, '--format=' + fmt]

    def size(self, v):
        return self.E + v * self.W

    def check_rows(self, mode, updates, order):
        """order: expected (record, version) sequence between run and summary."""
        rows = records(run(*self.args(mode, updates)))
        self.assertEqual(rows[0]['record'], 'run')
        self.assertEqual(rows[-1]['record'], 'summary')
        self.assertEqual([(r['record'], r['version']) for r in rows[1:-1]], order)
        self.assertEqual((rows[-1]['verified'], rows[-1]['ok']), (updates + 1, True))
        self.assertIn('--mode=' + mode, rows[0]['metadata']['argv'])
        return rows[1:-1]

    def check_pinned(self, body, updates):
        # Every record of one version carries the same commit; commits are distinct per version.
        by_version = {}
        for r in body:
            by_version.setdefault(r['version'], set()).add(r['commit'])
        self.assertEqual(sorted(by_version), list(range(updates + 1)))
        self.assertTrue(all(len(c) == 1 for c in by_version.values()), by_version)
        self.assertEqual(len({next(iter(c)) for c in by_version.values()}), updates + 1)

    def check_verified(self, body):
        for r in body:
            if r['record'] == 'verified':
                self.assertEqual((r['elements'], r['ok']), (self.size(r['version']), True))

    def test_append_jsonl(self):
        n = 3
        body = self.check_rows('append', n, [('transaction', v) for v in range(1, n + 1)] +
                               [('verified', v) for v in range(n + 1)])
        tx = body[:n]
        for t in tx:
            v = t['version']
            self.assertEqual(t['mode'], 'append')
            # Only the new tail is written; the extent grows by W per snapshot.
            self.assertEqual((t['start'], t['elements']), (self.size(v - 1), self.W))
            check_envelope_timers(t['timers_s'], nulls={'read'})
            c = t['counters']
            self.assertEqual(c['logical_bytes'], self.W * 4)
            for k in ['eoa_bytes', 'eof_bytes', 'store_dir_bytes']:
                self.assertGreater(c[k], 0)
            self.assertIsInstance(c['store_dir_bytes_delta'], int)
            for k in NULL_COUNTERS:
                self.assertIsNone(c[k], k)
        self.check_verified(body)
        verified = body[n:]
        # Pinned IDs: verified reads the commit that was published for that version.
        self.assertEqual([v['commit'] for v in verified[1:]], [t['commit'] for t in tx])
        self.assertEqual(len({v['commit'] for v in verified}), n + 1)

    def test_history_jsonl(self):
        n = 3
        body = self.check_rows('history', n, [(k, v) for v in range(n + 1) for k in ('transaction', 'verified')])
        self.check_pinned(body, n)
        self.check_verified(body)
        for t in (r for r in body if r['record'] == 'transaction'):
            v = t['version']
            self.assertEqual(t['mode'], 'history')
            # Whole-snapshot explicit read: start 0, full extent of that snapshot.
            self.assertEqual((t['start'], t['elements']), (0, self.size(v)))
            # Publishing is untimed here: only the read timer carries a value.
            check_envelope_timers(t['timers_s'], nulls=set(TIMER_KEYS) - {'read'})
            c = t['counters']
            self.assertEqual(c['logical_bytes'], self.size(v) * 4)
            for k, val in c.items():
                if k != 'logical_bytes':
                    self.assertIsNone(val, k)

    def test_mixed_jsonl_order(self):
        n = 3
        order = []
        for v in range(1, n + 1):
            order += [('transaction', v), ('transaction', v - 1)]   # publish v, then read v-1
        order += [('verified', v) for v in range(n + 1)]
        body = self.check_rows('mixed', n, order)
        self.check_pinned(body, n)
        self.check_verified(body)
        tx = [r for r in body if r['record'] == 'transaction']
        pubs, reads = tx[0::2], tx[1::2]
        commit = {}
        for p in pubs:
            commit[p['version']] = p['commit']
            self.assertEqual((p['mode'], p['start'], p['elements']),
                             ('mixed', self.size(p['version'] - 1), self.W))
            check_envelope_timers(p['timers_s'], nulls={'read'})
            self.assertGreater(p['counters']['eof_bytes'], 0)
        for r in reads:
            v = r['version']
            self.assertEqual((r['mode'], r['start'], r['elements']), ('mixed', 0, self.size(v)))
            check_envelope_timers(r['timers_s'], nulls=set(TIMER_KEYS) - {'read'})
            self.assertEqual(r['counters']['logical_bytes'], self.size(v) * 4)
            self.assertIsNone(r['counters']['eof_bytes'])
            # The read of snapshot v is pinned to the commit published as v, not to the newest one.
            if v:
                self.assertEqual(r['commit'], commit[v])
            self.assertNotEqual(r['commit'], pubs[-1]['commit'] if v < n else '')

    def test_small_write_and_explicit_read(self):
        # Smallest legal shape: width 1 (chunk of one element) on 2 elements, one update.
        for mode in ('append', 'history', 'mixed'):
            with self.subTest(mode):
                self.store = str(Path(self.tmp.name) / ('s_' + mode))
                rows = records(run(*self.args(mode, 1, e=2, w=1)))
                self.assertIs(rows[-1]['ok'], True)
                ver = [r for r in rows if r['record'] == 'verified']
                self.assertEqual([(v['version'], v['elements']) for v in ver], [(0, 2), (1, 3)])
                if mode != 'append':
                    reads = [r for r in rows if r['record'] == 'transaction' and r['timers_s']['read'] is not None]
                    self.assertTrue(reads)
                    for r in reads:
                        self.assertEqual((r['start'], r['elements']), (0, 2 + r['version']))

    def test_default_updates_is_one(self):
        for mode in ('append', 'history', 'mixed'):
            with self.subTest(mode):
                self.store = str(Path(self.tmp.name) / ('d_' + mode))
                rows = records(run('--mode=' + mode, '--store=' + self.store, '--elements=32',
                                   '--update-elements=4', '--format=jsonl'))
                self.assertEqual(rows[-1]['verified'], 2)

    def test_text_output(self):
        for mode in ('append', 'history', 'mixed'):
            with self.subTest(mode):
                self.store = str(Path(self.tmp.name) / ('t_' + mode))
                p = run(*self.args(mode, 2, 'text'))
                lines = p.stdout.splitlines()
                self.assertFalse(any(l.startswith('{') for l in lines))
                self.assertEqual(lines[-1], 'result verified=3 ok')
                ver = [l for l in lines if l.startswith('verified ')]
                self.assertEqual([l.split()[1] for l in ver], ['version=%d' % v for v in range(3)])
                for v, l in enumerate(ver):
                    self.assertTrue(l.endswith(' elements=%d' % self.size(v)), l)
                writes = [l for l in lines if l.startswith('version=')]
                reads = [l for l in lines if l.startswith('read version=')]
                if mode == 'append':
                    self.assertEqual((len(writes), len(reads)), (2, 0))
                    self.assertIn('start=%d bytes=%d' % (self.size(0), self.W * 4), writes[0])
                    self.assertIn('publication_ms=', writes[0])
                elif mode == 'history':
                    self.assertEqual((len(writes), len(reads)), (0, 3))
                    self.assertIn('bytes=%d' % (self.size(0) * 4), reads[0])
                else:
                    self.assertEqual((len(writes), len(reads)), (2, 2))
                    self.assertEqual([l.split()[1] for l in reads], ['version=0', 'version=1'])
                for l in reads:
                    self.assertIn('read_ms=', l)

    def test_bad_width_and_updates(self):
        for mode in ('append', 'history', 'mixed'):
            with self.subTest(mode):
                s = str(Path(self.tmp.name) / ('b_' + mode))
                p = run('--mode=' + mode, '--store=' + s, '--updates=0', expect=2)
                self.assertIn('needs --updates >= 1', p.stderr)
                p = run('--mode=' + mode, '--store=' + s, '--elements=8', '--update-elements=8', expect=2)
                self.assertIn('need --store=', p.stderr)
                self.assertFalse(Path(s).exists())

    def test_narrow_overflow_arguments(self):
        # Values past the 32-bit option type are rejected, not wrapped to a small valid number.
        for bad in ('--updates=4294967296', '--elements=4294967297', '--update-elements=4294967297',
                    '--updates=99999999999999999999'):
            with self.subTest(bad):
                s = str(Path(self.tmp.name) / 'o')
                p = run('--mode=append', '--store=' + s, bad, expect=2)
                self.assertIn('bad write argument: ' + bad, p.stderr)
                self.assertFalse(Path(s).exists())


class Redaction(unittest.TestCase):
    def test_url_userinfo_in_argv_and_info(self):
        at = chr(64)  # built at run time so no credential-looking URL literal sits in the source
        with tempfile.TemporaryDirectory() as tmp:
            args = ['--dataset=/d', '--a-vfd=sec2',
                    '--a-file=https://alice:hunter2' + at + 'host.example/a.h5?sig=qq#frag',
                    '--b-vfd=sec2', '--b-file=' + str(Path(tmp) / 'missing.h5'), '--rows=1', '--format=jsonl',
                    '--a-info=endpoint=https://bob:pw9' + at + 'h2.example/p?X-Amz-Signature=zz;region=r']
            p = run(*args, expect=1)
            for secret in ('hunter2', 'alice', 'pw9', 'bob', 'qq', 'frag', 'zz'):
                self.assertNotIn(secret, p.stdout)
            argv = records(p)[0]['metadata']['argv']
            self.assertIn('--a-file=https://host.example/a.h5', argv)
            self.assertIn('--a-info=endpoint=https://h2.example/p;region=r', argv)


@unittest.skipIf(h5py is None, 'h5py and numpy are not installed')
class ReadOverflow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.f = str(Path(cls.tmp.name) / 'a.h5')
        with h5py.File(cls.f, 'w') as f:
            f.create_dataset('/d', data=numpy.arange(64 * 8, dtype='<i4').reshape(64, 8))

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def test_64_bit_selection_overflow_reported_not_wrapped(self):
        base = ['--dataset=/d', '--a-vfd=sec2', '--a-file=' + self.f, '--b-vfd=sec2', '--b-file=' + self.f,
                '--format=jsonl']
        big = str(2 ** 64 - 1)
        for extra in (['--start=' + big, '--rows=2'],            # start + rows wraps
                      ['--blocks=4294967295', '--stride=' + str(2 ** 63), '--rows=1'],  # (blocks - 1) * stride wraps
                      ['--blocks=4', '--stride=' + str(2 ** 63), '--rows=1']):
            with self.subTest(extra):
                p = run(*base, *extra, expect=1)
                self.assertIn('selection exceeds dim 0 extent 64', p.stderr)
                self.assertEqual(rows_status(p), 'FAILED')


def main():
    global OBJPERF
    if len(sys.argv) < 2:
        sys.exit('usage: test_objperf.py /path/to/objperf [unittest args]')
    OBJPERF = os.path.abspath(sys.argv[1])
    global VALIDATOR
    schema_path = os.environ.get('OBJPERF_SCHEMA') or str(
        Path(__file__).resolve().parents[2] / 'docs' / 'objperf.schema.json')
    if jsonschema is not None and os.path.isfile(schema_path):
        schema = json.loads(Path(schema_path).read_text())
        cls = jsonschema.validators.validator_for(schema)
        cls.check_schema(schema)
        VALIDATOR = cls(schema)
    if not os.access(OBJPERF, os.X_OK):
        sys.exit('not executable: ' + OBJPERF)
    unittest.main(argv=[sys.argv[0], *sys.argv[2:]], verbosity=1)


if __name__ == '__main__':
    main()
