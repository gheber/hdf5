#!/usr/bin/env python3
"""Read benchmark: HDF5 ROS3 VFD versus the optimized objstore VFD on S3.

Workloads (timed per tool invocation, ros3 then objstore):
  structure: h5ls -r, h5stat, h5dump -pBH
  first100 : one h5dump -A 0 with -d/-s/-c selections covering the first
             min(100, size) elements of every dataset, in C order.
The dataset list is parsed from the untimed-parsed output of h5ls -r.
Output of both drivers is normalized (URI -> FILE) and compared.
"""
import argparse, json, math, os, pathlib as pl, re, subprocess as sp, sys, time

BUCKET = 's3://gheber-hdf5-objstore-test/experiments/read/'
PAIRS = {
    'banana': ('Banana-1_UDAR_NWDF_v2',
               '71d272da8b616a4c319ab1090130476a1a539b2383691c380f1806318ddf0734'),
    'ATL03': ('ATL03_20190928165055_00270510_004_01',
              'e36fe3964ed4b06bc6959161924d41cfaf4fae9f09e4d25c9f38d54d6c70dd83'),
    'sensor': ('dataset_sensor_range_1440_1690_0',
               '5ddf704b1178a0ab6a0299ac32200b9351ec23c0913225c8efd271f86f5b18d5'),
    'page8mib': ('PAGE8MiB_ATL03_20190928165055_00270510_004_01',
                 'ef3289c92ac6e9112a003ab42967e81b54924a3eff07d3ee918a504da2e7d7a7'),
    'raw_ir': ('03_Raw_IR_Data_001',
               'b280fd2125a136b42b38d25c35dd73f989494bc4aedecf83d04ac757f6d5a7f4'),
    'icjada_7219': ('ICJADA_RF01App_DANSTREAMER0_FastAnalogDAN_float32_111_1787728644048147219',
                    'd310f27bf4af08643789069c3d7a443adda1a49904f97aad71ba3813f4d1678d'),
    'icjada_2784': ('ICJADA_RF01App_DANSTREAMER0_FastAnalogDAN_float32_111_1787733537580862784',
                    '86a34f95f421eee494c70749f1e2d4e6ed27b8c7920aa5871cc63589709e0dae'),
}
OBJ_OPTS = ('region=us-east-2;validation=reuse;locality=probe;cache_bytes=8388608;'
            'prefetch_bytes=8388608;concurrency=4;readahead=hot')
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


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('--pair', action='append', help='|'.join(PAIRS) + ' (substring, repeatable); default all')
    ap.add_argument('--workload', choices=['structure', 'first100', 'all'], default='all')
    ap.add_argument('--build', type=pl.Path, default=pl.Path(__file__).resolve().parents[4] /
                    'build/objstore/release/feature/object-store-vfd')
    ap.add_argument('--index-stats', action='store_true',
                    help='collect radix costs per objstore session in summary.json')
    ap.add_argument('--hdf5-prefix', type=pl.Path, help='HDF5 installation (default: BUILD/hdf5-prefix)')
    ap.add_argument('--repeats', type=int, default=1)
    ap.add_argument('--timeout', type=int, default=1200)
    ap.add_argument('--out', type=pl.Path)
    a = ap.parse_args()

    sel = [k for k in PAIRS if not a.pair or any(p.lower() in k.lower() or p.lower() in PAIRS[k][0].lower() for p in a.pair)]
    if not sel:
        sys.exit('no pair matches ' + str(a.pair))
    b = a.build.resolve()
    bindir = (a.hdf5_prefix or b / 'hdf5-prefix') / 'bin'
    out = a.out or b / ('bench-s3-' + time.strftime('%Y%m%dT%H%M%SZ', time.gmtime()))
    out.mkdir(parents=True, exist_ok=True, mode=0o700)
    env = dict(os.environ, AWS_REGION='us-east-2', AWS_PROFILE='hdf5-objstore',
               HDF5_PLUGIN_PATH=str(b / 'plugins'), HDF5_OBJSTORE_STATS='1')
    if a.index_stats:
        env['HDF5_OBJSTORE_INDEX_STATS'] = '1'
    rows, ok = [], True
    for key in sel:
        name, commit = PAIRS[key]
        uri = BUCKET + name + '.'
        drivers = [('ros3', [], uri + 'h5'),
                   ('objstore', ['--vfd-info=commit=%s;%s' % (commit, OBJ_OPTS)], uri + 'objstore')]
        for rep in range(a.repeats):
            d = out / ('%s-%d' % (key, rep)); d.mkdir(exist_ok=True)
            steps = []
            if a.workload in ('structure', 'all'):
                steps += [('h5ls', ['-r']), ('h5stat', []), ('h5dump', ['-pBH'])]
            if a.workload in ('first100', 'all'):
                steps += [('first100', None)]
            datasets = None
            for step, flags in steps:
                res = {}
                for drv, opts, target in drivers:
                    tool = 'h5dump' if step == 'first100' else step
                    if step == 'first100':
                        if datasets is None:
                            ls = d / 'h5ls-ros3'
                            datasets = parse_h5ls(ls.read_text(errors='replace')) if ls.exists() else None
                            if datasets is None:  # not run in this invocation: untimed listing
                                run([str(bindir / 'h5ls'), '--vfd-name=ros3', '-r', drivers[0][2]], env, ls, a.timeout)
                                datasets = parse_h5ls(ls.read_text(errors='replace'))
                        sel_args, nds = first_args(datasets)
                        flags = ['-A', '0'] + sel_args
                    # h5dump fails with "unable to set VFD" when the VFD options precede -d/-s/-c
                    vfd = ['--vfd-name=' + drv, *opts]
                    cmd = [str(bindir / tool), *flags, *vfd, target] if step == 'first100' else \
                        [str(bindir / tool), *vfd, *flags, target]
                    p = d / (step + '-' + drv)
                    rc, dt = run(cmd, env, p, a.timeout)
                    err = p.with_suffix('.err').read_text(errors='replace')
                    data = p.read_bytes().replace(target.encode(), b'FILE')
                    if rc != 0 or not data:
                        ok = False
                        print('FAILED', key, rep, step, drv, rc, err[:400], flush=True)
                        res[drv] = None
                        continue
                    res[drv] = (dt, data, err)
                    stats = ' | '.join(l for l in err.splitlines() if l.strip())[:300]
                    print('%s r%d %s %s %.3fs bytes=%d lines=%d %s' % (key, rep, step, drv, dt, len(data),
                          data.count(b'\n'), stats), flush=True)
                extra = ''
                if step == 'first100':
                    extra = ' datasets=%d' % nds
                if res.get('ros3') and res.get('objstore'):
                    r, o = res['ros3'], res['objstore']
                    eq = r[1] == o[1]
                    ok &= eq
                    print('%s r%d %s equal=%s ros3=%.3f objstore=%.3f obj/ros=%.3f%s' %
                          (key, rep, step, eq, r[0], o[0], o[0] / r[0] if r[0] else float('nan'), extra), flush=True)
                    row = dict(pair=key, rep=rep, step=step, equal=eq, ros3=r[0], objstore=o[0], datasets=extra)
                    if a.index_stats:
                        row['index_sessions'] = index_sessions(o[2])
                        if not row['index_sessions']:
                            ok = False
                            print('FAILED', key, rep, step, 'missing index stats', flush=True)
                    rows.append(row)
    (out / 'summary.json').write_text(json.dumps(rows, indent=1))
    print('summary', out / 'summary.json', 'ok' if ok else 'FAILED')
    return 0 if ok else 1


if __name__ == '__main__':
    sys.exit(main())
