#!/usr/bin/env python3
"""Offline sweep of the scoped HDF5 plugin over an anonymous HTTP loopback store.

Every run is a fresh HDF5 tool process (h5ls -r, h5stat, h5dump -pBH, first100 as in
objstore/tools/benchmark_s3.py) against a fresh 127.0.0.1 server that serves an existing local
snapshot, with TCP_NODELAY on and no AWS. For each run the script:

  * compares the normalized output with the local source file or the saved ROS3 output,
  * validates the first100 selections (one populated DATA block per -d selection),
  * counts HTTP metadata GETs, pack HEADs, ranged pack GETs and response body bytes in the server,
  * parses the one SCOPED_STATS line per HDF5 close and checks it against the server counts,
  * appends one JSON line to results.jsonl, outside the repository.

See SWEEP.md. No network beyond 127.0.0.1 is ever opened.
"""
import argparse
import hashlib
import importlib.util
import json
import os
import re
import socket
import socketserver
import statistics
import subprocess as sp
import sys
import threading
import time
from pathlib import Path

sys.dont_write_bytecode = True  # never create __pycache__ in the repository

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
WORKSPACE = next((p for p in REPO.parents if p.name == 'worktrees'), REPO).parent
BUILD = WORKSPACE / 'build/objstore/release' / REPO.name
SNAPSHOTS = BUILD / 'atl-120655'
BENCH = HERE.parents[1] / 'tools/benchmark_s3.py'

LAYOUTS = {  # layout -> (benchmark_s3 pair key, saved ROS3 directory, local source file)
    'original': ('ATL03', 'ATL03-0', Path.home() / 'ATL03_20190928165055_00270510_004_01.h5'),
    'paged': ('page8mib', 'page8mib-0', Path.home() / 'PAGE8MiB_ATL03_20190928165055_00270510_004_01.h5'),
}
STEPS = ('h5ls', 'h5stat', 'h5dump', 'first100')
DEFAULT_WINDOWS = (0, 16, 64, 256, 1024, 4096)
BUCKET, REGION = 'sweep', 'us-east-1'
COUNTERS = ('metadata_gets', 'pack_heads', 'range_gets', 'metadata_bytes', 'payload_bytes')
DEFAULT_META_KIB = 256
FEEDBACK = ('spec_pages', 'spec_hits', 'spec_evictions', 'spec_fallbacks',
            'window_grows', 'window_shrinks', 'window_resets')
STAT_COUNTERS = (*COUNTERS, 'useful_bytes', 'page_misses', 'page_hits', *FEEDBACK)
STAT_KEYS = (*STAT_COUNTERS, 'window_kib', 'cache_mib', 'meta_kib', 'meta_cache_bytes',
             'adaptive', 'peak_window_kib', 'final_window_kib')
# The old knob HDF5_SCOPED_STATS contains SCOPED_STATS, so only the new names prove a rebuild.
MARKERS = (b'SCOPED_ADAPTIVE', b'SCOPED_WINDOW_KIB', b'SCOPED_CACHE_MIB', b'SCOPED_META_KIB',
           b'useful_bytes', b'payload_bytes', b'metadata_gets')
OBJECT_RE = re.compile(r'(nodes|packs)/[0-9a-f]{64}')
RANGE_RE = re.compile(r'bytes=(\d+)-(\d+)')
PROXY_VARS = {'http_proxy', 'https_proxy', 'all_proxy', 'no_proxy'}


def load_bench():
    spec = importlib.util.spec_from_file_location('benchmark_s3', BENCH)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


# ---------------------------------------------------------------------------------------------
# Loopback server with independent request accounting
# ---------------------------------------------------------------------------------------------

