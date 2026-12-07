#!/usr/bin/env python3
"""Controlled native lookup parity: is the 13.4% H5Mexists slowdown real?

Builds on the retained heap-option artifacts (source archive, baseline build
tree, option libraries, map_lookup_continuous, 64 KiB fixture); nothing under
them is modified. All generated files go to --output, outside the checkout.

Stages, run sequentially: setup, timing, audit, layout, count.
  setup   copy executable and fixture, build the library variants, record
          loaded-library evidence for each.
  timing  one executable, one fixture, one pinned CPU, rotated variant order.
  audit   verify every receipt, write summary.json.
  layout  disassembly and symbol layout of the lookup path (no timing).
  count   callgrind instruction counts (run only with no timing in progress).
"""
import argparse
import importlib.util
import json
import os
from pathlib import Path
import re
import shlex
import statistics
import subprocess
import sys

HERE = Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location('hbo', HERE/'heap_block_option.py')
hbo = importlib.util.module_from_spec(spec)
sys.modules['hbo'] = hbo
spec.loader.exec_module(hbo)
sha, save, run = hbo.sha, hbo.save, hbo.run

RET = Path(os.environ.get('RETAINED', 'build/hdf5/release/heap-option-20261207T003300Z')).resolve()
CHANGED = hbo.CHANGED
# name -> description; order is the canonical order used for rotation.
VARIANTS = ('orig', 'orig_copy', 'relink_only', 'nochange', 'corrected64', 'measured64')
CHECK_ENV = ('LD_LIBRARY_PATH', 'MAP_HEAP_CAP_KIB')


def vdir(out, v):
    return out/'lib'/v


def env_for(out, v):
    env = os.environ.copy()
    for name in ('LOOKUP_CHECK_BAD_AT', 'MAP_HEAP_RESET_EACH_PASS', 'HDF5_DRIVER', 'HDF5_VOL_CONNECTOR',
                 'LD_PRELOAD', 'LD_DEBUG', 'MALLOC_PERTURB_'):
        env.pop(name, None)
    env['LD_LIBRARY_PATH'] = str(vdir(out, v))
    env['MAP_HEAP_CAP_KIB'] = '0'
    return env


def link_command(base, replacements, output, soname):
    target = next(p for p in (base/'bin').glob('libhdf5.so.*.*.*') if p.is_file())
    cmd = shlex.split(next(l for l in hbo.commands(base, str(target.relative_to(base))) if ' -shared ' in l))
    assert cmd[:2] == [':', '&&'] and cmd[-2:] == ['&&', ':']
    cmd = [x for x in cmd[2:-2] if not x.startswith('-Wl,--dependency-file=')]
    cmd[cmd.index('-o')+1] = str(output)
    for old, new in replacements.items():
        assert cmd.count(old) == 1
        cmd[cmd.index(old)] = new
    return cmd


def compile_command(base, name, source, obj, extra_include=None):
    o = f'src/CMakeFiles/hdf5-shared.dir/{name}.o'
    cmd = shlex.split(next(l for l in hbo.commands(base, o) if ' -c ' in l and name in l))
    cleaned, i = [], 0
    while i < len(cmd):
        a = cmd[i]
        if a == '-MD':
            i += 1; continue
        if a in ('-MT', '-MF'):
            i += 2; continue
        if a in ('-c', '-o'):
            cleaned += [a, str(source if a == '-c' else obj)]; i += 2; continue
        cleaned.append(a); i += 1
    if extra_include:
        cleaned.append('-I'+str(extra_include))
    return cleaned


