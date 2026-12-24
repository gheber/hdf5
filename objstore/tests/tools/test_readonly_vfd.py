"""Read an imported commit through the dynamic plug-in, not through export."""

import difflib
from http.server import HTTPServer
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading

from test_h5objstore import S3


class ReadS3(S3):
    def log_request(self, *args):
        super().log_request(*args)
        self.server.methods.append(self.command)


def snapshot(root):
    # Include directory entries and file metadata, but not access times.
    return {p.relative_to(root): (p.stat().st_mode, p.stat().st_mtime_ns,
                                  p.stat().st_ctime_ns, p.read_bytes() if p.is_file() else None)
            for p in root.rglob('*')}


def compare_tools(run, tools, fixture, store, config):
    h5dump, h5stat = tools
    options = ['--vfd-name=objstore', '--vfd-info=' + config]
    for tool, args, header, marker in (
            (h5dump, ['-H'], 'HDF5 "{}" {{', 'DATASET "dset1.1.1"'),
            (h5dump, ['-d', '/g1/g1.1/dset1.1.1', '-s', '2,3', '-c', '2,3'],
             'HDF5 "{}" {{', '(3,3): 9, 12, 15'),
            (h5stat, [], 'Filename: {}', '# of unique datasets: 4')):
        plain, plain_err = run(tool, *args, fixture)
        pinned, pinned_err = run(tool, *options, *args, store)
        assert not plain_err and not pinned_err, (plain_err, pinned_err)
        plain_head, _, plain_body = plain.partition('\n')
        pinned_head, _, pinned_body = pinned.partition('\n')
        assert plain_head == header.format(fixture), plain_head
        assert pinned_head == header.format(store), pinned_head
        assert marker in plain_body, (args, plain_body)
        assert pinned_body == plain_body, ''.join(difflib.unified_diff(
            plain_body.splitlines(True), pinned_body.splitlines(True), 'original', 'objstore'))


def exercise(tmp, cli, plugins, fixture, mode, tools, server=None):
    env = {'HOME': str(tmp), 'TMPDIR': str(tmp), 'LC_ALL': 'C',
           'AWS_EC2_METADATA_DISABLED': 'true', 'HDF5_PLUGIN_PATH': plugins,
           'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}

    def run(*args, error=None):
        p = subprocess.run(args, cwd=tmp, env=env, timeout=10, capture_output=True, text=True)
        assert p.returncode == (1 if error else 0), (args, p.returncode, p.stdout, p.stderr)
        if error:
            assert error in p.stderr, (args, p.stderr)
            assert not re.search(r'^\s*(GROUP|DATASET) ', p.stdout, re.M), (args, p.stdout)
        return p.stdout, p.stderr

    store = tmp / 'store'
    setup = []
    if server:
        store = 's3://test-bucket/images'
        setup = ['--region', 'us-east-2', '--loopback-port', str(server.server_port)]
    if mode == 'api':
        fixture, second_fixture = tmp / 'first.h5', tmp / 'second.h5'
        run(tools[0], '--make-fixtures', fixture, second_fixture)

    def import_commit(image):
        commit = run(cli, 'import', image, store, *setup)[0].strip()
        assert re.fullmatch(r'[0-9a-f]{64}', commit), commit
        return commit

    tip = import_commit(fixture)
    config = 'commit=' + tip
    if mode == 'api':
        second_tip = import_commit(second_fixture)
        assert second_tip != tip, tip
    if server:
        config += f';region=us-east-2;loopback-port={server.server_port}'
        assert server.puts and not server.unexpected, (server.puts, server.unexpected)
        objects = server.objects.copy()
        server.puts.clear()
        server.reads.clear()
        server.methods.clear()
    else:
        # Prepare a lock-free store. An ordinary local store open would recreate this file.
        (store / '.lock').unlink()
    before = snapshot(tmp)

    if mode == 'api':
        _, err = run(tools[0], store, config, 'commit=' + second_tip)
        assert 'objstore requires a name, read-only access without SWMR' in err, err
    else:
        compare_tools(run, tools, fixture, store, config)

    if server:
        assert '/test-bucket/images/commits/' + tip in server.reads, server.reads
        assert any('/packs/' in path for path in server.reads), server.reads
        assert set(server.methods) <= {'GET', 'HEAD'}, server.methods
        assert not server.puts and not server.unexpected, (server.puts, server.unexpected)
        assert server.objects == objects, 'reading changed S3 objects'
    elif mode == 'local':
        def bad(location, info, error):
            run(tools[0], '--enable-error-stack=2', '--vfd-name=objstore',
                '--vfd-info=' + info, '-H', location, error=error)

        bad(store, 'region=us-east-2', 'commit is required')
        bad(store, 'commit=invalid', 'expected a nonzero lowercase 64-digit commit ID')
        bad(store, 'commit=' + '0' * 64, 'expected a nonzero lowercase 64-digit commit ID')
        missing_id = 'f' * 64
        bad(store, 'commit=' + missing_id, missing_id + ': No such file or directory')
        absent = tmp / 'missing' / 'store'
        bad(absent, config, str(absent) + ': No such file or directory')
        assert not absent.parent.exists()
        assert snapshot(tmp) == before, 'reading or failed open changed the local store'

        # The fixture occupies one page. Flip a payload byte without changing its length.
        pack, = (store / 'packs').iterdir()
        content = pack.read_bytes()
        pack.write_bytes(content[:-1] + bytes([content[-1] ^ 1]))
        before = snapshot(tmp)
        bad(store, config, 'pack page checksum mismatch')
    assert snapshot(tmp) == before, 'reader created a path or changed existing files'


def main(cli, plugins, fixture, mode, *tools):
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        if mode != 'loopback':
            exercise(tmp, cli, plugins, fixture, mode, tools)
            return
        with HTTPServer(('127.0.0.1', 0), ReadS3) as http:
            http.objects = {}
            http.puts, http.reads, http.unexpected, http.methods = [], [], [], []
            thread = threading.Thread(target=http.serve_forever)
            thread.start()
            try:
                exercise(tmp, cli, plugins, fixture, mode, tools, http)
            finally:
                http.shutdown()
                thread.join()


if __name__ == '__main__':
    main(*sys.argv[1:])