class Handler(socketserver.StreamRequestHandler):
    disable_nagle_algorithm = True  # TCP_NODELAY on every accepted socket
    rbufsize = -1
    wbufsize = 0

    def handle(self):
        try:
            while self.serve_one():
                pass
        except (ConnectionError, TimeoutError, OSError):
            pass

    def serve_one(self):
        line = self.rfile.readline(65537)
        if not line:
            return False
        parts = line.decode('latin-1').split()
        if len(parts) != 3:
            return False
        method, target, version = parts
        headers = {}
        while True:
            raw = self.rfile.readline(65537)
            if raw in (b'\r\n', b'\n', b''):
                break
            name, _, value = raw.decode('latin-1').partition(':')
            headers[name.strip().lower()] = value.strip()
        if headers.get('content-length', '0') not in ('', '0') or 'transfer-encoding' in headers:
            self.server.record('unexpected:request body')
            return False
        keep = version == 'HTTP/1.1' and headers.get('connection', '').lower() != 'close'
        self.server.begin()
        try:
            self.respond(method, target, headers.get('range'), keep)
        finally:
            self.server.end()
        return keep

    def respond(self, method, target, interval, keep):
        srv = self.server
        path = target.split('?', 1)[0]
        area = 'other'
        status, reason, extra, body, filename = 404, 'Not Found', [], b'', None
        if method in ('GET', 'HEAD') and path.startswith(srv.prefix) and OBJECT_RE.fullmatch(path[len(srv.prefix):]):
            relative = path[len(srv.prefix):]
            area = relative.split('/', 1)[0]
            candidate = srv.directory / relative
            if candidate.is_file():
                filename = candidate
        elif method not in ('GET', 'HEAD'):
            status, reason = 405, 'Method Not Allowed'
        if filename is not None:
            size = filename.stat().st_size
            start, end, status, reason = 0, size - 1, 200, 'OK'
            if interval:
                m = RANGE_RE.fullmatch(interval)
                if m and int(m[1]) <= int(m[2]) < size:
                    start, end, status, reason = int(m[1]), int(m[2]), 206, 'Partial Content'
                    extra.append(('Content-Range', f'bytes {start}-{end}/{size}'))
                else:
                    status, reason = 416, 'Range Not Satisfiable'
            if status < 300:
                extra.insert(0, ('Content-Length', str(end - start + 1)))
                if method == 'GET':
                    with filename.open('rb') as f:
                        f.seek(start)
                        body = f.read(end - start + 1)
                    if len(body) != end - start + 1:
                        status, reason, extra, body = 500, 'Short Read', [], b''
            if status >= 300:
                extra = []
        if not any(k == 'Content-Length' for k, _ in extra):
            extra.insert(0, ('Content-Length', '0'))
        head = f'HTTP/1.1 {status} {reason}\r\n' + ''.join(f'{k}: {v}\r\n' for k, v in extra) \
            + ('' if keep else 'Connection: close\r\n') + '\r\n'
        self.wfile.write(head.encode('latin-1') + body)  # one send: header and body together
        ranged = bool(interval)
        if status in (200, 206) and area == 'nodes' and method == 'GET' and not ranged:
            srv.record('metadata_gets', body=len(body), field='metadata_bytes')
        elif status == 200 and area == 'packs' and method == 'HEAD':
            srv.record('pack_heads')
        elif status == 206 and area == 'packs' and method == 'GET':
            srv.record('range_gets', body=len(body), field='payload_bytes')
        else:
            srv.record('unexpected:%s %s %s %d' % (method, area, 'range' if ranged else 'full', status))


class Store(socketserver.ThreadingTCPServer):
    allow_reuse_address = True
    daemon_threads = True
    request_queue_size = 256

    def __init__(self, directory, prefix):
        self.directory, self.prefix = Path(directory), prefix
        self.lock = threading.Condition()
        self.inflight = 0
        self.counts = {}
        super().__init__(('127.0.0.1', 0), Handler)  # loopback only, fixed

    def server_bind(self):
        self.socket.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        super().server_bind()

    def begin(self):
        with self.lock:
            self.inflight += 1

    def end(self):
        with self.lock:
            self.inflight -= 1
            self.lock.notify_all()

    def record(self, key, body=0, field=None):
        with self.lock:
            self.counts[key] = self.counts.get(key, 0) + 1
            if field:
                self.counts[field] = self.counts.get(field, 0) + body

    def wait_idle(self, timeout):
        with self.lock:
            return self.lock.wait_for(lambda: self.inflight == 0, timeout)

    def snapshot(self):
        with self.lock:
            counts = dict(self.counts)
        out = {k: counts.pop(k, 0) for k in COUNTERS}
        out['unexpected'] = {k[11:]: v for k, v in counts.items() if k.startswith('unexpected:')}
        return out

    def __enter__(self):
        self.thread = threading.Thread(target=self.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True)
        self.thread.start()
        return self

    def __exit__(self, *exc):
        self.shutdown()
        self.server_close()
        self.thread.join()


