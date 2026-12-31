"""Count node PUTs of objperf's opt-in map geometry options against the loopback S3 store.

The default (4 KiB pages, fixed map) must keep its node PUT counts. Every run must still verify
the published snapshot by reading all elements back through the verified reader.
"""

from collections import Counter
import datetime
import json
import os
import subprocess
import sys
import tempfile
import threading
from http.server import ThreadingHTTPServer

from test_objperf_writer_s3 import WriterS3, BUCKET, REGION, SLOTS

# Measured node PUTs and publish requests for write/update/commit (4 MiB dataset, 4 KiB edit).
BUNDLE = ('--map=bundle',)
# The identical close-time superblock write reuses staged page zero. Hybrid can now
# promote the first 256 pages to an extent instead of writing a separate leaf.
CASES = {
    (): ((6, 2, 2), (19, 17, 17)),
    BUNDLE: ((1, 1, 1), (9, 10, 10)),
    ('--map=hybrid',): ((2, 2, 2), (10, 19, 19)),
    ('--page-log2=15',): ((1, 1, 1), (9, 10, 10)),
}
# Measured pack PUT bytes of the 4 KiB update, setup excluded.
PACK_BYTES = {(): 8264, ('--map=hybrid',): 8264, ('--page-log2=15',): 32836}
# Rejected before any directory, journal or network use.
REFUSED = (('--page-log2=4',), ('--page-log2=11',), ('--page-log2=17',), ('--page-log2=x',),
           ('--map=hybrid', '--page-log2=13'), ('--map=hybrid', '--page-log2=16'), ('--map=other',),
           ('--map=bundle', '--page-log2=13'), ('--map=bundle', '--elements=1048577'),
           ('--map=bundle', '--map=fixed'), ('--map=bundle', '--map=bundle'),
           ('--map=hybrid', '--map=fixed'), ('--page-log2=13', '--page-log2=13'))


def slot_puts(trace):
    return [i for i, r in enumerate(trace) if r.method == 'PUT' and f'/{SLOTS}' in r.path]


class BundleS3(WriterS3):
    def reply(self, status, data=b'', interval=None):
        # Damage only the new map's readback, not the seed or inherited data.
        if self.command == 'GET' and self.server.damage in ('seed', 'final', 'tip'):
            with self.server.lock:
                trace = self.server.trace
                slots = slot_puts(trace)
                if len(slots) == 4:
                    maps = [r.path for r in trace if r.method == 'PUT' and '/nodes/' in r.path]
                    target = {'seed': maps[-2], 'final': maps[-1], 'tip': trace[slots[-1]].path}
                    if self.path == target[self.server.damage]:
                        if self.server.damage == 'tip':
                            data = self.server.objects[trace[slots[-2]].path]
                        else:
                            data = data[:-1] + bytes([data[-1] ^ 1])
                        self.server.damaged = self.path
        if self.server.damage == 'creation' and self.command == 'GET' and data.startswith(b'OSBNDL01'):
            with self.server.lock:
                trace = self.server.trace
                slots = slot_puts(trace)
                if len(slots) == 3 and any(r.method == 'PUT' and r.path == self.path
                                           for r in trace[slots[-1] + 1:]):
                    data = data[:-1] + bytes([data[-1] ^ 1])
                    self.server.damaged = self.path
        super().reply(status, data, interval)


