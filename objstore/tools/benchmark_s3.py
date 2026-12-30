#!/usr/bin/env python3
"""Read benchmark: HDF5 ROS3 VFD versus the optimized objstore VFD on S3.

Workloads (timed per tool invocation, ros3 then objstore):
  structure: h5ls -r, h5stat, h5dump -pBH
  first100 : one h5dump -A 0 with -d/-s/-c selections covering the first
             min(100, size) elements of every dataset, in C order.
Reuse the current ROS3 h5ls -r output for all, or list once untimed for first100 alone.
Output of both drivers is normalized (URI -> FILE) and compared.

Opt-in mode --compare scoped replaces the objstore side by the experimental scoped
driver, which reads snapshots that already exist in the bucket (this tool never
uploads). The scoped child gets HDF5_DRIVER=scoped, HDF5_PLUGIN_PATH=<plugin dir>,
AWS_PROFILE and the file name scoped://BUCKET/REGION/LINEAGE/ROOT, and no --vfd-name
option, so the library must load the plugin itself. LINEAGE may contain slashes. The
ROS3 child gets neither driver variable. Both sides run the same tools
with the same arguments. An extra control run proves the scoped name does not open when the
plugin is hidden, so no other driver can have served it. Repeats alternate the driver order.
"""
import argparse, json, math, os, pathlib as pl, re, subprocess as sp, sys, time

BUCKET = 's3://gheber-hdf5-objstore-test/experiments/read/'
PAIRS = {
    'av3_rfl': ('AV320250228t154201_000_L2A_OE_5988d8f5_RFL_ORT_enhanced_v1.nc',
                '0a50d8c929b6d1b8f5b8dd2653facba7cc204b57c6535973e9dc0c2b044b8bc5'),
    'banana': ('Banana-1_UDAR_NWDF_v2',
               '7d90443c29cf2794f146a7fa2a1570ac9467d2adbcc2f163e0b405cc345dd9d4'),
    'ATL03': ('ATL03_20190928165055_00270510_004_01',
              '07fb73b1a5218d99fca787f9037611e9be1460b64d1c8f2041e6b46e768d2792'),
    'sensor': ('dataset_sensor_range_1440_1690_0',
               '793fe2a8390b6ead4bcc9364dc3806ed09aae7a13da0e8d5a1a4cda7d3fb8dc9'),
    'page8mib': ('PAGE8MiB_ATL03_20190928165055_00270510_004_01',
                 '276a31820769771d2be036e1801bbea73266693c5bdddbbc1402cab400aa4c69'),
    'raw_ir': ('03_Raw_IR_Data_001',
               'ddd22bef2bda1b0fffd2fb1acf6b96b741a025d5fd506d9eff71dc095a115eaf'),
    'icjada_7219': ('ICJADA_RF01App_DANSTREAMER0_FastAnalogDAN_float32_111_1787728644048147219',
                    '55e4328edadbaee87a8550f118387256dcc41aae8bea252bcd4681f555edd8e1'),
    'icjada_2784': ('ICJADA_RF01App_DANSTREAMER0_FastAnalogDAN_float32_111_1787733537580862784',
                    '476acd6ed2148871ed7f9a8073c3e287fd7de9cbe544da0cf3614d1770ee5f32'),
}
OBJ_OPTS = ('region=us-east-2;validation=reuse;locality=probe;cache_bytes=67108864;'
            'prefetch_bytes=8388608;concurrency=4;readahead=hot')
PROFILE = 'hdf5-objstore'
ROOT_RE = re.compile(r'[0-9a-f]{64}')
LINEAGE_SEGMENT_RE = re.compile(r'[A-Za-z0-9._~-]+')
BUCKET_RE = re.compile(r'(?!.*\.\.)[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]')
REGION_RE = re.compile(r'[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?')
# Variables that select a driver, a plugin or a connector. Scoped mode clears them from the
# inherited environment, so only the ones set per child can decide which driver opens the file.
DRIVER_VARS = ('HDF5_DRIVER', 'HDF5_DRIVER_CONFIG', 'HDF5_PLUGIN_PATH', 'HDF5_PLUGIN_PRELOAD',
               'HDF5_VOL_CONNECTOR', 'HDF5_OBJSTORE_STATS', 'HDF5_OBJSTORE_INDEX_STATS')
AMBIENT_AWS = ('AWS_ACCESS_KEY_ID', 'AWS_SECRET_ACCESS_KEY', 'AWS_SESSION_TOKEN', 'AWS_ENDPOINT_URL',
               'AWS_ENDPOINT_URL_S3')