# ---------------------------------------------------------------------------------------------
# Process execution and checks
# ---------------------------------------------------------------------------------------------

def clean_env(**extra):
    env = {k: v for k, v in os.environ.items()
           if not k.startswith(('AWS_', 'HDF5_', 'SCOPED_')) and k.lower() not in PROXY_VARS}
    env.update(AWS_EC2_METADATA_DISABLED='true', AWS_CONFIG_FILE='/dev/null',
               AWS_SHARED_CREDENTIALS_FILE='/dev/null', NO_PROXY='127.0.0.1,localhost')
    env.update(extra)
    return env


def scoped_env(plugin, port, window, cache, meta_kib, adaptive=False):
    return clean_env(HDF5_DRIVER='scoped', HDF5_PLUGIN_PATH=str(plugin),
                     HDF5_DRIVER_CONFIG=f'loopback-port={port}', SCOPED_STATS='1', SCOPED_ADAPTIVE=str(int(adaptive)),
                     SCOPED_WINDOW_KIB=str(window), SCOPED_CACHE_MIB=str(cache), SCOPED_META_KIB=str(meta_kib))


def run_process(cmd, env, stdout, timeout):
    stderr = stdout.with_suffix('.err')
    with stdout.open('wb') as o, stderr.open('wb') as e:
        start = time.monotonic()
        try:
            rc = sp.run(cmd, env=env, stdin=sp.DEVNULL, stdout=o, stderr=e, timeout=timeout).returncode
        except sp.TimeoutExpired:
            rc = 'timeout'
        seconds = time.monotonic() - start
    return rc, seconds


def missing_plugin_error(rc, stdout, stderr):
    # A signal (negative return code) is not a successful negative control.
    return (isinstance(rc, int) and rc > 0 and not stdout and 'unable to load VFD plugin' in stderr
            and "can't find plugin" in stderr)


def split_stats(text):
    """Return (stats dicts, malformed lines, remaining stderr) from the SCOPED_STATS lines."""
    stats, bad, rest = [], [], []
    for line in text.splitlines():
        if not line.startswith('SCOPED_STATS '):
            rest.append(line)
            continue
        try:
            record = json.loads(line[len('SCOPED_STATS '):])
            ok = isinstance(record, dict) and all(type(record.get(k)) is int and record[k] >= 0 for k in STAT_KEYS)
        except json.JSONDecodeError:
            ok = False
        if ok:
            stats.append(record)
        else:
            bad.append(line[:200])
    return stats, bad, '\n'.join(rest)


def tool_command(bindir, step, target, selection):
    if step == 'first100':
        return [str(bindir / 'h5dump'), '-A', '0', '--enable-error-stack=2', *selection, target]
    flags = {'h5ls': ['-r'], 'h5stat': [], 'h5dump': ['-pBH']}[step]
    return [str(bindir / step), *flags, target]


class Reference:
    """Normalized expected output per layout and step: saved ROS3 output or the local source file."""

    def __init__(self, args, bench, out, dry_run=False):
        self.args, self.bench, self.out, self.dry = args, bench, out, dry_run
        self.cache, self.select_cache = {}, {}

    def saved_path(self, layout, step):
        return self.args.saved / LAYOUTS[layout][1] / (step + '-ros3')

    def saved(self, layout, step):
        p = self.saved_path(layout, step)
        err = p.with_suffix('.err')
        if not p.is_file() or not p.stat().st_size or (err.is_file() and err.stat().st_size):
            return None  # a missing stderr file means no recorded stderr
        name = self.bench.PAIRS[LAYOUTS[layout][0]][0]
        return self.bench.normalize(p.read_bytes(), self.bench.BUCKET + name + '.h5')

    def local(self, layout, step):
        source = self.args.source[layout]
        cache = self.out / 'reference' / layout / step
        if self.dry:
            return None
        cache.parent.mkdir(parents=True, exist_ok=True)
        selection = self.selection(layout)[0] if step == 'first100' else []
        cmd = tool_command(self.args.bindir, step, str(source), selection)
        rc, _ = run_process(cmd, clean_env(HDF5_USE_FILE_LOCKING='FALSE'), cache, self.args.timeout)
        if rc != 0 or not cache.stat().st_size:
            raise RuntimeError('local reference %s %s failed: %s' % (layout, step, rc))
        return self.bench.normalize(cache.read_bytes(), str(source))

    def get(self, layout, step):
        key = (layout, step)
        if key not in self.cache:
            data, source = None, None
            if self.args.reference in ('auto', 'saved'):
                data = self.saved(layout, step)
                source = 'saved-ros3' if data is not None else None
            if data is None and self.args.reference in ('auto', 'local'):
                data = self.local(layout, step)
                source = 'local' if data is not None else None
            self.cache[key] = (data, source)
        return self.cache[key]

    def selection(self, layout):
        """first100 arguments and the number of populated datasets, from the reference listing."""
        if layout not in self.select_cache:
            listing = self.get(layout, 'h5ls')[0]
            if listing is None:
                return None
            datasets = self.bench.parse_h5ls(listing.decode(errors='replace'))
            args, count = self.bench.first_args(datasets)
            populated = sum(1 for _, dims in datasets if dims is not None and (not dims or all(dims)))
            if not args or count != populated:
                raise RuntimeError('%s: selections cover %d of %d populated datasets' % (layout, count, populated))
            self.select_cache[layout] = (args, count)
        return self.select_cache[layout]