def setup(out):
    base = RET/'base'
    out.mkdir(parents=True, exist_ok=True)
    tools, fixtures = out/'tools', out/'fixtures'
    tools.mkdir(exist_ok=True); fixtures.mkdir(exist_ok=True)
    exe = tools/'map_lookup_continuous'
    fix = fixtures/'cap64-n100000-v64.h5'
    for src, dst in ((RET/'tools/map_lookup_continuous', exe), (RET/'fixtures/cap64-n100000-v64.h5', fix)):
        if not dst.exists():
            dst.write_bytes(src.read_bytes()); dst.chmod(0o755 if dst == exe else 0o644)
        assert sha(dst) == sha(src)
    recorded = json.loads((RET/'fixtures.json').read_text())['fixtures/cap64-n100000-v64.h5']['sha256']
    assert sha(fix) == recorded

    orig = base/'bin/libhdf5.so.1000.0.0'
    assert sha(orig) == json.loads((RET/'prototype.json').read_text())['baseline_library_sha256']
    libs = {}
    # Byte copies of retained libraries; any path or file-identity effect shows in orig vs orig_copy.
    for v, src in (('orig', orig), ('orig_copy', orig),
                   ('measured64', RET/'option/libhdf5.so.1000'),
                   ('corrected64', RET/'cleanup-validation/option/libhdf5.so.1000')):
        d = vdir(out, v); d.mkdir(parents=True, exist_ok=True)
        dst = d/'libhdf5.so.1000'
        if not dst.exists():
            dst.write_bytes(src.read_bytes()); dst.chmod(0o755)
        assert sha(dst) == sha(src)
        libs[v] = dst

    # Unchanged sources recompiled with the baseline compile command, then the same link procedure
    # used for the option prototype.
    nc = out/'nochange-objects'; nc.mkdir(exist_ok=True)
    reps = {}
    for name in CHANGED:
        obj = nc/(name+'.o')
        run(compile_command(base, name, RET/'source/src'/name, obj), nc/(name+'.compile.txt'), cwd=base)
        reps[f'src/CMakeFiles/hdf5-shared.dir/{name}.o'] = str(obj)
    d = vdir(out, 'nochange'); d.mkdir(parents=True, exist_ok=True)
    run(link_command(base, reps, d/'libhdf5.so.1000', 'libhdf5.so.1000'), d/'link.txt', cwd=base)
    libs['nochange'] = d/'libhdf5.so.1000'
    # Relink of the original objects only: separates the link procedure from recompilation.
    d = vdir(out, 'relink_only'); d.mkdir(parents=True, exist_ok=True)
    run(link_command(base, {}, d/'libhdf5.so.1000', 'libhdf5.so.1000'), d/'link.txt', cwd=base)
    libs['relink_only'] = d/'libhdf5.so.1000'

    evidence = {'variants': {}, 'objects': {}, 'executable_sha256': sha(exe), 'fixture_sha256': sha(fix),
                'retained': str(RET)}
    for v in VARIANTS:
        d = vdir(out, v)
        if not (d/'libhdf5.so').exists() and not (d/'libhdf5.so').is_symlink():
            (d/'libhdf5.so').symlink_to('libhdf5.so.1000')
        evidence['variants'][v] = {'sha256': sha(libs[v]), 'bytes': libs[v].stat().st_size}
        env = env_for(out, v)
        text = run(['ldd', exe], d/'ldd.txt', env=env)
        assert str(d/'libhdf5.so.1000') in text and sum('libhdf5.so' in l for l in text.splitlines()) == 1
        # Run-time proof of which libhdf5 the dynamic loader actually initialised.
        lenv = dict(env, LD_DEBUG='libs')
        log = d/'loader-trace.txt'
        text = run(['taskset', '-c', str(min(os.sched_getaffinity(0))), exe, 'lookup', fix, 100000, 200, 1,
                    'exists', 'random', 64, 64], log, env=lenv)
        trace = [l for l in text.splitlines() if 'calling init' in l and 'libhdf5' in l]
        assert len(trace) == 1 and str(d/'libhdf5.so.1000') in trace[0], trace
    for name in CHANGED:
        a = sha(base/'src/CMakeFiles/hdf5-shared.dir'/(name+'.o')); b = sha(nc/(name+'.o'))
        evidence['objects'][name] = {'original_sha256': a, 'recompiled_sha256': b, 'identical': a == b}
    evidence['nochange_equals_orig_bytes'] = evidence['variants']['nochange']['sha256'] == evidence['variants']['orig']['sha256']
    evidence['relink_equals_orig_bytes'] = evidence['variants']['relink_only']['sha256'] == evidence['variants']['orig']['sha256']
    evidence['tool_note'] = 'orig_copy and orig are byte-identical by construction'
    save(out/'setup.json', evidence)
    print(json.dumps(evidence, indent=2))


