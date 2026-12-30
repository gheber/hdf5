"""Run installed HDF5 tools against an anonymous loopback snapshot."""
import subprocess
import sys
import tempfile
import threading
from http.server import ThreadingHTTPServer
from pathlib import Path

import h5py
import sweep
from remote_test import Fixture


def test_caches(build, tools, server, uri, config):
    def listing(env):
        server.trace = []
        return subprocess.run([tools / 'h5ls', '-r', uri], env=env, text=True, capture_output=True, timeout=15)

    defaults = sweep.parse_args([])
    assert (defaults.meta_kib, defaults.cache_mib) == (256, 4)
    assert not defaults.adaptive and defaults.windows == list(sweep.DEFAULT_WINDOWS)
    base = sweep.clean_env(HDF5_DRIVER='scoped', HDF5_PLUGIN_PATH=str(build / 'plugin'),
                           HDF5_DRIVER_CONFIG=config, SCOPED_STATS='1')
    for kib, mib in [(None, 4), (8192, 128), (0, 4), (65536, 4)]:
        if kib is None:
            env = base
        else:
            args = sweep.parse_args(['--meta-kib', str(kib), '--cache-mib', str(mib)])
            env = sweep.scoped_env(build / 'plugin', server.server_port, 0, args.cache_mib, args.meta_kib)
        result = listing(env)
        assert result.returncode == 0 and '/values' in result.stdout, result
        stats, bad, _ = sweep.split_stats(result.stderr)
        assert len(stats) == 1 and not bad, result.stderr
        s = stats[0]
        expected = 256 if kib is None else kib
        assert (s['window_kib'], s['cache_mib'], s['meta_kib']) == (0, mib, expected)
        assert s['meta_cache_bytes'] == expected * 1024
        assert not s['adaptive'] and not s['spec_pages'] and not s['peak_window_kib']
        assert all(m == 'GET' and auth is None for m, _, _, auth in server.trace)
        assert s['metadata_gets'] == sum('/nodes/' in p for _, p, _, _ in server.trace)
        assert s['range_gets'] == sum(bool(r) for _, _, r, _ in server.trace)
        if kib is None:
            baseline = s
        else:
            assert s['range_gets'] == baseline['range_gets']
            assert (s['metadata_gets'] > baseline['metadata_gets']) == (kib == 0)

    for mode, expected_kib in [(['--adaptive'], 16), (['--windows', '32'], 32)]:
        args = sweep.parse_args(mode)
        env = sweep.scoped_env(build / 'plugin', server.server_port, args.windows[0], args.cache_mib,
                               args.meta_kib, args.adaptive)
        result = listing(env)
        assert result.returncode == 0 and '/values' in result.stdout, result
        stats, bad, _ = sweep.split_stats(result.stderr)
        assert len(stats) == 1 and not bad, result.stderr
        s = stats[0]
        assert s['adaptive'] == args.adaptive and s['window_kib'] == args.windows[0]
        assert s['peak_window_kib'] == expected_kib and s['spec_pages'] > 0
        assert all(m == 'GET' and auth is None for m, _, _, auth in server.trace)
        first = next(r for _, _, r, _ in server.trace if r)
        start, end = map(int, first.removeprefix('bytes=').split('-'))
        assert end - start + 1 == expected_kib * 1024, first
    for value in ('', '-1', '2', '01', 'true'):
        assert listing(dict(base, SCOPED_ADAPTIVE=value)).returncode > 0 and not server.trace, value
    conflict = dict(base, SCOPED_ADAPTIVE='1', SCOPED_WINDOW_KIB='16')
    assert listing(conflict).returncode > 0 and not server.trace
    print('PASS demand, fixed and adaptive first ranges, invalid settings and window conflict')

    legacy = dict(base, HDF5_DRIVER_CONFIG=config + ';meta_bytes=1025')
    result = listing(legacy)
    assert result.returncode == 0 and sweep.split_stats(result.stderr)[0][0]['meta_cache_bytes'] == 1025
    for value in ('', '-1', '65537', '01', '1x'):
        assert listing(dict(base, SCOPED_META_KIB=value)).returncode > 0 and not server.trace, value
    assert listing(dict(legacy, SCOPED_META_KIB='256')).returncode > 0 and not server.trace
    print('PASS mapping and payload settings, defaults, disabled mapping cache, bounds and conflicts')


def test(build, tools, tmp, server):
    image = tmp / 'fixture.h5'
    with h5py.File(image, 'w') as f:
        f['values'] = range(8192)
    root = subprocess.check_output([build / 'remote/scoped', tmp, 'write', '-', '0'],
                                   input=image.read_bytes()).decode().strip()
    lineage = tmp / 'lineage'
    prefix = '/fixture/test/lineage/'
    server.objects = {prefix + str(p.relative_to(lineage)): p for p in lineage.rglob('*') if p.is_file()}
    server.fault = None
    uri = 'scoped://fixture/us-east-1/test/lineage/' + root
    config = f'loopback-port={server.server_port}'
    env = dict(HDF5_PLUGIN_PATH=str(build / 'plugin'), HDF5_DRIVER='scoped',
               HDF5_DRIVER_CONFIG=config, HDF5_SCOPED_STATS='1', AWS_EC2_METADATA_DISABLED='true')
    empty = tmp / 'no-plugin'
    empty.mkdir()
    server.trace = []
    for tool in ('h5ls', 'h5stat', 'h5dump'):
        result = subprocess.run(sweep.tool_command(tools, tool, uri, []), env=dict(env, HDF5_PLUGIN_PATH=str(empty)),
                                text=True, capture_output=True, timeout=15)
        assert sweep.missing_plugin_error(result.returncode, result.stdout, result.stderr), result
        assert not server.trace, server.trace
        print('PASS', tool, 'missing plugin')
    for tool, args, expected in [('h5ls', ['-r'], '/values'), ('h5stat', [], 'Dataset'),
                                 ('h5dump', ['-pBH'], 'values'),
                                 ('h5dump', ['-d', '/values', '-s', '4095', '-c', '3'], '4095, 4096, 4097')]:
        for flags in ([], ['--vfd-name=scoped', '--vfd-info=' + config]):
            server.trace = []
            result = subprocess.run([tools / tool, *args, *flags, uri], env=env, text=True,
                                    capture_output=True, timeout=15)
            assert result.returncode == 0 and expected in result.stdout, (tool, flags, result)
            assert server.trace[0] == ('GET', prefix + 'nodes/' + root, None, None)
            assert all(m in ('GET', 'HEAD') and auth is None for m, _, _, auth in server.trace)
            assert any(r for _, _, r, _ in server.trace)
            assert not any(m == 'HEAD' and '/packs/' in p for m, p, _, _ in server.trace), server.trace
            print('PASS', tool, *args, *flags)
    test_caches(build, tools, server, uri, config)


if __name__ == '__main__':
    build, tools = (Path(p).resolve() for p in sys.argv[1:])
    with tempfile.TemporaryDirectory(dir=build) as tmp, ThreadingHTTPServer(('127.0.0.1', 0), Fixture) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            test(build, tools, Path(tmp), server)
        finally:
            server.shutdown()
            thread.join()