DS_RE = re.compile(r'^(?P<name>/.*?) +Dataset \{(?P<shape>[^}]*)\}\s*$')


def parse_h5ls(text):
    """Return [(path, dims)] where dims is [] for scalar and None for empty."""
    out = []
    for line in text.splitlines():
        m = DS_RE.match(line)
        if not m:
            continue
        name = re.sub(r'\\(.)', r'\1', m['name'])  # h5ls escapes spaces etc.
        shape = m['shape'].strip()
        if shape == 'SCALAR':
            dims = []
        elif shape in ('NULL', ''):
            dims = None
        else:
            # "301, 16" or "123/Inf" or "10/20": the current size comes first
            dims = [int(p.strip().split('/')[0]) for p in shape.split(',')]
        out.append((name, dims))
    return out


def slabs(dims, n):
    """Hyperslabs (start, count) covering the first n elements in C order."""
    if n <= 0 or not dims:
        return []
    inner = math.prod(dims[1:])
    full, rem = divmod(n, inner) if inner else (0, 0)
    res = []
    if full:
        res.append(([0] * len(dims), [full] + list(dims[1:])))
    if rem:
        for s, c in slabs(list(dims[1:]), rem):
            res.append(([full] + s, [1] + c))
    return res


def first_args(datasets, limit=100):
    args, count = [], 0
    for name, dims in datasets:
        if dims is None:
            continue
        size = math.prod(dims)
        n = min(limit, size)
        if not dims:
            args += ['-d', name]
        elif n:
            for s, c in slabs(dims, n):
                args += ['-d', name, '-s', ','.join(map(str, s)), '-c', ','.join(map(str, c))]
        else:
            continue
        count += 1
    return args, count


def parse_snapshot(spec):
    """PAIR=LINEAGE/ROOT -> (pair, lineage, root). LINEAGE may contain slashes; ROOT is the last part."""
    key, eq, tail = spec.partition('=')
    if not eq or key not in PAIRS:
        raise ValueError('snapshot %r: expected PAIR=LINEAGE/ROOT with PAIR one of %s' % (spec, ', '.join(PAIRS)))
    lineage, slash, root = tail.rpartition('/')
    if not slash or not ROOT_RE.fullmatch(root) or root == '0' * 64:
        raise ValueError('snapshot %r: ROOT must be a nonzero digest of 64 lowercase hex digits after the last slash' % spec)
    if len(lineage) > 4096:
        raise ValueError('LINEAGE exceeds 4096 bytes')
    if not all(LINEAGE_SEGMENT_RE.fullmatch(p) and p not in ('.', '..') for p in lineage.split('/')):
        raise ValueError('snapshot %r: LINEAGE needs non-empty segments of [A-Za-z0-9._~-], no . or ..' % spec)
    return key, lineage, root


def scoped_uri(bucket, region, lineage, root):
    return 'scoped://%s/%s/%s/%s' % (bucket, region, lineage, root)


def plugin_found(path):
    # HDF5 loads HDF5_DRIVER=scoped from libh5fd_scoped.<so|dylib> in HDF5_PLUGIN_PATH.
    return path.is_dir() and any(path.glob('libh5fd_scoped.*'))


def normalize(data, target):
    return data.replace(target.encode(), b'FILE')


def first_difference(a, b):
    la, lb = a.splitlines(), b.splitlines()
    for i in range(max(len(la), len(lb))):
        x, y = (la[i] if i < len(la) else None), (lb[i] if i < len(lb) else None)
        if x != y:
            return 'line %d: ros3=%r scoped=%r' % (i + 1, (x or b'')[:120], (y or b'')[:120])
    return 'none'


def scoped_fallback_control(bindir, uri, env, out, timeout):
    """With no plugin visible the scoped name must not open: no other driver may serve it."""
    empty = out / 'no-plugin'
    empty.mkdir(exist_ok=True)
    rc, _ = run([str(bindir / 'h5ls'), '-r', uri], dict(env, HDF5_DRIVER='scoped', HDF5_PLUGIN_PATH=str(empty)),
                out / 'control-h5ls', timeout)
    return isinstance(rc, int) and rc != 0 and not (out / 'control-h5ls').read_bytes()