def main(objperf):
    objperf = os.path.abspath(objperf)
    with tempfile.TemporaryDirectory() as d, ThreadingHTTPServer(('127.0.0.1', 0), BundleS3) as server:
        server.damage, server.damaged = False, None
        env = {'HOME': d, 'TMPDIR': d, 'LC_ALL': 'C', 'AWS_EC2_METADATA_DISABLED': 'true',
               'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}
        server.lock = threading.Lock()
        server.trace, server.unexpected, server.objects = [], [], {}
        server.puts, server.reads, server.active, server.peak = [], [], 0, 0
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        port = f'--s3-loopback-port={server.server_port}'

        def run(*args, expect=0):
            p = subprocess.run([objperf, *args], cwd=d, env=env, capture_output=True, text=True, timeout=120)
            assert p.returncode == expect, p
            return p

        try:
            for bad in REFUSED:
                run('--mode=write', '--store=refused', '--format=jsonl', '--s3-bucket=' + BUCKET,
                    '--s3-region=' + REGION, port, *bad, expect=2)
            # Not anonymous loopback: no port is refused. Only the qualified live cases reach the
            # live S3 gates, which then refuse them without authorization.
            for bad in (('--page-log2=13',), ('--page-log2=16',), ('--map=bundle', '--page-log2=12'), ('--map=fixed',),
                        ('--map=hybrid', '--page-log2=15')):
                run('--mode=write', '--store=refused', '--format=jsonl', *bad, expect=2)
                p = run('--mode=write', '--store=refused', '--format=jsonl', '--s3-bucket=gheber-hdf5-objstore-test',
                        '--s3-region=us-east-2', *bad, expect=2)
                assert '--map and --page-log2 need --s3-loopback-port' in p.stderr, p
            for ok in (BUNDLE, ('--page-log2=15',), ('--map=hybrid',)):
                p = run('--mode=write', '--store=refused', '--format=jsonl', '--s3-bucket=gheber-hdf5-objstore-test',
                        '--s3-region=us-east-2', *ok, expect=2)
                assert 'S3 needs' in p.stderr, p
            # Offline preflight of live S3 with each qualified option. Nothing is created or sent.
            soon = (datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(days=1)).strftime('%Y-%m-%dT%H:%M:%SZ')
            live = ['--s3-bucket=gheber-hdf5-objstore-test', '--s3-region=us-east-2', '--allow-live-s3-write',
                    '--retain-s3-objects', '--read-usd-per-1000=0.0004', '--put-usd-per-1000=0.005',
                    '--campaign-remaining-usd=10', '--cleanup-scheduled-by=' + soon, '--transfer-usd-per-gb=0.09',
                    '--storage-usd-per-gb-month=0.023', '--reserve-usd=1', '--preflight-only']
            for opts in (BUNDLE, ('--map=hybrid',), ('--page-log2=15',)):
                for mode in ('write', 'update', 'commit'):
                    p = run(f'--mode={mode}', '--store=refused', '--format=jsonl', *live, *opts)
                    assert json.loads(p.stdout)['preflight'] == 'ok' and json.loads(p.stdout)['s3_loopback'] is False, p
                    # Every existing live protection still applies.
                    for gone in ('--allow-live-s3-write', '--retain-s3-objects', '--cleanup-scheduled-by=' + soon,
                                 '--campaign-remaining-usd=10', '--read-usd-per-1000=0.0004',
                                 '--put-usd-per-1000=0.005', '--reserve-usd=1'):
                        run(f'--mode={mode}', '--store=refused', '--format=jsonl',
                            *[a for a in live if a != gone], *opts, expect=2)
                run('--mode=write', '--store=refused', '--format=jsonl', *live, *opts, '--campaign-remaining-usd=1.005', expect=2)
                run('--mode=write', '--store=refused', '--format=jsonl', *live, *opts, '--max-s3-requests=100000', expect=2)
                run('--mode=write', '--store=refused', '--format=jsonl', *live, *opts, '--s3-loopback-port=1', expect=2)
                run('--mode=write', '--store=refused', *live, *opts, expect=2)  # not JSONL
                run('--mode=append', '--store=refused', '--format=jsonl', *live, *opts, expect=2)
                run('--mode=update', '--store=refused', '--format=jsonl', *live, *opts, '--updates=2', expect=2)
                for size in ('--elements=1048577', '--elements=4194304', '--elements=65536', '--update-elements=64'):
                    p = run('--mode=write', '--store=refused', '--format=jsonl', *live, *opts, size, expect=2)
                    assert 'live S3 accepts only' in p.stderr, p
                # Repeats, the other option, and unqualified values are refused.
                run('--mode=write', '--store=refused', '--format=jsonl', *live, *opts, *opts, expect=2)
            for bad in (('--map=hybrid', '--page-log2=12'), ('--map=hybrid', '--page-log2=15'), ('--map=fixed',),
                        ('--map=bundle', '--page-log2=12'), ('--page-log2=12',), ('--page-log2=13',), ('--page-log2=14',),
                        ('--page-log2=16',), ('--map=hybrid', '--map=hybrid')):
                p = run('--mode=write', '--store=refused', '--format=jsonl', *live, *bad, expect=2)
                assert '--map and --page-log2 need --s3-loopback-port' in p.stderr, p
            assert not os.path.exists(os.path.join(d, 'refused')) and not server.trace and not server.objects
            workload = ('--format=jsonl', '--s3-bucket=' + BUCKET, '--s3-region=' + REGION, port,
                        '--elements=1048576', '--update-elements=1024')
            fixed_pack = {}
            for opts, (expected, totals) in CASES.items():
                for mode, want in zip(('write', 'update', 'commit'), expected):
                    with server.lock:
                        server.trace.clear()
                    name = '_'.join((mode, *[o.strip('-').replace('=', '') for o in opts]))
                    p = run(f'--mode={mode}', f'--store={name}', *workload, *opts)
                    rows = [json.loads(line) for line in p.stdout.splitlines()]
                    verified = [r for r in rows if r['record'] == 'verified']
                    versions = 1 if mode == 'write' else 2
                    assert [v['version'] for v in verified] == list(range(versions)), rows
                    assert all(v['ok'] is True and v['elements'] == 1048576 for v in verified), rows
                    assert len({v['commit'] for v in verified}) == versions, rows
                    assert not server.unexpected, server.unexpected
                    slots = slot_puts(server.trace)
                    assert len(slots) == versions + 2, slots
                    kind = lambda r: r.path.split('/')[-2]
                    measured = server.trace[slots[-2] + 1:slots[-1] + 1]
                    puts = Counter(kind(r) for r in measured if r.method == 'PUT')
                    assert puts['nodes'] == want, (opts, mode, puts, want)
                    # The publication phase runs from the prepare boundary to the final slot PUT.
                    tx = next(r for r in rows if r['record'] == 'transaction')
                    assert tx['commit'] == verified[-1]['commit'], rows
                    assert tx['http']['requests'] == len(server.trace)
                    assert tx['http']['phases']['setup']['requests'] == slots[-2] + 1
                    split = slots[-2] + 1 + tx['http']['phases']['prepare']['requests']
                    publication = server.trace[split:slots[-1] + 1]
                    assert len(publication) == totals[('write', 'update', 'commit').index(mode)], (
                        opts, mode, len(publication))
                    assert len(publication) == tx['http']['phases']['publish']['requests']
                    # Each publication node PUT is followed by a GET of the same key before the slot PUT.
                    node_puts = [i for i, r in enumerate(publication) if r.method == 'PUT' and kind(r) == 'nodes']
                    assert len(node_puts) == want, name
                    for i in node_puts:
                        put = publication[i]
                        assert any(g.method == 'GET' and g.path == put.path and not g.ranged and g.received == put.sent
                                   for g in publication[i + 1:-1]), put
                    # Prepare uploads and reads back one pack. Publish must not restage page zero.
                    assert puts['packs'] == 1, (name, puts)
                    prepare = server.trace[slots[-2] + 1:split]
                    pack_index, = [i for i, r in enumerate(prepare) if r.method == 'PUT' and kind(r) == 'packs']
                    put = prepare[pack_index]
                    pack = put.sent
                    assert any(g.method == 'GET' and g.path == put.path and not g.ranged and g.received == pack
                               for g in prepare[pack_index + 1:]), put
                    nodes = sum(publication[i].sent for i in node_puts)
                    print(name, 'publish', len(publication), 'whole', len(server.trace), 'node B', nodes, 'pack B', pack)
                    if not opts:
                        fixed_pack[mode] = pack
                    if opts == BUNDLE:
                        verify = server.trace[slots[-1] + 1:]
                        assert verify[0].path.endswith('/_reserved') and verify[0].method == 'GET'
                        assert all(r.method in ('GET', 'HEAD') for r in verify)
                        assert int(p.stderr.split('read-only process pid=')[1].split()[0]) != rows[0]['metadata']['pid']
                        assert [r.path.split('/')[-1] for r in verify if '/commits/' in r.path and r.method == 'GET'] == [
                            v['commit'] for v in verified]
                        assert [r.path.split('/')[-1] for r in verify if SLOTS in r.path] == [
                            str(i) for i in range(1, len(slots) + 2)]
                        for report, trace in ((tx['http'], server.trace), (tx['http']['phases']['verify'], verify)):
                            assert report['requests'] == len(trace)
                            assert report['response_body_bytes'] == sum(r.received for r in trace)
                            assert report['request_body_bytes'] == sum(r.sent for r in trace)
                        if mode == 'update':
                            cap = len(server.trace) - 1
                        assert pack == fixed_pack[mode] > 0, (name, pack, fixed_pack)
                        maps = [r.path for r in server.trace if r.method == 'PUT' and kind(r) == 'nodes']
                        assert all(server.objects[path].startswith(b'OSBNDL01') for path in maps)
                        reads = {r.path for r in server.trace[slots[-1] + 1:]
                                 if r.method == 'GET' and kind(r) == 'nodes'}
                        assert len(reads) == versions and reads == set(maps[-versions:]), reads
                    elif mode == 'update':
                        assert pack == PACK_BYTES[opts], (opts, pack)

            for fault in ('seed', 'final', 'tip', 'cap'):
                with server.lock:
                    server.trace.clear()
                    server.damage, server.damaged = fault, None
                extra = [f'--max-s3-requests={cap}'] if fault == 'cap' else []
                p = run('--mode=update', '--store=' + fault, *workload, *BUNDLE, *extra, expect=1)
                assert 'fresh-process bundle verification failed' in p.stderr, p
                assert len(slot_puts(server.trace)) == 4 and not server.unexpected
                assert len(server.trace) == cap if fault == 'cap' else server.damaged
                assert [json.loads(line)['record'] for line in p.stdout.splitlines()] == ['run'], p
            with server.lock:
                server.trace.clear()
                server.damage, server.damaged = 'creation', None
            p = run('--mode=update', '--store=damaged', *workload, *BUNDLE, expect=1)
            assert server.damaged and not server.unexpected, (server.trace, server.unexpected)
            assert len(slot_puts(server.trace)) == 3, server.trace  # genesis, base and seed only
            assert not any(json.loads(line)['record'] in ('transaction', 'verified', 'summary')
                           for line in p.stdout.splitlines()), p
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main(*sys.argv[1:])
