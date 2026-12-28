"""Test tools/list_commits.py: a real local `h5objstore import` store and S3 through a fake `aws`.

No AWS account or network is used. The fake `aws` is a script first on PATH that serves
list-objects-v2 pages from a JSON file and records every command line.
"""

import hashlib
import importlib.util
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile

H5OBJSTORE, SCRIPT, FIXTURES = sys.argv[1:4]

sys.dont_write_bytecode = True  # Importing the script must not write __pycache__ into the source tree.

_spec = importlib.util.spec_from_file_location('list_commits', SCRIPT)
LC = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(LC)  # Only for crc32c(); every other field is packed by hand below.

FAKE_AWS = r'''#!/usr/bin/env python3
import json, os, sys
state = json.load(open(os.environ['FAKE_AWS_STATE']))
with open(os.environ['FAKE_AWS_LOG'], 'a') as f:
    f.write(json.dumps(sys.argv[1:]) + '\n')
if state.get('fail'):
    sys.stderr.write(state['fail'] + '\n')
    sys.exit(254)
a = sys.argv[1:]
if a[:2] == ['s3api', 'get-object']:
    opt = {a[i]: a[i + 1] for i in range(2, len(a) - 1) if a[i].startswith('--')}
    assert opt['--range'].startswith('bytes=0-'), a
    obj = state.get('objects', {}).get(opt['--key'])
    if obj is None:
        sys.stderr.write('An error occurred (NoSuchKey) when calling the GetObject operation\n')
        sys.exit(254)
    open(a[-1], 'wb').write(bytes.fromhex(obj))
    print('{}')
    sys.exit(0)
assert a[:2] == ['s3api', 'list-objects-v2'], a
opt = {a[i]: a[i + 1] for i in range(2, len(a) - 1) if a[i].startswith('--')}
token = opt.get('--continuation-token', '')
page = state['pages'].get(token)
if page is None:
    sys.stderr.write('bad token ' + token + '\n')
    sys.exit(2)
sys.stdout.write(page if isinstance(page, str) else json.dumps(page))
'''


def sha(n):
    return f'{n:064x}'


def commit(parent=None, eof=0, branch=b'main', op=1, mutate=None):
    """Encode a version 1 commit with no base, from docs/store-format.md."""
    var = b''.join(struct.pack('<H', len(f)) + f for f in (branch, b'', b'', b''))
    h = bytearray(176)
    h[0:8] = b'H5OSCOM1'
    struct.pack_into('<H', h, 8, 1)
    h[10], h[11] = 12, 0
    if parent is not None:
        struct.pack_into('<I', h, 12, 1)
        h[16:48] = bytes.fromhex(parent)
    h[48:64] = op.to_bytes(16, 'little')
    struct.pack_into('<Q', h, 64, eof)
    struct.pack_into('<I', h, 156, len(var))
    if mutate:
        mutate(h)
    struct.pack_into('<I', h, 172, LC.crc32c(bytes(h[:172])))
    body = bytes(h) + var
    return body + struct.pack('<I', LC.crc32c(body))


def cid_of(data):
    return hashlib.sha256(data).hexdigest()


def run(*args, env=None, ok=True):
    p = subprocess.run([sys.executable, '-I', SCRIPT, *args], env=env, capture_output=True, text=True, timeout=30)
    if ok:
        assert p.returncode == 0, (args, p.stderr)
        assert not p.stderr, p.stderr
    else:
        assert p.returncode == 1 and not p.stdout and p.stderr.startswith('list_commits: '), \
            (args, p.returncode, p.stdout, p.stderr)
    return p