def median(v):
    v = sorted(v)
    n = len(v)
    return v[n // 2] if n % 2 else (v[n // 2 - 1] + v[n // 2]) / 2


def medians(rows):
    """Per pair and step: median seconds over the repeats in which both sides ran and matched."""
    groups = {}
    for r in rows:
        if r.get('equal') is True:
            groups.setdefault((r['pair'], r['step']), []).append(r)
    return [dict(pair=k[0], step=k[1], n=len(g), ros3=median([r['ros3'] for r in g]),
                 scoped=median([r['scoped'] for r in g]),
                 ratio=median([r['scoped'] for r in g]) / median([r['ros3'] for r in g]))
            for k, g in sorted(groups.items()) if median([r['ros3'] for r in g]) > 0]


def run(cmd, env, out, timeout):
    with out.open('wb') as f, out.with_suffix('.err').open('wb') as e:
        a = time.monotonic()
        try:
            r = sp.run(cmd, env=env, stdout=f, stderr=e, timeout=timeout)
            rc = r.returncode
        except sp.TimeoutExpired:
            rc = 'timeout'
        dt = time.monotonic() - a
    return rc, dt


def index_sessions(stderr):
    # HDF5 may open multiple readers. Region counts and cache gauges are not additive.
    sessions = []
    for line in stderr.splitlines():
        try:
            record = json.loads(line)
        except json.JSONDecodeError:
            continue
        if isinstance(record, dict) and isinstance(record.get('index'), dict):
            sessions.append(record['index'])
    return sessions


def environments(a, b):
    """Child environments. Default mode keeps the historical single environment."""
    if a.compare == 'objstore':
        env = dict(os.environ, AWS_REGION='us-east-2', AWS_PROFILE=a.profile,
                   HDF5_PLUGIN_PATH=str(b / 'plugins'), HDF5_OBJSTORE_STATS='1')
        if a.index_stats:
            env['HDF5_OBJSTORE_INDEX_STATS'] = '1'
        return env, env
    clean = {k: v for k, v in os.environ.items() if k not in DRIVER_VARS and k not in AMBIENT_AWS}
    clean.update(AWS_REGION=a.scoped_region, AWS_PROFILE=a.profile)
    return clean, dict(clean, HDF5_DRIVER='scoped', HDF5_PLUGIN_PATH=str(a.scoped_plugins))


def positive_int(text):
    value = int(text)
    if value <= 0:
        raise argparse.ArgumentTypeError('must be positive')
    return value


def first_error(data, err, expected):
    # h5dump can exit zero even when a filter failed and no values were read.
    if re.search(r'HDF5-DIAG|H5Dread|\berror\b|unable to read|filter.*(?:fail|not |unavailable)', err, re.I):
        return 'h5dump read diagnostic'
    blocks = re.split(rb'(?m)^[ \t]*DATA\s*\{', data)[1:]
    if len(blocks) != expected:
        return 'expected %d DATA blocks, got %d' % (expected, len(blocks))
    for i, block in enumerate(blocks, 1):
        # Default DDL prefixes each value row with its coordinates, including scalars.
        if b'}' not in block or not re.match(rb'\s*\([0-9, ]+\):\s*[^\s}]', block):
            return 'missing values in DATA block %d' % i
    return ''


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    pairs = ap.add_mutually_exclusive_group()
    pairs.add_argument('--pair', action='append', help='|'.join(PAIRS) + ' (substring, repeatable); default all')
    pairs.add_argument('--pair-exact', choices=PAIRS, help='select only this pair key, without filename matching')
    ap.add_argument('--workload', choices=['structure', 'h5ls', 'h5stat', 'h5dump', 'first100', 'all'], default='all')
    ap.add_argument('--build', type=pl.Path, default=pl.Path(__file__).resolve().parents[4] /
                    'build/objstore/release/feature/object-store-vfd')
    ap.add_argument('--index-stats', action='store_true',
                    help='collect radix costs per objstore session in summary.json')
    ap.add_argument('--hdf5-prefix', type=pl.Path, help='HDF5 installation (default: BUILD/hdf5-prefix)')
    ap.add_argument('--repeats', type=positive_int, default=1)
    ap.add_argument('--timeout', type=positive_int, default=1200)
    ap.add_argument('--out', type=pl.Path)
    ap.add_argument('--profile', default=PROFILE, help='AWS_PROFILE for both drivers (default: %(default)s)')
    ap.add_argument('--compare', choices=['objstore', 'scoped'], default='objstore',
                    help='second driver to time against ROS3 (default: %(default)s)')
    ap.add_argument('--snapshot', action='append', default=[], metavar='PAIR=LINEAGE/ROOT',
                    help='scoped mode: existing snapshot of a pair (repeatable; LINEAGE may contain slashes, '
                         'ROOT is a nonzero digest of 64 lowercase hex digits); every selected pair needs one; nothing is uploaded')
    ap.add_argument('--scoped-plugins', type=pl.Path, help='scoped mode: directory with libh5fd_scoped.so '
                    '(default: BUILD/plugin)')
    ap.add_argument('--scoped-bucket', default=BUCKET.split('/')[2], help='scoped mode bucket (default: %(default)s)')
    ap.add_argument('--scoped-region', default='us-east-2', help='scoped mode region (default: %(default)s)')
    a = ap.parse_args()

    sel = [a.pair_exact] if a.pair_exact else [
        k for k, (name, _) in PAIRS.items()
        if not a.pair or any(p.lower() in k.lower() or p.lower() in name.lower() for p in a.pair)]
    if not sel:
        sys.exit('no pair matches ' + str(a.pair))
    scoped = a.compare == 'scoped'
    snaps = {}
    if scoped:
        if a.index_stats:
            sys.exit('--index-stats applies to the objstore driver only')
        if not BUCKET_RE.fullmatch(a.scoped_bucket) or not REGION_RE.fullmatch(a.scoped_region):
            sys.exit('invalid --scoped-bucket or --scoped-region')
        try:
            for spec in a.snapshot:
                key, lineage, root = parse_snapshot(spec)
                if key in snaps:
                    raise ValueError('two snapshots for ' + key)
                snaps[key] = (lineage, root)
        except ValueError as e:
            sys.exit(str(e))
        missing = [k for k in sel if k not in snaps]
        if missing:
            sys.exit('scoped mode needs --snapshot for ' + ', '.join(missing))
        unused = [k for k in snaps if k not in sel]
        if unused:
            sys.exit('--snapshot for unselected pair ' + ', '.join(unused))
    elif a.snapshot or a.scoped_plugins:
        sys.exit('--snapshot and --scoped-plugins need --compare scoped')
    b = a.build.resolve()
    if scoped:
        a.scoped_plugins = (a.scoped_plugins or b / 'plugin').resolve()
        if not plugin_found(a.scoped_plugins):
            sys.exit('no libh5fd_scoped.* in ' + str(a.scoped_plugins))
    bindir = (a.hdf5_prefix or b / 'hdf5-prefix') / 'bin'
    out = a.out or b / ('bench-s3-' + time.strftime('%Y%m%dT%H%M%SZ', time.gmtime()))
    out.mkdir(parents=True, exist_ok=True, mode=0o700)
    ros_env, other_env = environments(a, b)
    other = a.compare
    rows, ok = [], True
    control = None
    for key in sel:
        name, commit = PAIRS[key]
        uri = BUCKET + name + '.'
        if scoped:
            lineage, root = snaps[key]
            other_target = scoped_uri(a.scoped_bucket, a.scoped_region, lineage, root)
            other_opts = []
            if control is None:  # once: the control needs only some scoped name, not a particular file
                control = scoped_fallback_control(bindir, other_target, other_env, out, a.timeout)
                print('control no-plugin refused=%s' % control, flush=True)
                if not control:
                    sys.exit('FAILED: scoped name opened or gave output without the plugin; fallback possible')
        else:
            other_target, other_opts = uri + 'h5os', ['--vfd-info=commit=%s;%s' % (commit, OBJ_OPTS)]
        drivers = [('ros3', [], uri + 'h5', ros_env), (other, other_opts, other_target, other_env)]
        for rep in range(a.repeats):
            d = out / ('%s-%d' % (key, rep)); d.mkdir(exist_ok=True)
            order = drivers[::-1] if scoped and rep % 2 else drivers
            steps = [(tool, flags) for tool, flags in [('h5ls', ['-r']), ('h5stat', []), ('h5dump', ['-pBH'])]
                     if a.workload in ('structure', 'all', tool)]
            if a.workload in ('first100', 'all'):
                steps += [('first100', None)]
            listing = None
            for step, flags in steps:
                if step == 'first100':
                    # Only reuse this repeat's successful timed ROS3 listing, never a file from a prior run.
                    if a.workload == 'first100':
                        ls = d / 'h5ls-ros3'
                        rc, _ = run([str(bindir / 'h5ls'), '--vfd-name=ros3', '-r', drivers[0][2]], ros_env, ls, a.timeout)
                        if rc == 0:
                            listing = ls.read_bytes()
                        else:
                            print('FAILED', key, rep, 'h5ls ros3', rc, ls.with_suffix('.err').read_text(errors='replace')[:400])
                    try:
                        sel_args, nds = first_args(parse_h5ls((listing or b'').decode(errors='replace')))
                        if not sel_args:
                            raise ValueError('no selectable datasets in current ROS3 listing')
                    except ValueError as e:
                        ok = False
                        print('FAILED', key, rep, step, e, flush=True)
                        if scoped:
                            rows.append(dict(pair=key, rep=rep, step=step, driver='ros3', status='failed', stderr=str(e)))
                        continue
                    flags = ['-A', '0', '--enable-error-stack=2', *sel_args]
                res = {}
                for drv, opts, target, env in order:
                    tool = 'h5dump' if step == 'first100' else step
                    # h5dump fails with "unable to set VFD" when the VFD options precede -d/-s/-c
                    # Scoped has no --vfd-name: the library must pick the driver from HDF5_DRIVER.
                    vfd = ['--vfd-name=ros3'] if drv == 'ros3' else (['--vfd-name=' + drv, *opts] if not scoped else [])
                    cmd = [str(bindir / tool), *flags, *vfd, target] if step == 'first100' else \
                        [str(bindir / tool), *vfd, *flags, target]
                    assert not (drv == 'scoped' and any(c.startswith('--vfd') for c in cmd))
                    p = d / (step + '-' + drv)
                    rc, dt = run(cmd, env, p, a.timeout)
                    err = p.with_suffix('.err').read_text(errors='replace')
                    raw = p.read_bytes()
                    data = normalize(raw, target)
                    problem = first_error(raw, err, sel_args.count('-d')) if step == 'first100' else ''
                    if problem:
                        err = problem + ': ' + err
                    if rc != 0 or not data or problem:
                        ok = False
                        print('FAILED', key, rep, step, drv, rc, err[:400], flush=True)
                        res[drv] = None
                        if scoped:
                            rows.append(dict(pair=key, rep=rep, step=step, driver=drv, status='failed', rc=rc,
                                             seconds=dt, stderr=err[:400]))
                        continue
                    if step == 'h5ls' and drv == 'ros3':
                        listing = raw
                    res[drv] = (dt, data, err)
                    stats = ' | '.join(l for l in err.splitlines() if l.strip())[:300]
                    print('%s r%d %s %s %.3fs bytes=%d lines=%d %s' % (key, rep, step, drv, dt, len(data),
                          data.count(b'\n'), stats), flush=True)
                extra = ''
                if step == 'first100':
                    extra = ' datasets=%d' % nds
                if res.get('ros3') and res.get(other):
                    r, o = res['ros3'], res[other]
                    eq = r[1] == o[1]
                    ok &= eq
                    print('%s r%d %s equal=%s ros3=%.3f %s=%.3f %s/ros=%.3f%s' %
                          (key, rep, step, eq, r[0], other, o[0], 'scoped' if scoped else 'obj',
                           o[0] / r[0] if r[0] else float('nan'), extra), flush=True)
                    if not eq and scoped:
                        print('DIFF', key, rep, step, first_difference(r[1], o[1]), flush=True)
                    row = dict(pair=key, rep=rep, step=step, equal=eq, ros3=r[0], datasets=extra)
                    row[other] = o[0]
                    if scoped:
                        row.update(order=[x[0] for x in order], ros3_bytes=len(r[1]), scoped_bytes=len(o[1]))
                    if a.index_stats:
                        row['index_sessions'] = index_sessions(o[2])
                        if not row['index_sessions']:
                            ok = False
                            print('FAILED', key, rep, step, 'missing index stats', flush=True)
                    rows.append(row)
    if scoped:
        # A step with a failed or mismatching side has no honest ratio: it is in rows, not in medians.
        report = dict(mode='scoped', ok=ok, profile=a.profile, bucket=a.scoped_bucket, region=a.scoped_region,
                      plugin_dir=str(a.scoped_plugins), snapshots={k: '%s/%s' % v for k, v in snaps.items()},
                      repeats=a.repeats, no_plugin_control_refused=control,
                      note='wall seconds per tool process, ratio = scoped/ros3; cold or warm state of either '
                           'service is not controlled; driver order alternates with the repeat number',
                      rows=rows, medians=medians(rows))
        (out / 'summary.json').write_text(json.dumps(report, indent=1))
        for m in report['medians']:
            print('median %s %s n=%d ros3=%.3f scoped=%.3f scoped/ros3=%.3f' %
                  (m['pair'], m['step'], m['n'], m['ros3'], m['scoped'], m['ratio']), flush=True)
    else:
        (out / 'summary.json').write_text(json.dumps(rows, indent=1))
    print('summary', out / 'summary.json', 'ok' if ok else 'FAILED')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
