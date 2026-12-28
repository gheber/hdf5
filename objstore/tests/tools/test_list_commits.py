"""Test tools/list_commits.py: a real local `h5objstore import` store and S3 through a fake `aws`.

No AWS account or network is used. The fake `aws` is a script first on PATH that serves
list-objects-v2 pages from a JSON file and records every command line.
"""

import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

H5OBJSTORE, SCRIPT, FIXTURES = sys.argv[1:4]

FAKE_AWS = r'''#!/usr/bin/env python3
import json, os, sys
state = json.load(open(os.environ['FAKE_AWS_STATE']))
with open(os.environ['FAKE_AWS_LOG'], 'a') as f:
    f.write(json.dumps(sys.argv[1:]) + '\n')
if state.get('fail'):
    sys.stderr.write(state['fail'] + '\n')
    sys.exit(254)
a = sys.argv[1:]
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
