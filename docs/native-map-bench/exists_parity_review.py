#!/usr/bin/env python3
"""Read-only review of retained EXISTS evidence; never execute the benchmark.

Usage: python3 exists_parity_review.py --artifacts DIR [--result NAME]
DIR is the retained parity run in its original location. A result filename
must be new and in that directory; otherwise JSON is printed. Only stdlib is used. External tools
are read-only: ninja -t commands, nm, readelf, objdump. No builds or timing runs.
Bootstrap: Random(20261207) reset for EACH distribution, 5000 resamples of n
paired percentages using randrange(n), median of each resample, linear quantile
at (5000-1)*p (Hyndman-Fan type 7), p=.025/.975. This is a new reproducible
analysis, not a reconstruction of the unavailable /tmp/an.py.
"""
import argparse
import hashlib
import json
import math
from pathlib import Path
import random
import re
import shlex
import statistics as st
import subprocess

VARIANTS = ('orig', 'orig_copy', 'relink_only', 'nochange', 'corrected64', 'measured64')
CHANGED = ('H5Mnative.c', 'H5Pmcpl.c', 'H5HF.c')
SEED, RESAMPLES = 20261207, 5000
INPUTS, COMMANDS = {}, []


def require(ok, message):
    if not ok:
        raise ValueError(message)


def sha(path):
    path = Path(path)
    with path.open('rb') as stream:
        digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    INPUTS[str(path)] = digest
    return digest


def text(path):
    sha(path)
    return Path(path).read_text()


def load(path):
    return json.loads(text(path))


def command(argv):
    output = subprocess.check_output(list(map(str, argv)), text=True)
    COMMANDS.append({'argv': list(map(str, argv)), 'stdout_sha256': hashlib.sha256(output.encode()).hexdigest()})
    return output


def receipt(log):
    rec = load(log.with_suffix(log.suffix + '.json'))
    require(rec['exit_code'] == 0 and rec['log_sha256'] == sha(log), f'receipt/hash: {log}')
    require(shlex.split(text(log).splitlines()[0][2:]) == rec['argv'], f'log argv: {log}')
    return rec


def bootstrap(delta):
    rng = random.Random(SEED)
    samples = sorted(st.median([delta[rng.randrange(len(delta))] for _ in delta]) for _ in range(RESAMPLES))
    def quantile(p):
        h = (len(samples) - 1) * p
        i = math.floor(h)
        return samples[i] + (h - i) * (samples[min(i + 1, len(samples) - 1)] - samples[i])
    return [quantile(.025), quantile(.975)]