def one_run(args, bench, ref, layout, step, window, rep, run_dir, roots):
    settings = dict(adaptive=int(args.adaptive), window_kib=window, cache_mib=args.cache_mib, meta_kib=args.meta_kib)
    key = dict(layout=layout, step=step, rep=rep, **settings)
    expected, source = ref.get(layout, step)
    selection, expected_blocks = [], 0
    if step == 'first100':
        selection, expected_blocks = ref.selection(layout)
        expected_blocks = selection.count('-d')
    problems = []
    run_dir.mkdir(parents=True, exist_ok=True)
    prefix = '/%s/%s/lineage/' % (BUCKET, layout)
    with Store(args.snapshots / layout / 'lineage', prefix) as server:
        target = 'scoped://%s/%s/%s/lineage/%s' % (BUCKET, REGION, layout, roots[layout])
        cmd = tool_command(args.bindir, step, target, selection)
        env = scoped_env(args.plugin, server.server_address[1], window, args.cache_mib, args.meta_kib, args.adaptive)
        stdout = run_dir / (step + '.out')
        rc, seconds = run_process(cmd, env, stdout, args.timeout)
        time.sleep(0.05)  # a handler that just read a request line may not have called begin() yet
        idle = server.wait_idle(10)
        http = server.snapshot()
    raw = stdout.read_bytes()
    err_text = stdout.with_suffix('.err').read_text(errors='replace')
    stats, bad, rest = split_stats(err_text)
    data = bench.normalize(raw, target)
    row = dict(kind='run', **key, rc=rc, seconds=round(seconds, 6), reference=source, bytes=len(data),
               sha256=hashlib.sha256(data).hexdigest(), http=http,
               time=time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime()))
    if rc != 0:
        problems.append('exit status %s' % rc)
    if not data:
        problems.append('empty output')
    if re.search(r'HDF5-DIAG', rest):
        problems.append('HDF5 diagnostic on stderr')
    if step == 'first100':
        problem = bench.first_error(raw, rest, expected_blocks)
        if problem:
            problems.append(problem)
        row['selections'] = expected_blocks
        row['datasets'] = ref.selection(layout)[1]
    equal = expected is not None and data == expected
    row['equal'] = equal
    if expected is None:
        problems.append('no reference output')
    elif not equal:
        problems.append('output differs from %s: %s' % (source, bench.first_difference(expected, data)))
    if bad:
        problems.append('malformed SCOPED_STATS line: %s' % bad[0])
    vfd = {k: sum(s[k] for s in stats) for k in STAT_COUNTERS}
    row['vfd'] = dict(vfd, lines=len(stats), peak_window_kib=max((s['peak_window_kib'] for s in stats), default=0),
                      final_window_kib=stats[-1]['final_window_kib'] if stats else 0)
    for s in stats:
        if s['spec_hits'] + s['spec_evictions'] > s['spec_pages'] or s['spec_hits'] > s['page_hits']:
            problems.append('inconsistent speculative page accounting')
        if s['payload_bytes'] != 4096 * (s['page_misses'] + s['spec_pages']):
            problems.append('payload does not match demand misses plus speculative pages')
        if args.adaptive:
            if not (8 <= s['final_window_kib'] <= s['peak_window_kib'] <= 256 and s['peak_window_kib'] >= 16):
                problems.append('adaptive window out of bounds')
        elif s['final_window_kib'] != window or s['peak_window_kib'] != window:
            problems.append('fixed window changed')
    if not stats:
        problems.append('no SCOPED_STATS line' + (' (timeout)' if rc == 'timeout' else ''))
    for k, requested in dict(settings, meta_cache_bytes=args.meta_kib * 1024).items():
        if any(s[k] != requested for s in stats):
            problems.append('SCOPED_STATS %s differs from the request' % k)
    mismatch = {k: [http[k], vfd[k]] for k in COUNTERS if stats and http[k] != vfd[k]}
    row['agree'] = bool(stats) and not mismatch
    if mismatch:
        problems.append('HTTP and VFD counters differ (http, vfd): %s' % json.dumps(mismatch, sort_keys=True))
    if http['pack_heads']:
        problems.append('unexpected pack HEAD requests: %d' % http['pack_heads'])
    if http['unexpected']:
        problems.append('unexpected HTTP exchanges: %s' % json.dumps(http['unexpected'], sort_keys=True))
    if not idle:
        problems.append('server still busy after the process exited')
    if vfd['useful_bytes']:
        row['payload_per_useful'] = round(http['payload_bytes'] / vfd['useful_bytes'], 6)
    row['status'] = 'failed' if problems else 'ok'
    row['problems'] = problems
    if problems and rest:
        row['stderr'] = rest[:400]
    if not problems and args.discard_ok:
        for p in (stdout, stdout.with_suffix('.err')):
            p.unlink()
    return row


