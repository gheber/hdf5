#!/usr/bin/env python3
"""Check a newly built heap-cap prototype, or replay the original compatibility review.

Both modes compile only the probes and use separate writer, reader and inspector
processes. --candidate needs just the baseline, prototype and tools build stages;
--retained uses the historical libraries and fixture, with their original expectations.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent
PROP = b'map_heap_max_direct_size\0'
DEFAULT = 65536


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def load(path):
    return json.loads(path.read_text())


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument('--retained', type=Path, help='original optimized heap-option artifacts (pre-fix)')
    mode.add_argument('--candidate', type=Path, help='external root built with the current heap_block_option.py')
    parser.add_argument('--output', type=Path, required=True, help='new external directory')
    args = parser.parse_args()
    historical = args.retained is not None
    root, out = (args.retained or args.candidate).resolve(), args.output.resolve()
    protected = (root, (root/'source').resolve(), (root/'base').resolve(), HERE.parents[1])
    if out.exists() or any(out.is_relative_to(p) for p in protected):
        parser.error('output must be a new directory outside the checkout and input artifacts')

    build = root/'cleanup-validation' if historical else root
    libs = {'baseline': root/'base/bin', 'option': build/'option'}
    source = HERE/'map_heap_option_compat.c'
    inspect = root/'tools/map_heap_inspect'
    proto = load(build/'prototype.json')
    libname = proto['soname']
    expected = {libs['baseline']/libname: proto['baseline_library_sha256'],
                libs['option']/libname: proto['library_sha256']}
    if historical:
        fixture = root/'fixtures/cap8-n10000-v64.h5'
        expected[fixture] = load(root/'fixtures.json')['fixtures/'+fixture.name]['sha256']
        expected[inspect] = load(root/'measurement-manifest.json')['helper_hashes']['map_heap_inspect']
    else:
        expected[inspect] = load(root/'tools/hashes.json')['map_heap_inspect']
    for path, digest in expected.items():
        require(sha(path) == digest, f'input differs: {path}')
    out.mkdir(parents=True)
    records = []

    def run(variant, argv, rc=0):
        env = os.environ.copy()
        for k in ('LD_PRELOAD', 'LD_DEBUG', 'HDF5_DRIVER', 'HDF5_VOL_CONNECTOR', 'HDF5_PLUGIN_PATH', 'MAP_HEAP_CAP_KIB'):
            env.pop(k, None)
        env.update(LD_LIBRARY_PATH=str(libs[variant]), LC_ALL='C')
        argv = list(map(str, argv))
        proc = subprocess.run(argv, cwd=out, env=env, capture_output=True, text=True)
        record = {'argv': argv, 'library_path': str(libs[variant]), 'rc': proc.returncode,
                  'stdout': proc.stdout, 'stderr': proc.stderr}
        receipt = out/f'command-{len(records):02d}.json'
        receipt.write_text(json.dumps(record, indent=2) + '\n')
        records.append(receipt.name)
        require(proc.returncode == rc, f'expected exit {rc}, got {proc.returncode}: {receipt}')
        return proc

    common = ['cc', '-std=c11', '-g', '-O2', '-Wall', '-Wextra', '-Werror', '-DH5_BUILT_AS_DYNAMIC_LIB',
              '-I'+str(root/'source/src'), '-I'+str(root/'base/src'), '-I'+str(root/'source/src/H5FDsubfiling')]
    for v, lib in libs.items():
        flags = ['-DWITH_HEAP_OPTION', '-I'+str(lib)] if v == 'option' else []
        run(v, common + flags + [source, '-L'+str(lib), '-lhdf5', '-o', out/v])
    for v, exe in (('baseline', out/'baseline'), ('option', out/'option'), ('baseline', inspect)):
        lines = [s.split() for s in run(v, ['ldd', exe]).stdout.splitlines() if 'libhdf5.so' in s]
        require(len(lines) == 1 and lines[0][:3] == [libname, '=>', str(libs[v]/libname)], f'ldd: {exe}')

    decodes = []

    def exchange(buf, writer, setting, cap, phased=False):
        encoded = buf.read_bytes()
        named = (historical and writer == 'option') or cap != DEFAULT
        require(encoded.count(PROP) == int(named), f'encoded property: {buf}')
        for reader in libs:
            rejected = named and reader == 'baseline'
            p = run(reader, [out/reader, 'decode', buf] + (['phased'] if phased else []), rc=2 if rejected else 0)
            if rejected:
                require("property doesn't exist: 'map_heap_max_direct_size'" in p.stderr, f'decode reason: {buf}')
            else:
                msg = 'decoded MCPL' + (f' cap={cap}' if reader == 'option' else '')
                require(p.stdout.strip() == msg, f'decoded value: {buf}')
            decodes.append({'buffer': buf.name, 'writer': writer, 'setting': setting, 'bytes': len(encoded),
                            'reader': reader, 'accepted': not rejected})
        return encoded

    settings = ['untouched', '65536', '8192'] if historical else ['untouched', '65536', 'reset', '8192', '16384', '32768']
    for phased in ([False] if historical else [False, True]):
        # Change an inherited property on both writers to detect accidental omission of other fields.
        suffix = '-phased' if phased else ''
        for writer, setting in [('baseline', 'untouched')] + [('option', s) for s in settings]:
            cap = DEFAULT if setting in ('untouched', 'reset') else int(setting)
            buf = out/f'{writer}-{setting}{suffix}.bin'
            run(writer, [out/writer, 'encode', buf, setting] + (['phased'] if phased else []))
            encoded = exchange(buf, writer, setting, cap, phased)
            if not historical and writer == 'option' and cap == DEFAULT:
                require(encoded == (out/f'baseline-untouched{suffix}.bin').read_bytes(), f'baseline bytes: {buf}')

    f = out/'defaults.h5'
    if historical:
        defaults = run('option', [out/'option', 'defaults', f]).stdout.splitlines()
        require(defaults == ['explicit=8192', 'typed_default_rc=-1 implicit_before_generic=65536',
                             'generic_default_rc=0 implicit_after_generic=8192'], 'historical default selection')
        require(json.loads(run('baseline', [inspect, f]).stdout)['max_direct_size'] == 8192, 'stored default')
        copy_source, objects = fixture, 10000
    else:
        builtin = out/'option-builtin.bin'
        created = run('option', [out/'option', 'isolation', f, out/'option-8192-phased.bin', builtin]).stdout.splitlines()
        encoded = exchange(builtin, 'option', 'builtin-after-writes', DEFAULT)
        require(encoded == (out/'baseline-untouched.bin').read_bytes(), 'built-in default bytes after writes')
        defaults = {name: int(cap) for name, cap in (line.split('=') for line in created)}
        require(defaults == {'default': DEFAULT, 'anon_default': DEFAULT, 'builtin': DEFAULT,
                             'anon_builtin': DEFAULT, 'fresh': DEFAULT, 'm': 8192, 'anon_own': 8192,
                             'copy': 16384, 'copy_of_builtin': 32768}, 'default and private creation cases')
        for name, cap in defaults.items():
            # One process reads the physical heap with the old library. Another reads and encodes the
            # creation plist with the new library. Neither can see the writer's in-memory defaults.
            h = json.loads(run('baseline', [inspect, f, name]).stdout)
            require(h['max_direct_size'] == cap and h['start_block_size'] == 1024 and h['checksums'] == 1
                    and h['max_man_size'] == 4096, f'stored geometry: {name}')
            buf = out/f'reopened-{name}.bin'
            run('option', [out/'option', 'encode-map', f, name, buf])
            exchange(buf, 'option', 'reopened:'+name, cap)
        copy_source, objects = f, 0  # The isolation probe creates an empty 8 KiB map named 'm'.

    copied = {}
    for v, cap in (('baseline', DEFAULT), ('option', 8192)):
        dst = out/f'copy-{v}.h5'
        run(v, [out/v, 'copy', copy_source, dst])
        h = json.loads(run('baseline', [inspect, dst]).stdout)
        require(h['max_direct_size'] == cap and h['managed_objects'] == objects and h['checksums'] == 1
                and h['max_man_size'] == 4096, f'copy geometry: {v}')
        copied[v] = h['max_direct_size']
    for path, digest in expected.items():
        require(sha(path) == digest, f'input changed: {path}')
    result = {'mode': 'historical' if historical else 'candidate',
              'inputs_sha256': {str(k): v for k, v in expected.items()}, 'source_sha256': sha(source),
              'runner_sha256': sha(Path(__file__).resolve()), 'probe_sha256': {v: sha(out/v) for v in libs},
              'commands': records, 'decodes': decodes, 'default_probe': defaults, 'copy_caps_bytes': copied}
    (out/'review-checks.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f"{result['mode']}: verified {len(decodes)} decode outcomes, stored caps and both copy caps. Results: {out}")


if __name__ == '__main__':
    main()
