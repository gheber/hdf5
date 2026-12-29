"""Compare objperf JSONL samples to anonymous loopback traffic, not VFD debug output."""

from collections import Counter
import json
import math
import os
import subprocess
import sys
import tempfile
import threading

from test_h5objstore import conventional_tip
from test_readonly_vfd import loopback_server


def check_http(sample, requests, ledger, limit, rate):
    http = sample['http']
    objects = Counter(path.split('/')[-2] for _, path, _ in requests)
    assert set(objects) == {'commits', 'nodes', 'packs'}, requests
    assert http['objects'] == dict(commit=objects['commits'], node=objects['nodes'], pack=objects['packs'],
                                   ref=0, slot=0, external=0, other=0), (http, requests)
    assert http['requests'] == len(requests) == ledger['HEAD'] + ledger['GET'], (http, ledger)
    assert http['head'] == ledger['HEAD'] > 0 and http['get'] == ledger['GET'] > 0, (http, ledger)
    ranged = sum(method == 'GET' and interval is not None for method, _, interval in requests)
    assert http['ranged_get'] == ranged > 0, (http, requests)
    assert http['response_body_bytes'] == ledger['body'] > 0, (http, ledger)
    assert http['request_body_bytes'] == http['put'] == http['retries'] == 0, http
    assert http['cache_hits'] > 0 and http['cache_misses'] > 0, http
    counters = sample['counters']
    for key in ('requests', 'retries', 'cache_hits', 'cache_misses'):
        assert counters[key] == http[key], sample
    assert counters['bytes_read'] == ledger['body'] and counters['bytes_written'] == 0, sample

    phases = http['phases']
    assert set(phases) == {'open', 'read', 'close'}, phases
    assert phases['open']['objects']['commit'] == objects['commits'], phases
    assert phases['read']['objects']['pack'] > 0 and phases['close']['requests'] == 0, phases
    for key in ('requests', 'head', 'get', 'put', 'ranged_get', 'retries', 'request_body_bytes',
                'response_body_bytes', 'acquire_total_ns', 'stream_total_ns', 'ttfb_samples',
                'busy_ns', 'overlap_ns', 'cache_hits', 'cache_misses'):
        assert http[key] == sum(p[key] for p in phases.values()), (key, http)
    for kind, count in http['objects'].items():
        assert count == sum(p['objects'][kind] for p in phases.values()), (kind, http)
    assert http['ttfb_total_ns'] == sum(p['ttfb_total_ns'] or 0 for p in phases.values()), http
    assert http['peak_in_flight'] == max(p['peak_in_flight'] for p in phases.values()) == limit, http
    assert phases['open']['peak_in_flight'] == limit, phases
    for row in (http, *phases.values()):
        assert row['ttfb_samples'] == row['requests'], row
        if row['requests']:
            assert row['ttfb_total_ns'] > 0 and row['stream_total_ns'] > 0 and row['busy_ns'] > 0, row
        else:
            assert row['ttfb_total_ns'] is None and row['peak_in_flight'] == row['busy_ns'] == 0, row
        assert 0 <= row['overlap_ns'] <= row['busy_ns'], row
        assert (row['overlap_ns'] > 0) == (row['peak_in_flight'] > 1), row
        cost = row['estimated_request_usd']
        if rate is None:
            assert cost is None, row
        else:
            assert math.isclose(cost, row['requests'] * rate / 1000), row
    if rate is not None:
        total = sum(p['estimated_request_usd'] for p in phases.values())
        assert math.isclose(total, len(requests) * rate / 1000), http


def main(objperf, cli, plugins, fixture):
    with tempfile.TemporaryDirectory() as tmp, loopback_server() as server:
        env = {'HOME': tmp, 'TMPDIR': tmp, 'LC_ALL': 'C', 'AWS_EC2_METADATA_DISABLED': 'true',
               'HDF5_PLUGIN_PATH': plugins, 'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}

        def run(*args):
            p = subprocess.run(args, cwd=tmp, env=env, capture_output=True, text=True, timeout=15)
            assert p.returncode == 0, p
            return p.stdout.strip()

        store = 's3://test-bucket/images'
        port = str(server.server_port)
        tip = run(cli, 'import', fixture, store, '--region', 'us-east-2', '--loopback-port', port)
        # Conventional mapping keeps payload and checksum in separate range requests.
        info = f'commit={conventional_tip(server, tip)};region=us-east-2;loopback-port={port};validation=strict'
        server.puts.clear()
        for limit, rate in ((1, None), (2, 0.25)):
            # Hold the first page and its CRC until both arrive, before sending either response.
            pair = [('GET', 'bytes=64-65599'), ('GET', 'bytes=131136-131139')]
            barrier = threading.Barrier(2, timeout=5 if limit == 2 else 0.5)
            with server.lock:
                server.requests.clear()
                server.ledger.clear()
                server.pack_trace.clear()
                server.pair = pair, barrier
            prices = [] if rate is None else [f'--read-usd-per-1000={rate}']
            output = run(objperf, '--format=jsonl', '--repeats=1', '--dataset=/DS_chunked_layout_4',
                         '--start=99', '--rows=1', '--blocks=1', '--a-vfd=objstore', '--a-file=' + store,
                         f'--a-info={info};concurrency={limit}', '--b-vfd=sec2', '--b-file=' + fixture, *prices)
            with server.lock:
                requests, ledger = server.requests.copy(), server.ledger.copy()
                arrivals = [r for _, r in server.pack_trace if r in pair]
            assert sorted(arrivals) == sorted(pair) and barrier.broken == (limit == 1), (limit, requests)
            assert not server.puts and not server.unexpected, (server.puts, server.unexpected)
            rows = [json.loads(line) for line in output.splitlines()]
            remote, local = [r for r in rows if r['record'] == 'sample']
            assert remote['verified'] and local['verified'], rows
            assert remote['vfd'] == 'objstore' and local['vfd'] == 'sec2' and local['http'] is None, rows
            check_http(remote, requests, ledger, limit, rate)


if __name__ == '__main__':
    main(*sys.argv[1:])