# ---------------------------------------------------------------------------------------------
# Reporting
# ---------------------------------------------------------------------------------------------

def aggregate(rows):
    groups = {}
    for r in rows:
        if r.get('kind') == 'run' and r.get('status') == 'ok':
            # Earlier sweeps always used the reader's 256 KiB mapping cache.
            key = (r['layout'], r['step'], r['window_kib'], r['cache_mib'],
                   r.get('meta_kib', DEFAULT_META_KIB), r.get('adaptive', 0))
            groups.setdefault(key, []).append(r)
    order = {s: i for i, s in enumerate(STEPS)}
    out = []
    for k, g in sorted(groups.items(), key=lambda kv: (kv[0][0], order[kv[0][1]], *kv[0][2:])):
        med = lambda f: statistics.median(f(r) for r in g)
        out.append(dict(layout=k[0], step=k[1], window_kib=k[2], cache_mib=k[3], meta_kib=k[4], adaptive=k[5], n=len(g),
                        seconds=med(lambda r: r['seconds']), metadata_gets=med(lambda r: r['http']['metadata_gets']),
                        pack_heads=med(lambda r: r['http']['pack_heads']), range_gets=med(lambda r: r['http']['range_gets']),
                        metadata_bytes=med(lambda r: r['http']['metadata_bytes']),
                        payload_bytes=med(lambda r: r['http']['payload_bytes']),
                        useful_bytes=med(lambda r: r['vfd']['useful_bytes']),
                        page_misses=med(lambda r: r['vfd']['page_misses']), page_hits=med(lambda r: r['vfd']['page_hits'])))
        for name in (*FEEDBACK, 'peak_window_kib', 'final_window_kib'):
            if all(name in r['vfd'] for r in g):
                out[-1][name] = med(lambda r: r['vfd'][name])
    return out


def print_table(rows):
    agg = aggregate(rows)
    print('%-8s %-8s %6s %6s %7s %3s %9s %7s %6s %8s %10s %10s %10s %9s %9s' % (
        'layout', 'step', 'window', 'payMiB', 'metaKiB', 'n', 'seconds', 'metaGET', 'HEAD', 'rangeGET', 'meta_B', 'payload_B',
        'useful_B', 'misses', 'hits'))
    for a in agg:
        print('%-8s %-8s %6s %6d %7d %3d %9.3f %7d %6d %8d %10d %10d %10d %9d %9d' % (
            a['layout'], a['step'], 'auto' if a['adaptive'] else a['window_kib'], a['cache_mib'], a['meta_kib'],
            a['n'], a['seconds'], a['metadata_gets'],
            a['pack_heads'], a['range_gets'], a['metadata_bytes'], a['payload_bytes'], a['useful_bytes'],
            a['page_misses'], a['page_hits']), flush=True)
    return agg