def order(trial, variants):
    n = len(variants)
    seq = list(variants[trial % n:] + variants[:trial % n])
    if (trial//n) % 2:
        seq.reverse()
    return seq


def timing(out, caches, ops, trials, variants, start):
    assert (out/'setup.json').exists()
    cpu = str(min(os.sched_getaffinity(0)))
    exe, fix = out/'tools/map_lookup_continuous', out/'fixtures/cap64-n100000-v64.h5'
    for trial in range(start, trials):
        for cache in caches:
            for op in ops:
                # The cache/operation cell also rotates, so no cell is always preceded by the same one.
                for v in order(trial + (cache // 64) + (op == 'exists'), variants):
                    log = out/'timings'/f'c{cache}-{op}-t{trial}-{v}.txt'
                    text = run(['taskset', '-c', cpu, exe, 'lookup', fix, 100000, 20000, 4, op, 'random',
                                cache, 64], log, env=env_for(out, v))
                    hbo.parse(text, op, 20000, 'random', 'continuous')
        la = os.getloadavg()
        print(f'trial {trial+1}/{trials} complete loadavg={la[0]:.2f}', flush=True)


def read_cells(out):
    cells = {}
    for p in sorted((out/'timings').glob('c*.txt')):
        m = re.fullmatch(r'c(\d+)-(get|exists)-t(\d+)-(\w+)\.txt', p.name)
        cache, op, trial, v = m.groups()
        rec = json.loads(p.with_suffix('.txt.json').read_text())
        exe, fix = out/'tools/map_lookup_continuous', out/'fixtures/cap64-n100000-v64.h5'
        expected = ['taskset', '-c', rec['argv'][2], str(exe), 'lookup', str(fix), '100000', '20000', '4', op,
                    'random', cache, '64']
        assert rec['argv'] == expected and rec['exit_code'] == 0 and rec['log_sha256'] == sha(p)
        assert rec['argv'][2] == '0'
        b = rec['binding']
        assert b['executable_sha256'] == sha(exe)
        assert b['library']['path'] == str((vdir(out, v)/'libhdf5.so.1000').resolve())
        assert b['library']['sha256'] == sha(vdir(out, v)/'libhdf5.so.1000')
        assert b['env']['LD_LIBRARY_PATH'] == str(vdir(out, v)) and b['env']['MAP_HEAP_CAP_KIB'] == '0'
        rows = hbo.parse(p.read_text(), op, 20000, 'random', 'continuous')
        cells.setdefault((int(cache), op), {}).setdefault(int(trial), {})[v] = rows
    return cells


def audit(out):
    cells = read_cells(out)
    variants = [v for v in VARIANTS if all(v in t for c in cells.values() for t in c.values())]
    stats = []
    for (cache, op), data in sorted(cells.items()):
        for v in variants:
            allv = lambda t, v=v: statistics.mean(r['per_op'] for r in data[t][v])
            perpass = [[data[t][v][p]['per_op'] for t in sorted(data)] for p in range(4)]
            xs = [allv(t) for t in sorted(data)]
            entry = {'cache_mib': cache, 'op': op, 'variant': v, 'trials': len(xs),
                     'all4_us_median': statistics.median(xs), 'all4_us_mean': statistics.mean(xs),
                     'all4_us_min': min(xs), 'all4_us_max': max(xs),
                     'later_us_median': statistics.median(statistics.median(r['per_op'] for r in data[t][v][1:])
                                                          for t in sorted(data)),
                     'pass_us_median': [statistics.median(p) for p in perpass],
                     'all4_us_each_trial': xs}
            for ref in ('orig', 'orig_copy'):
                if ref in variants and v != ref:
                    d = [100*(allv(t)/statistics.mean(r['per_op'] for r in data[t][ref])-1) for t in sorted(data)]
                    entry[f'paired_vs_{ref}_pct_median'] = statistics.median(d)
                    entry[f'paired_vs_{ref}_pct_min'] = min(d)
                    entry[f'paired_vs_{ref}_pct_max'] = max(d)
                    entry[f'paired_vs_{ref}_slower_trials'] = sum(x > 0 for x in d)
                    entry[f'ratio_of_medians_vs_{ref}_pct'] = 100*(statistics.median(xs) / statistics.median(
                        statistics.mean(r['per_op'] for r in data[t][ref]) for t in sorted(data)) - 1)
            stats.append(entry)
    n = sum(len(t) * len(variants) for t in cells.values())
    save(out/'summary.json', stats)
    result = {'cells': len(cells), 'variants': variants, 'processes': n, 'passes': n*4, 'timed_calls': n*4*20000,
              'trials': {f'{k[0]}-{k[1]}': len(v) for k, v in cells.items()}, 'receipts_verified': True}
    save(out/'audit-passed.json', result)
    print(json.dumps(result, indent=2))
    for e in stats:
        keys = [k for k in e if k.startswith('paired_vs_orig_pct_median')]
        print(e['cache_mib'], e['op'], e['variant'], round(e['all4_us_median'], 3),
              ' '.join(f"{k.split('_')[2]}:{e[k]:+.1f}%" for k in keys),
              e.get('paired_vs_orig_pct_min') and f"[{e['paired_vs_orig_pct_min']:+.1f},{e['paired_vs_orig_pct_max']:+.1f}]")


def layout(out):
    d = out/'layout'; d.mkdir(exist_ok=True)
    syms = ('H5Mexists', 'H5M__exists_api_common', 'H5VL_map_specific', 'H5VL__native_map_specific',
            'H5M__operate', 'H5M_native_specific', 'H5M__native_specific')
    summary = {}
    for v in VARIANTS:
        lib = vdir(out, v)/'libhdf5.so.1000'
        nm = subprocess.check_output(['nm', '-S', '-n', '--defined-only', lib], text=True)
        (d/f'{v}.nm.txt').write_text(nm)
        sec = subprocess.check_output(['readelf', '-S', '-W', lib], text=True)
        (d/f'{v}.sections.txt').write_text(sec)
        summary[v] = {'sha256': sha(lib)}
    save(d/'layout.json', summary)


def count(out, op, cache):
    d = out/'callgrind'; d.mkdir(exist_ok=True)
    exe, fix = out/'tools/map_lookup_continuous', out/'fixtures/cap64-n100000-v64.h5'
    for v in VARIANTS:
        log = d/f'c{cache}-{op}-{v}.txt'
        run(['valgrind', '--tool=callgrind', f'--callgrind-out-file={d}/c{cache}-{op}-{v}.out', '--dump-instr=no',
             exe, 'lookup', fix, 100000, 5000, 2, op, 'random', cache, 64], log, env=env_for(out, v))


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('stage', choices=('setup', 'timing', 'audit', 'layout', 'count'))
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--trials', type=int, default=20)
    p.add_argument('--start', type=int, default=0)
    p.add_argument('--caches', default='0,64')
    p.add_argument('--ops', default='get,exists')
    p.add_argument('--variants', default=','.join(VARIANTS))
    p.add_argument('--op', default='exists')
    p.add_argument('--cache', type=int, default=64)
    a = p.parse_args()
    out = a.output.resolve()
    if out.is_relative_to(HERE.parents[1]):
        p.error('output must be outside the checkout')
    if a.stage == 'setup':
        setup(out)
    elif a.stage == 'timing':
        timing(out, [int(x) for x in a.caches.split(',')], a.ops.split(','), a.trials, tuple(a.variants.split(',')), a.start)
    elif a.stage == 'audit':
        audit(out)
    elif a.stage == 'layout':
        layout(out)
    else:
        count(out, a.op, a.cache)


if __name__ == '__main__':
    main()
