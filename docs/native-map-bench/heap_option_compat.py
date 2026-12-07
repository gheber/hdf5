#!/usr/bin/env python3
"""Replay the compatibility observations for the retained, corrected heap-cap prototype.

Builds only the diagnostic. Expected rejections describe this prototype, not
requirements for a production implementation. All output goes to a new directory.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess

HERE = Path(__file__).resolve().parent


def require(condition, message):
    if not condition:
        raise RuntimeError(message)


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--retained', type=Path, required=True, help='original optimized heap-option artifacts')
    parser.add_argument('--output', type=Path, required=True, help='new external directory')
    args = parser.parse_args()
    ret, out = args.retained.resolve(), args.output.resolve()
    if out.exists() or any(out.is_relative_to(p) for p in (ret, HERE.parents[1])):
        parser.error('output must be a new directory outside the checkout and retained artifacts')

    libs = {'baseline': ret/'base/bin', 'option': ret/'cleanup-validation/option'}
    fixture = ret/'fixtures/cap8-n10000-v64.h5'
    inspect = ret/'tools/map_heap_inspect'
    source = HERE/'map_heap_option_compat.c'
    libname = 'libhdf5.so.1000'
    proto = json.loads((ret/'cleanup-validation/prototype.json').read_text())
    expected = {
        libs['baseline']/libname: proto['baseline_library_sha256'],
        libs['option']/libname: proto['library_sha256'],
        fixture: json.loads((ret/'fixtures.json').read_text())['fixtures/'+fixture.name]['sha256'],
        inspect: json.loads((ret/'measurement-manifest.json').read_text())['helper_hashes']['map_heap_inspect'],
    }
    for path, digest in expected.items():
        require(sha(path) == digest, f'retained input differs: {path}')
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
              '-I'+str(ret/'source/src'), '-I'+str(ret/'base/src'), '-I'+str(ret/'source/src/H5FDsubfiling')]
    for v, lib in libs.items():
        flags = ['-DWITH_HEAP_OPTION', '-I'+str(lib)] if v == 'option' else []
        run(v, common + flags + [source, '-L'+str(lib), '-lhdf5', '-o', out/v])
    for v, exe in (('baseline', out/'baseline'), ('option', out/'option'), ('baseline', inspect)):
        lines = [s.split() for s in run(v, ['ldd', exe]).stdout.splitlines() if 'libhdf5.so' in s]
        require(len(lines) == 1 and lines[0][:3] == [libname, '=>', str(libs[v]/libname)], f'ldd: {exe}')

    decodes = []
    for writer, setting in (('baseline', 'untouched'), ('option', 'untouched'), ('option', '65536'), ('option', '8192')):
        buf = out/f'{writer}-{setting}.bin'
        run(writer, [out/writer, 'encode', buf, setting])
        encoded = buf.read_bytes()
        require((b'map_heap_max_direct_size\0' in encoded) == (writer == 'option'), f'encoded name: {buf}')
        for reader in libs:
            rejected = writer == 'option' and reader == 'baseline'
            p = run(reader, [out/reader, 'decode', buf], rc=2 if rejected else 0)
            if rejected:
                require("property doesn't exist: 'map_heap_max_direct_size'" in p.stderr, f'decode reason: {buf}')
            else:
                msg = 'decoded MCPL'
                if reader == 'option':
                    msg += ' cap=' + ('8192' if setting == '8192' else '65536')
                require(p.stdout.strip() == msg, f'decoded value: {buf}')
            decodes.append({'writer': writer, 'setting': setting, 'bytes': len(encoded), 'reader': reader,
                            'accepted': not rejected})

    # The generic write is local to the diagnostic process. Reopen only its output file.
    f = out/'defaults.h5'
    defaults = run('option', [out/'option', 'defaults', f]).stdout.splitlines()
    require(defaults == ['explicit=8192', 'typed_default_rc=-1 implicit_before_generic=65536',
                         'generic_default_rc=0 implicit_after_generic=8192'], 'default selection')
    require(json.loads(run('baseline', [inspect, f]).stdout)['max_direct_size'] == 8192, 'stored default')
    copied = {}
    for v, cap in (('baseline', 65536), ('option', 8192)):
        dst = out/f'copy-{v}.h5'
        run(v, [out/v, 'copy', fixture, dst])
        h = json.loads(run('baseline', [inspect, dst]).stdout)
        require(h['max_direct_size'] == cap and h['managed_objects'] == 10000 and h['checksums'] == 1
                and h['max_man_size'] == 4096, f'copy geometry: {v}')
        copied[v] = h['max_direct_size']
    for path, digest in expected.items():
        require(sha(path) == digest, f'retained input changed: {path}')
    result = {'inputs_sha256': {str(k): v for k, v in expected.items()}, 'source_sha256': sha(source),
              'runner_sha256': sha(Path(__file__).resolve()), 'probe_sha256': {v: sha(out/v) for v in libs},
              'commands': records, 'decodes': decodes, 'default_probe': defaults, 'copy_caps_bytes': copied}
    (out/'review-checks.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f'Reproduced eight decode outcomes, default isolation behavior and both copy caps. Results: {out}')


if __name__ == '__main__':
    main()