def read_rows(path):
    rows = []
    for line in path.read_text().splitlines():
        try:
            rows.append(json.loads(line))
        except json.JSONDecodeError:
            pass  # a torn final line from an interrupted run
    return rows


def append_row(path, row):
    with path.open('a') as f:
        f.write(json.dumps(row, sort_keys=True) + '\n')
        f.flush()
        os.fsync(f.fileno())


# ---------------------------------------------------------------------------------------------
# Command line
# ---------------------------------------------------------------------------------------------

def csv(text, allowed=None, convert=str):
    values = []
    for part in text.split(','):
        value = convert(part.strip())
        if allowed is not None and value not in allowed:
            raise argparse.ArgumentTypeError('%r is not one of %s' % (part, ','.join(map(str, allowed))))
        if value not in values:
            values.append(value)
    return values


def window_list(text):
    values = csv(text, convert=int)
    for w in values:
        if w != 0 and (not 4 <= w <= 4096 or w & (w - 1)):
            raise argparse.ArgumentTypeError(
                'window %d KiB: must be 0 (demand) or a power of two from 4 to 4096 (4, 8, 16, ... 4096)' % w)
    return values


def cache_mib(text):
    value = int(text)
    if not 4 <= value <= 128:
        raise argparse.ArgumentTypeError('cache MiB must be 4..128')
    return value


def meta_kib(text):
    value = int(text)
    if not 0 <= value <= 65536:
        raise argparse.ArgumentTypeError('mapping cache KiB must be 0..65536')
    return value


def positive(text):
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError('must be positive')
    return value


def source_spec(text):
    layout, eq, path = text.partition('=')
    if not eq or layout not in LAYOUTS:
        raise argparse.ArgumentTypeError('expected LAYOUT=PATH with LAYOUT one of ' + ','.join(LAYOUTS))
    return layout, Path(path)


def parse_args(argv):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--layouts', type=lambda t: csv(t, LAYOUTS), default=list(LAYOUTS),
                    help='comma list of %s (default: all)' % ','.join(LAYOUTS))
    ap.add_argument('--workloads', type=lambda t: csv(t, STEPS), default=list(STEPS),
                    help='comma list of %s (default: all)' % ','.join(STEPS))
    mode = ap.add_mutually_exclusive_group()
    mode.add_argument('--adaptive', action='store_true', help='use adaptive read-ahead instead of fixed windows')
    mode.add_argument('--windows', type=window_list, default=list(DEFAULT_WINDOWS),
                      help='SCOPED_WINDOW_KIB values, 0 or 4..4096 (default: %s)' % ','.join(map(str, DEFAULT_WINDOWS)))
    ap.add_argument('--cache-mib', type=cache_mib, default=4, help='SCOPED_CACHE_MIB, 4..128, fixed for the sweep (default 4)')
    ap.add_argument('--meta-kib', type=meta_kib, default=DEFAULT_META_KIB,
                    help='SCOPED_META_KIB, mapping cache 0..65536 KiB, fixed for the sweep (default %(default)s)')
    ap.add_argument('--repeats', type=positive, default=1)
    ap.add_argument('--timeout', type=positive, default=900, help='seconds per tool process (default 900)')
    ap.add_argument('--reference', choices=['auto', 'saved', 'local'], default='auto',
                    help='expected output: saved ROS3 output, local source file, or saved when complete else local')
    ap.add_argument('--out', type=Path, help='result directory, outside the repository (default: SNAPSHOTS/sweep-<UTC>)')
    ap.add_argument('--fail-fast', action='store_true', help='stop at the first failed run')
    ap.add_argument('--discard-ok', action='store_true', help='delete tool output of runs that passed every check')
    ap.add_argument('--dry-run', action='store_true', help='check paths and print the plan; start no server or tool')
    ap.add_argument('--report', type=Path, metavar='RESULTS_JSONL', help='print the median table of a results file and exit')
    ap.add_argument('--plugin', type=Path, default=BUILD / 'plugin')
    ap.add_argument('--hdf5-prefix', type=Path, default=BUILD.parent / 'feature/object-store-vfd/hdf5-prefix')
    ap.add_argument('--snapshots', type=Path, default=SNAPSHOTS, help='directory with roots.json and LAYOUT/lineage')
    ap.add_argument('--saved', type=Path, default=SNAPSHOTS / 'resume-20261230T124134Z',
                    help='saved ROS3 outputs: LAYOUT dirs ATL03-0 and page8mib-0 (default: %(default)s)')
    ap.add_argument('--source', type=source_spec, action='append', default=[], metavar='LAYOUT=PATH',
                    help='local source file of a layout (default: home directory)')
    ap.add_argument('--no-plugin-check', action='store_true', help='skip the check for the new SCOPED_* knobs in the plugin')
    args = ap.parse_args(argv)
    if args.adaptive:
        args.windows = [0]  # no fixed window; the separate mode flag distinguishes this from demand
    args.source = {**{k: v[2] for k, v in LAYOUTS.items()}, **dict(args.source)}
    args.bindir = args.hdf5_prefix / 'bin'
    return args