def local(tmp):
    env = {'HOME': str(tmp), 'TMPDIR': str(tmp), 'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}
    store = tmp / 'store'
    # Real imports, which publish commit objects but no ref.
    printed = set()
    for name in ('twithub.h5', 'h5repack_deflate.h5'):
        p = subprocess.run([H5OBJSTORE, 'import', Path(FIXTURES) / name, store], env=env,
                           capture_output=True, text=True, timeout=60)
        assert p.returncode == 0, p.stderr
        printed.add(p.stdout.strip())
    on_disk = sorted(e.name for e in (store / 'commits').iterdir())
    assert len(printed) == 2 and printed <= set(on_disk), (printed, on_disk)
    expect = ''.join(i + '\n' for i in on_disk)
    for arg in (str(store), str(store) + '/'):
        assert run(arg).stdout == expect
    assert all(re.fullmatch('[0-9a-f]{64}', i) for i in on_disk)

    # Verbose: real commits, full ID, root parent and the logical size of the imported file.
    sizes = {}
    for name in ('twithub.h5', 'h5repack_deflate.h5'):
        sizes[os.path.getsize(Path(FIXTURES) / name)] = name
    rows = [line.split('\t') for line in run(str(store), '--verbose').stdout.splitlines()]
    assert [r[0] for r in rows] == on_disk and all(len(r) == 3 for r in rows), rows
    # Each import stores an empty genesis commit and one child of it that holds the file.
    roots = {r[0] for r in rows if r[1] == '<none>'}
    assert len(roots) == 2 and all(r[2] == '0' for r in rows if r[0] in roots), rows
    kids = [r for r in rows if r[0] not in roots]
    assert len(kids) == 2 and all(r[1] in roots for r in kids), rows
    assert sorted(int(r[2]) for r in kids) == sorted(sizes), (rows, sizes)

    # A child commit with a real parent, written next to the real ones.
    root = sorted(roots)[0]
    child = commit(parent=root, eof=12345, op=7)
    (store / 'commits' / cid_of(child)).write_bytes(child)
    out = run(str(store), '--verbose').stdout.splitlines()
    assert f'{cid_of(child)}\t{root}\t12345' in out and len(out) == 5
    assert run(str(store)).stdout == ''.join(i + '\n' for i in sorted(on_disk + [cid_of(child)]))
    (store / 'commits' / cid_of(child)).unlink()

    # Malformed metadata: no standard output at all, even though earlier commits are fine.
    def bad(data, name=None):
        path = store / 'commits' / (name or cid_of(data))
        path.write_bytes(data)
        run(str(store), '--verbose', ok=False)
        assert run(str(store)).returncode == 0  # The default listing never reads payloads.
        path.unlink()

    good = commit(eof=1)
    bad(good[:-1], cid_of(good))                             # truncated
    bad(good + b'x', cid_of(good + b'x'))                    # trailing byte
    bad(good, sha(99))                                       # content does not hash to its ID
    flipped = bytearray(good)
    flipped[64] ^= 1
    bad(bytes(flipped))                                      # CRC failure
    bad(commit(parent=sha(5), mutate=lambda h: h.__setitem__(slice(16, 48), bytes(32))))  # flag, zero parent
    bad(commit(mutate=lambda h: h.__setitem__(slice(16, 48), bytes.fromhex(sha(5)))))     # parent without flag
    bad(commit(op=0))                                        # zero operation ID
    bad(commit(branch=b'.x'))                                # invalid branch
    bad(commit(branch=b'a/b'))
    bad(commit(mutate=lambda h: h.__setitem__(11, 1)))       # height without a root
    bad(b'')
    run(str(store), '--verbose', ok=True)
    run(str(tmp / 'nostore'), '--verbose', ok=False)

    run(str(tmp / 'absent'), ok=False)
    assert not (tmp / 'absent').exists()
    run(str(store), '--region', 'us-east-1', ok=False)
    run('file:///x', ok=False)
    (store / 'commits' / 'junk').write_text('x')
    run(str(store), ok=False)
    (store / 'commits' / 'junk').unlink()
    (store / 'commits' / sha(10).upper()).write_text('x')
    run(str(store), ok=False)


def s3(tmp):
    bindir = tmp / 'bin'
    bindir.mkdir()
    aws = bindir / 'aws'
    aws.write_text(FAKE_AWS)
    aws.chmod(0o755)
    state, log = tmp / 'state.json', tmp / 'log'
    env = {'PATH': f'{bindir}:/usr/bin:/bin', 'FAKE_AWS_STATE': str(state), 'FAKE_AWS_LOG': str(log),
           'HOME': str(tmp)}

    def key(n):
        return {'Key': 'images/commits/' + sha(n), 'Size': 1}

    def calls():
        out = [json.loads(line) for line in log.read_text().splitlines()] if log.exists() else []
        log.unlink(missing_ok=True)
        return out

    def serve(pages=None, fail=None):
        state.write_text(json.dumps({'pages': pages or {}, 'fail': fail}))

    def opt(c, name):
        return c[c.index(name) + 1] if name in c else None

    # Three pages, unsorted; 5 repeated across a page boundary; a folder marker for commits/ itself.
    serve({'': {'IsTruncated': True, 'NextContinuationToken': 'T1', 'Contents': [key(9), key(2), key(5)]},
           'T1': {'IsTruncated': True, 'NextContinuationToken': 'T2',
                  'Contents': [{'Key': 'images/commits/', 'Size': 0}, key(5), key(7)]},
           'T2': {'IsTruncated': False, 'Contents': [key(1)]}})
    expect = ''.join(sha(n) + '\n' for n in (1, 2, 5, 7, 9))
    for uri in ('s3://bkt/images', 's3://bkt/images/'):
        assert run(uri, '--region', 'eu-west-1', env=env).stdout == expect
        got = calls()
        assert [opt(c, '--continuation-token') for c in got] == [None, 'T1', 'T2'], got
        for c in got:
            assert c[:2] == ['s3api', 'list-objects-v2'] and opt(c, '--bucket') == 'bkt'
            assert opt(c, '--prefix') == 'images/commits/', c
            assert opt(c, '--region') == 'eu-west-1' and '--no-paginate' in c, c
    run('s3://bkt/images', env=env)
    assert opt(calls()[0], '--region') is None

    # Nested prefix; an empty listing with no Contents key, and with a null one.
    serve({'': {'IsTruncated': False, 'KeyCount': 0}})
    assert run('s3://bkt/a/b', env=env).stdout == ''
    assert opt(calls()[0], '--prefix') == 'a/b/commits/'
    serve({'': '{"Contents": null}'})
    assert run('s3://bkt/a', env=env).stdout == ''
    calls()

    # Verbose: GETs are mocked, the default listing makes none.
    def objs(**o):
        return {'images/commits/' + k: v.hex() if isinstance(v, bytes) else v for k, v in o.items()}

    c1 = commit(eof=111)
    c2 = commit(parent=cid_of(c1), eof=222, op=2)
    listing = {'': {'IsTruncated': False, 'Contents': [{'Key': 'images/commits/' + cid_of(c)} for c in (c2, c1)]}}

    def serve_objs(objects, pages=None):
        state.write_text(json.dumps({'pages': pages or listing, 'objects': objects}))

    serve_objs(objs(**{cid_of(c1): c1, cid_of(c2): c2}))
    want = ''.join(f'{i}\t{p}\t{e}\n' for i, p, e in sorted(
        [(cid_of(c1), '<none>', 111), (cid_of(c2), cid_of(c1), 222)]))
    assert run('s3://bkt/images', '--verbose', '--region', 'eu-west-1', env=env).stdout == want
    got = calls()
    gets = [c for c in got if c[1] == 'get-object']
    assert len(gets) == 2 and len(got) == 3, got
    assert sorted(opt(c, '--key') for c in gets) == sorted('images/commits/' + cid_of(c) for c in (c1, c2))
    assert all(opt(c, '--bucket') == 'bkt' and opt(c, '--region') == 'eu-west-1' for c in gets)
    run('s3://bkt/images', env=env)
    assert all(c[1] == 'list-objects-v2' for c in calls())

    # Verbose failures: wrong digest, malformed body, missing object, failed GET. No partial output.
    for objects in ({cid_of(c1): c1, cid_of(c2): c1}, {cid_of(c1): c1, cid_of(c2): c2[:-1]},
                    {cid_of(c1): c1}, {cid_of(c1): c1, cid_of(c2): b''}):
        serve_objs(objs(**objects))
        assert 'list_commits:' in run('s3://bkt/images', '--verbose', env=env, ok=False).stderr
    calls()

    # Errors: nothing on standard output, even after a good first page.
    bad_pages = {
        'foreign key': {'': {'IsTruncated': False, 'Contents': [key(1), {'Key': 'images/commits/x/' + sha(2)}]}},
        'short hex': {'': {'IsTruncated': False, 'Contents': [key(1), {'Key': 'images/commits/' + sha(2)[1:]}]}},
        'upper hex': {'': {'IsTruncated': False, 'Contents': [{'Key': 'images/commits/' + sha(10).upper()}]}},
        'suffix': {'': {'IsTruncated': False, 'Contents': [{'Key': 'images/commits/' + sha(2) + '.tmp'}]}},
        'no token': {'': {'IsTruncated': True, 'Contents': [key(1)]}},
        'not json': {'': 'oops'},
        'bad shape': {'': {'Contents': [{'Size': 1}]}},
        'second page fails': {'': {'IsTruncated': True, 'NextContinuationToken': 'Z', 'Contents': [key(1)]}},
    }
    for case, pages in bad_pages.items():
        serve(pages)
        run('s3://bkt/images', env=env, ok=False)
    calls()
    serve(fail='An error occurred (AccessDenied) when calling the ListObjectsV2 operation')
    assert 'AccessDenied' in run('s3://bkt/images', env=env, ok=False).stderr
    calls()
    # Bad arguments never reach aws.
    for uri in ('s3://bkt', 's3://bkt/', 's3:///x', 's3://BKT/x', 's3://bkt/a/../b', 's3://bkt/a//b', 's3://bkt/a b'):
        run(uri, env=env, ok=False)
    assert calls() == []
    # Missing CLI.
    run('s3://bkt/images', env={'PATH': str(tmp / 'nowhere')}, ok=False)


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as d:
        (Path(d) / 'l').mkdir()
        (Path(d) / 's').mkdir()
        local(Path(d) / 'l')
        s3(Path(d) / 's')