def metric(values, baseline):
    delta = [100 * (x / y - 1) for x, y in zip(values, baseline)]
    return {'us_median': st.median(values), 'each_trial_us': values,
            'paired_median_pct': st.median(delta), 'paired_each_trial_pct': delta,
            'interval95_pct': bootstrap(delta), 'slower_trials': sum(x > 0 for x in delta)}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--artifacts', type=Path, required=True)
    parser.add_argument('--result', type=Path)
    args = parser.parse_args()
    root = args.artifacts.resolve()
    if args.result:
        result_path = args.result if args.result.is_absolute() else root / args.result
        require(result_path.resolve().parent == root and not result_path.exists(), 'result must be a new file under artifact root')
    setup = load(root / 'setup.json')
    retained = Path(setup['retained'])
    require(retained == root.parent / 'heap-option-20261207T003300Z', 'retained root')
    exe = root / 'tools/map_lookup_continuous'
    fix = root / 'fixtures/cap64-n100000-v64.h5'
    exe_hash, fix_hash = sha(exe), sha(fix)
    require(exe_hash == setup['executable_sha256'] == sha(retained / 'tools/map_lookup_continuous'), 'executable hash')
    require(fix_hash == setup['fixture_sha256'] == sha(retained / 'fixtures'/fix.name), 'fixture hash')
    require(fix_hash == load(retained/'fixtures.json')['fixtures/'+fix.name]['sha256'], 'fixture manifest')
    libs = {}
    parents = {'orig': retained/'base/bin/libhdf5.so.1000.0.0',
               'measured64': retained/'option/libhdf5.so.1000',
               'corrected64': retained/'cleanup-validation/option/libhdf5.so.1000'}
    require(set(setup['variants']) == set(VARIANTS), 'setup variant set')
    for v in VARIANTS:
        lib = root/'lib'/v/'libhdf5.so.1000'
        libs[v] = sha(lib)
        require(libs[v] == setup['variants'][v]['sha256'] and lib.stat().st_size == setup['variants'][v]['bytes'], 'setup library: '+v)
        require((lib.parent/'libhdf5.so').resolve() == lib.resolve(), 'library symlink: '+v)
        require(libs[v] == sha(parents.get(v, parents['orig'])), 'retained library: '+v)
        for probe in ('ldd.txt', 'loader-trace.txt'):
            log = lib.parent/probe
            receipt(log)
            lines = [s for s in text(log).splitlines() if 'libhdf5.so' in s and (probe == 'ldd.txt' or 'calling init:' in s)]
            require(len(lines) == 1 and str(lib) in lines[0], 'setup loader probe: '+v)
    expected = {f'c{c}-{op}-t{t}-{v}.txt': (c, op, t, v)
                for c, n in ((0, 6), (64, 20)) for op in ('get', 'exists')
                for t in range(n) for v in VARIANTS}
    names = set(expected) | {p + '.json' for p in expected}
    actual = {p.name for p in (root/'timings').iterdir()}
    require(actual == names, f'timing grid mismatch: missing={sorted(names-actual)} extra={sorted(actual-names)}')
    rows = {}
    last = None
    for name, key in expected.items():
        cache, op, trial, v = key
        log = root/'timings'/name
        rec = receipt(log)
        argv = ['taskset', '-c', '0', str(exe), 'lookup', str(fix), '100000', '20000', '4', op, 'random', str(cache), '64']
        require(rec['argv'] == argv and rec['cwd'] == 'None', 'timing argv/cwd: '+name)
        binding = {'executable': str(exe), 'executable_sha256': exe_hash,
                   'library': {'path': str((root/'lib'/v/'libhdf5.so.1000').resolve()), 'sha256': libs[v]},
                   'env': {'LD_LIBRARY_PATH': str(root/'lib'/v), 'MAP_HEAP_CAP_KIB': '0',
                           'MAP_HEAP_RESET_EACH_PASS': None, 'LOOKUP_CHECK_BAD_AT': None,
                           'HDF5_DRIVER': None, 'HDF5_VOL_CONNECTOR': None}}
        require(rec['binding'] == binding, 'timing binding: '+name)
        content = text(log)
        parsed = [dict(re.findall(r'(\w+)=([^\s]+)', s)) for s in content.splitlines() if s.startswith('op=')]
        require(len(parsed) == 4, 'pass count: '+name)
        for p, row in enumerate(parsed, 1):
            require(all(row[k] == value for k, value in {'op': op, 'pattern': 'random', 'pass': str(p), 'lookups': '20000', 'verified': 'yes'}.items()), 'pass metadata: '+name)
            require(all(math.isfinite(float(row[k])) and float(row[k]) >= 0 for k in ('per_op', 'mdc_hit_rate', 'mdc_max', 'mdc_cur', 'mdc_entries')), 'finite metrics: '+name)
            require(float(row['per_op']) > 0, 'positive timing: '+name)
        require(content.count('Epoch control verified: real_resets=1 skipped_resets=3') == 1 and 'epoch_reset_requests' not in content, 'epoch check: '+name)
        rows[key] = [float(r['per_op']) for r in parsed]
        last = {'cache_mib': cache, 'op': op, 'trial': trial, 'variant': v, 'pass': 4, 'row': parsed[-1]}
    summaries = {(r['cache_mib'], r['op'], r['variant']): r for r in load(root/'summary.json')}
    require(len(summaries) == 24, 'summary grid')
    results = []
    selectors = {'all4_mean': st.mean, 'later_median': lambda x: st.median(x[1:]), 'later_mean': lambda x: st.mean(x[1:])}
    for cache, n in ((0, 6), (64, 20)):
        for op in ('get', 'exists'):
            for v in VARIANTS:
                item = {'cache_mib': cache, 'op': op, 'variant': v, 'trials': n}
                for label, select in selectors.items():
                    values = [select(rows[cache, op, t, v]) for t in range(n)]
                    base = [select(rows[cache, op, t, 'orig']) for t in range(n)]
                    item[label] = metric(values, base)
                s = summaries[cache, op, v]
                require(s['trials'] == n and s['all4_us_each_trial'] == item['all4_mean']['each_trial_us'], 'summary trials/values')
                require(s['all4_us_median'] == item['all4_mean']['us_median'] and s['later_us_median'] == item['later_median']['us_median'], 'summary medians')
                if v != 'orig':
                    require(s['paired_vs_orig_pct_median'] == item['all4_mean']['paired_median_pct'] and s['paired_vs_orig_slower_trials'] == item['all4_mean']['slower_trials'], 'summary paired statistic')
                if cache == 64:
                    item['first6_all4_paired_median_pct'] = st.median(item['all4_mean']['paired_each_trial_pct'][:6])
                results.append(item)
    # Compare full recorded commands to current retained Ninja manifests, allowing
    # only the substitutions made by the retained helper; never execute them.
    base = retained/'base'
    commands = command(['ninja', '-C', base, '-t', 'commands', 'bin/libhdf5.so.1000.0.0']).splitlines()
    flag_checks = []
    for v, option in (('measured64', retained/'option'), ('corrected64', retained/'cleanup-validation/option'), ('nochange', root/'nochange-objects')):
        replacements = {}
        for name in CHANGED:
            target = f'src/CMakeFiles/hdf5-shared.dir/{name}.o'
            original = shlex.split(next(s for s in commands if ' -c ' in s and s.endswith('/'+name)))
            expected_cmd, i = [], 0
            source = retained/'source/src'/name if v == 'nochange' else option/name
            while i < len(original):
                a = original[i]
                if a == '-MD':
                    i += 1
                elif a in ('-MT', '-MF'):
                    i += 2
                elif a in ('-c', '-o'):
                    expected_cmd += [a, str(source if a == '-c' else option/(name+'.o'))]
                    i += 2
                else:
                    expected_cmd.append(a)
                    i += 1
            if v != 'nochange':
                expected_cmd.append('-I'+str(option))
            rec = receipt(option/(name+'.compile.txt'))
            require(rec['argv'] == expected_cmd and Path(rec['cwd']).resolve() == base.resolve(), 'compile flags: '+v+'/'+name)
            replacements[target] = str(option/(name+'.o'))
            sha(option/(name+'.o'))
            if v == 'nochange':
                require(sha(option/(name+'.o')) == sha(base/target) == setup['objects'][name]['original_sha256'] == setup['objects'][name]['recompiled_sha256'], 'nochange object')
        link = shlex.split(next(s for s in commands if ' -shared ' in s))
        require(link[:2] == [':', '&&'] and link[-2:] == ['&&', ':'], 'link shell envelope')
        link = [s for s in link[2:-2] if not s.startswith('-Wl,--dependency-file=')]
        outlib = root/'lib/nochange/libhdf5.so.1000' if v == 'nochange' else option/'libhdf5.so.1000'
        link[link.index('-o')+1] = str(outlib)
        link = [replacements.get(s, s) for s in link]
        rec = receipt(outlib.parent/'link.txt')
        require(rec['argv'] == link and Path(rec['cwd']).resolve() == base.resolve(), 'link flags: '+v)
        if v != 'nochange':
            manifest = load(option.parent/'prototype.json')
            require(manifest['library_sha256'] == libs[v] and manifest['baseline_library_sha256'] == libs['orig'], 'prototype library')
            require(all(sha(option/name) == manifest['changed_sources'][name] for name in CHANGED), 'prototype source')
        flag_checks.append({'variant': v, 'compile_and_link_match_expected_substitutions': True, 'compiler_argv0': rec['argv'][0]})
    counts, layout = {}, {}
    layout_binding = load(root/'layout/layout.json')
    for v in VARIANTS:
        log = root/'callgrind'/f'c64-exists-{v}.txt'
        receipt(log)
        content = text(log.with_suffix('.out'))
        require(re.search(r'^events: Ir$', content, re.M), 'callgrind event')
        totals = re.findall(r'^totals: (\d+)$', content, re.M)
        require(len(totals) == 1, 'callgrind totals')
        counts[v] = int(totals[0])
        require(f"{counts[v]:,}" in text(log), 'callgrind log total')
        lib = root/'lib'/v/'libhdf5.so.1000'
        require(layout_binding[v]['sha256'] == libs[v], 'layout library binding')
        nm = text(root/'layout'/f'{v}.nm.txt')
        require(nm == command(['nm', '-S', '-n', '--defined-only', lib]), 'current nm differs')
        sections = text(root/'layout'/f'{v}.sections.txt')
        require(sections == command(['readelf', '-S', '-W', lib]), 'current sections differ')
        match = re.search(r'^([0-9a-f]+) ([0-9a-f]+) \w H5Mexists$', nm, re.M)
        require(match is not None, 'H5Mexists symbol')
        layout[v] = {'H5Mexists_address': int(match[1], 16), 'H5Mexists_size': int(match[2], 16),
                     'text_section': next(s.strip() for s in sections.splitlines() if re.search(r'\s\.text\s', s))}
    normalized = {}
    for v in ('orig', 'corrected64', 'measured64'):
        dis = command(['objdump', '-d', '--no-show-raw-insn', '--disassemble=H5Mexists', root/'lib'/v/'libhdf5.so.1000'])
        insns = []
        for line in dis.splitlines():
            m = re.match(r'^\s*[0-9a-f]+:\s+(.+)', line)
            if m:
                s = m[1].split('#')[0].strip()
                s = re.sub(r'-?0x[0-9a-f]+\(%rip\)', 'DISP(%rip)', s)
                s = re.sub(r'\b[0-9a-f]+\s+(<[^>]+>)', r'ADDR \1', s)
                insns.append(s)
        require(insns, 'empty H5Mexists disassembly: '+v)
        normalized[v] = {'instructions': len(insns), 'sha256': hashlib.sha256('\n'.join(insns).encode()).hexdigest()}
    require(len({x['sha256'] for x in normalized.values()}) == 1, 'normalized H5Mexists differs')
    result = {'status': 'passed', 'processes': len(expected), 'passes': len(expected)*4,
              'timed_calls': len(expected)*4*20000, 'last_grid_coordinate': last,
              'bootstrap': {'seed_reset_per_distribution': SEED, 'resamples': RESAMPLES, 'quantile': 'linear at (B-1)*p, type 7'},
              'summary_matches': True, 'results': results, 'compile_link_checks': flag_checks,
              'callgrind_totals': counts, 'layout': layout, 'normalized_H5Mexists': normalized,
              'limitations': ['Filesystem library bindings are not per-process loader traces.',
                             'Timing receipts do not contain a fixture digest; current fixture matches setup and retained manifest.',
                             'LD_PRELOAD, LD_DEBUG and MALLOC_PERTURB_ are cleared by script but absent from receipt env.',
                             'Recorded compiler paths and current Ninja commands do not prove historical compiler binary identity.',
                             'Compile/link receipts hash logs, not their output objects; output hashes are separately recorded where available.',
                             'Independent-trial bootstrap assumes exchangeable trials; host/order effects and prior sequential extension are not modeled.',
                             'Callgrind output files have no contemporaneous digest in receipts; totals agree with hashed logs.',
                             'Disassembly check masks RIP displacements and branch addresses, not proof of all lookup code equivalence.'],
              'input_sha256': INPUTS, 'read_only_commands': COMMANDS}
    result['analysis_script_sha256'] = sha(Path(__file__))
    serialized = json.dumps(result, indent=2, sort_keys=True) + '\n'
    if args.result:
        with result_path.open('x') as stream:
            stream.write(serialized)
        print(json.dumps({k: result[k] for k in ('status', 'processes', 'passes', 'timed_calls', 'summary_matches', 'compile_link_checks', 'callgrind_totals', 'normalized_H5Mexists')}, indent=2))
        for r in results:
            if r['variant'] != 'orig':
                print(r['cache_mib'], r['op'], r['variant'], {k: (r[k]['paired_median_pct'], r[k]['interval95_pct']) for k in selectors})
    else:
        print(serialized, end='')


if __name__ == '__main__':
    main()