def preflight(args, bench):
    errors, warnings = [], []
    try:
        out = (args.out or args.snapshots / ('sweep-' + time.strftime('%Y%m%dT%H%M%SZ', time.gmtime()))).resolve()
        if out == REPO or REPO in out.parents:
            errors.append('--out %s is inside the repository %s' % (out, REPO))
        if out.exists() and any(out.iterdir()):
            errors.append('%s exists and is not empty (use another --out)' % out)
    except OSError as e:
        errors.append(str(e))
        out = None
    roots = {}
    try:
        roots = json.loads((args.snapshots / 'roots.json').read_text())
    except (OSError, json.JSONDecodeError) as e:
        errors.append('roots.json: %s' % e)
    for layout in args.layouts:
        root = roots.get(layout, '')
        lineage = args.snapshots / layout / 'lineage'
        if not bench.ROOT_RE.fullmatch(str(root)):
            errors.append('roots.json has no valid root for %s' % layout)
        elif not (lineage / 'nodes' / root).is_file():
            errors.append('missing root node %s' % (lineage / 'nodes' / root))
        if not (lineage / 'packs').is_dir():
            errors.append('missing %s' % (lineage / 'packs'))
    for tool in ('h5ls', 'h5stat', 'h5dump'):
        if not os.access(args.bindir / tool, os.X_OK):
            errors.append('missing tool ' + str(args.bindir / tool))
    library = args.plugin / 'libh5fd_scoped.so'
    if not library.exists():
        errors.append('missing plugin ' + str(library))
    elif not args.no_plugin_check:
        data = library.resolve().read_bytes()
        absent = [m.decode() for m in MARKERS if m not in data]
        if absent:
            warnings.append('plugin %s lacks %s: rebuild it first' % (library.resolve(), ', '.join(absent)))
    ref = Reference(args, bench, out or Path('.'), dry_run=True)
    for layout in args.layouts:
        for step in STEPS:
            have = []
            if args.reference in ('auto', 'saved') and ref.saved(layout, step) is not None:
                have.append('saved')
            if args.reference in ('auto', 'local') and args.source[layout].is_file():
                have.append('local')
            # first100 takes its -d selections from the reference h5ls listing, even standalone
            needed = step in args.workloads or (step == 'h5ls' and 'first100' in args.workloads)
            if needed and not have:
                errors.append('no reference for %s %s (saved %s, source %s)' % (
                    layout, step, ref.saved_path(layout, step), args.source[layout]))
    if not errors:
        for layout in args.layouts:
            if ref.get(layout, 'h5ls')[0] is not None:
                ref.selection(layout)
    return errors, warnings, out, roots


def main(argv=None):
    args = parse_args(sys.argv[1:] if argv is None else argv)
    if args.report:
        rows = read_rows(args.report)
        bad = [r for r in rows if r.get('kind') == 'run' and r.get('status') != 'ok']
        print_table(rows)
        print('%d runs, %d failed' % (sum(1 for r in rows if r.get('kind') == 'run'), len(bad)))
        return 1 if bad else 0
    bench = load_bench()
    errors, warnings, out, roots = preflight(args, bench)
    for w in warnings:
        print('WARNING' if args.dry_run else 'ERROR', w, file=sys.stderr)
    if errors or (warnings and not args.dry_run):
        for e in errors:
            print('ERROR', e, file=sys.stderr)
        return 2
    plan = [(rep, layout, w, step) for rep in range(args.repeats) for layout in args.layouts
            for w in args.windows for step in args.workloads]
    print('out', out, 'runs', len(plan), 'cache_mib', args.cache_mib, 'meta_kib', args.meta_kib,
          'adaptive', args.adaptive, 'windows', ','.join(map(str, args.windows)),
          'reference', args.reference, flush=True)
    if args.dry_run:
        ref = Reference(args, bench, out, dry_run=True)
        for layout in args.layouts:
            sel = ref.selection(layout) if ref.get(layout, 'h5ls')[0] is not None else None
            print(layout, 'root', roots[layout], 'first100 selections', sel[0].count('-d') if sel else 'from local h5ls at run time',
                  'datasets', sel[1] if sel else '?')
            for step in args.workloads:
                print('  ', step, 'reference', 'saved-ros3' if args.reference != 'local' and ref.saved(layout, step) is not None else 'local')
        print('first command:', ' '.join(tool_command(args.bindir, plan[0][3], 'scoped://%s/%s/%s/lineage/%s' % (
            BUCKET, REGION, plan[0][1], roots[plan[0][1]]), [])))
        return 0
    out.mkdir(parents=True, exist_ok=True)
    results = out / 'results.jsonl'
    rows = []
    ref = Reference(args, bench, out)
    plugin = (args.plugin / 'libh5fd_scoped.so').resolve()
    append_row(results, dict(kind='meta', argv=sys.argv, plugin=str(plugin),
                             plugin_sha256=hashlib.sha256(plugin.read_bytes()).hexdigest(), roots=roots,
                             windows=args.windows, adaptive=args.adaptive, cache_mib=args.cache_mib, meta_kib=args.meta_kib,
                             hdf5_prefix=str(args.hdf5_prefix), reference=args.reference,
                             time=time.strftime('%Y-%m-%dT%H:%M:%SZ', time.gmtime())))
    empty = out / 'no-plugin'
    empty.mkdir(exist_ok=True)
    probe = 'scoped://%s/%s/%s/lineage/%s' % (BUCKET, REGION, args.layouts[0], roots[args.layouts[0]])
    rc, _ = run_process([str(args.bindir / 'h5ls'), '-r', probe],
                        clean_env(HDF5_DRIVER='scoped', HDF5_PLUGIN_PATH=str(empty),
                                  HDF5_DRIVER_CONFIG='loopback-port=9'), out / 'control-h5ls', 60)
    refused = missing_plugin_error(rc, (out / 'control-h5ls').read_bytes(),
                                   (out / 'control-h5ls.err').read_text(errors='replace'))
    append_row(results, dict(kind='control', no_plugin_refused=refused, rc=rc))
    print('control no-plugin refused=%s' % refused, flush=True)
    if not refused:
        print(f'ERROR: expected a missing VFD plugin error (rc={rc}); see control-h5ls.err', file=sys.stderr)
        return 2
    failed = 0
    for rep, layout, window, step in plan:
        label = 'adaptive' if args.adaptive else 'w%d' % window
        run_dir = out / 'runs' / layout / ('%s-c%d-m%d-r%d' % (label, args.cache_mib, args.meta_kib, rep))
        try:
            row = one_run(args, bench, ref, layout, step, window, rep, run_dir, roots)
        except RuntimeError as e:
            row = dict(kind='run', layout=layout, step=step, window_kib=window, cache_mib=args.cache_mib, rep=rep,
                       meta_kib=args.meta_kib, adaptive=int(args.adaptive), status='failed', problems=[str(e)])
        append_row(results, row)
        rows.append(row)
        http, vfd = row.get('http', {}), row.get('vfd', {})
        print('%-8s %-8s %-8s %-6s %8.3fs get=%s/%s/%s meta=%s payload=%s useful=%s equal=%s agree=%s %s' % (
            layout, label, step, row['status'], row.get('seconds', 0), http.get('metadata_gets'),
            http.get('pack_heads'), http.get('range_gets'), http.get('metadata_bytes'), http.get('payload_bytes'),
            vfd.get('useful_bytes'), row.get('equal'), row.get('agree'), '; '.join(row['problems'])[:300]), flush=True)
        if row['status'] != 'ok':
            failed += 1
            if args.fail_fast:
                break
    agg = print_table(rows)
    (out / 'summary.json').write_text(json.dumps(agg, indent=1))
    print('results', results, 'failed', failed, flush=True)
    return 1 if failed else 0


if __name__ == '__main__':
    sys.exit(main())
