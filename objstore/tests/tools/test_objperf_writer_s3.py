"""Check objperf's S3 writer against an anonymous, create-only loopback store."""

from collections import Counter, namedtuple
import datetime
import hashlib
from http.server import ThreadingHTTPServer
import json
import math
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile
import threading

from test_h5objstore import S3
import test_objperf as cli


BUCKET = 'test-bucket'
REGION = 'us-east-2'
ELEMENTS = 32768
WIDTH = 16
SLOTS = 'lineage/slots/main/'
Request = namedtuple('Request', 'method path ranged sent received')


class WriterS3(S3):
    # Reuse the import emulator's If-None-Match enforcement and range handling.
    def reply(self, status, data=b'', interval=None):
        if status == 404:
            # A generic HTTP 404 is not evidence that the next slot is free.
            data = b'<Error><Code>NoSuchKey</Code></Error>'
        with self.server.lock:
            sent = int(self.headers.get('Content-Length', 0))
            received = 0 if self.command == 'HEAD' else len(data)
            self.server.trace.append(Request(self.command, self.path, 'Range' in self.headers, sent, received))
        super().reply(status, data, interval)

    def log_request(self, code, size='-'):
        if ('Authorization' in self.headers or 'X-Amz-Security-Token' in self.headers or
                self.headers.get('Host') != f'127.0.0.1:{self.server.server_port}' or
                not (code in (200, 206) or (code == 404 and f'/{SLOTS}' in self.path) or
                     (code == 412 and self.command == 'PUT' and f'/{SLOTS}' not in self.path))):
            with self.server.lock:
                self.server.unexpected.append((self.command, self.path, code))

    def end_headers(self):
        if self.command == 'PUT':
            self.send_header('ETag', '"loopback"')
        super().end_headers()


def check_gates(run, server, tmp, port):
    bucket, region = '--s3-bucket=' + BUCKET, '--s3-region=' + REGION
    target = [bucket, region]
    loopback = [*target, port]
    allow, retain = '--allow-live-s3-write', '--retain-s3-objects'
    # Never supply both live acknowledgements without an explicit loopback port.
    for args in (target, [*target, allow], [*target, retain], [*loopback, allow], [*loopback, retain],
                 [*loopback, allow, retain], [*loopback, port], [*loopback, bucket], [bucket, port],
                 [region, port], ['--s3-bucket=bad/name', region, port], [bucket, '--s3-region=-bad', port],
                 [*loopback, '--updates=1']):
        run('--mode=write', '--store=refused', '--format=jsonl', *args, expect=2, error='S3 needs')
    # Live gates are checked before any directory or network use. Each refusal must be exit 2.
    soon = (datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(days=1)).strftime('%Y-%m-%dT%H:%M:%SZ')
    late = (datetime.datetime.now(datetime.timezone.utc) + datetime.timedelta(days=8)).strftime('%Y-%m-%dT%H:%M:%SZ')
    past = '2020-01-01T00:00:00Z'
    live_bucket = '--s3-bucket=gheber-hdf5-objstore-test'
    live_region = '--s3-region=us-east-2'
    base = [allow, retain, '--read-usd-per-1000=0.0004', '--put-usd-per-1000=0.005', '--campaign-remaining-usd=10',
            '--cleanup-scheduled-by=' + soon,
            '--transfer-usd-per-gb=0.09', '--storage-usd-per-gb-month=0.023', '--reserve-usd=1']
    for args in ([bucket, region, *base], [live_bucket, '--s3-region=us-east-1', *base],
                 [live_bucket, live_region, allow, retain],  # no cleanup, prices or budget
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--cleanup')], '--cleanup-scheduled-by=' + late],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--cleanup')], '--cleanup-scheduled-by=' + past],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--cleanup')], '--cleanup-scheduled-by=tomorrow'],
                 [live_bucket, live_region, *base, '--campaign-remaining-usd=0.0001'],  # duplicate option
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--campaign')], '--campaign-remaining-usd=1.005'],  # insufficient
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--transfer')]],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--storage')]],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--reserve')]],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--reserve')], '--reserve-usd=nan'],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--reserve')], '--reserve-usd=0'],
                 [live_bucket, live_region, *[a for a in base if not a.startswith('--campaign')], '--campaign-remaining-usd=11'],
                 [live_bucket, live_region, *base, '--max-s3-requests=100000'] ):
        p = run('--mode=write', '--store=refused', '--format=jsonl', *args, '--preflight-only', expect=2)
    # Loopback must not carry live-only options.
    run('--mode=write', '--store=refused', '--format=jsonl', *loopback, '--cleanup-scheduled-by=' + soon,
        expect=2, error='S3 needs')
    p = run('--mode=write', '--store=refused', '--format=jsonl', live_bucket, live_region, *base, '--preflight-only')
    assert json.loads(p.stdout)['preflight'] == 'ok' and not (tmp / 'refused').exists()
    assert not server.trace
    for mode in ('append', 'history', 'mixed'):
        run('--mode=' + mode, '--store=refused', '--format=jsonl', *loopback, expect=2, error='S3 needs')
    for mode in ('update', 'commit'):
        run('--mode=' + mode, '--store=refused', '--format=jsonl', *loopback, '--updates=2',
            expect=2, error='S3 needs')
    for bad in ('0', '65536', 'abc'):
        run('--mode=write', '--store=refused', '--format=jsonl', *target, '--s3-loopback-port=' + bad,
            expect=2, error='--s3-loopback-port=1..65535')
    run('--mode=write', '--store=refused', *loopback, expect=2, error='S3 needs')
    run('--mode=write', '--store=s3://test-bucket/path', '--format=jsonl', *loopback,
        expect=2, error='--store=NEW_LOCAL_DIR')
    run('--mode=write', '--store=.', '--format=jsonl', *loopback,
        expect=1, error='refusing to reuse existing directory')
    assert not (tmp / 'refused').exists() and not server.trace and not server.unexpected, server.trace


def check_http(row, trace, read_rate, put_rate):
    methods = Counter(r.method for r in trace)
    kinds = Counter('other' if r.path.endswith('/_reserved') else 'slot' if f'/{SLOTS}' in r.path
                    else r.path.split('/')[-2][:-1] for r in trace)
    assert row['objects'] == dict(pack=kinds['pack'], node=kinds['node'], commit=kinds['commit'],
                                  slot=kinds['slot'], other=kinds['other'], ref=0, external=0), (row, kinds)
    assert row['requests'] == row['ttfb_samples'] == len(trace) > 0, row
    assert row['head'] == methods['HEAD'] and row['get'] == methods['GET'], (row, methods)
    assert row['put'] == methods['PUT'] and row['ranged_get'] == sum(r.ranged for r in trace), row
    assert row['request_body_bytes'] == sum(r.sent for r in trace), row
    assert row['response_body_bytes'] == sum(r.received for r in trace), row
    assert row['retries'] == 0 and row['cache_hits'] is row['cache_misses'] is None, row
    assert row['peak_in_flight'] >= 1 and row['ttfb_total_ns'] > 0 and row['busy_ns'] > 0, row
    assert 0 <= row['overlap_ns'] <= row['busy_ns'], row
    reads, puts = methods['GET'] + methods['HEAD'], methods['PUT']
    if (reads and read_rate is None) or (puts and put_rate is None):
        assert row['estimated_request_usd'] is None, row
    else:
        cost = (reads * (read_rate or 0) + puts * (put_rate or 0)) / 1000
        assert math.isclose(row['estimated_request_usd'], cost), row


def check_run(rows, mode, scratch, server, read_rate, put_rate):
    versions = 1 if mode == 'write' else 2
    assert cli.kinds(rows) == ['run', 'transaction'] + ['verified'] * versions + ['summary'], rows
    meta, tx, *verified, summary = rows
    assert meta['backend'] == 's3' and meta['s3_loopback'] is True, meta
    assert meta['s3_bucket'] == BUCKET and meta['s3_region'] == REGION, meta
    assert re.fullmatch(r'experiments/objperf/[1-9][0-9]*', meta['s3_prefix']), meta
    assert {p.name for p in scratch.iterdir()} == {'external', 'journal', 's3-destination.json'}
    destination = scratch / 's3-destination.json'
    assert stat.S_IMODE(destination.stat().st_mode) == 0o600
    saved = json.loads(destination.read_text())
    lineage = saved.pop('lineage_id')
    assert re.fullmatch(r'[0-9a-f]{32}', lineage) and int(lineage, 16) != 0, lineage
    assert saved == dict(s3_bucket=BUCKET, s3_region=REGION, s3_prefix=meta['s3_prefix'],
                         s3_loopback=True, s3_loopback_port=server.server_port, s3_max_requests=512,
                         s3_max_bytes=64 << 20, s3_cleanup_by_unix=0), saved
    root = f"/{BUCKET}/{meta['s3_prefix']}/"
    assert not server.unexpected, server.unexpected
    trace = server.trace
    assert trace[0].method == 'PUT' and trace[0].path == root + '_reserved', trace[0]
    assert all(r.path.startswith(root) for r in trace), trace
    for path in server.puts:
        key = path[len(root):]
        if key != '_reserved' and not key.startswith(SLOTS):
            assert re.fullmatch(r'lineage/(packs|nodes|commits)/[0-9a-f]{64}', key), key
            assert hashlib.sha256(server.objects[path]).hexdigest() == key.split('/')[-1], key

    # Slots 1 and 2 publish genesis and the empty HDF5 base. Each later slot
    # contains a real ref; use its tip, not the CLI's claimed commit, as the oracle.
    slots = [i for i, r in enumerate(trace) if r.method == 'PUT' and r.path.startswith(root + SLOTS)]
    assert len(slots) == versions + 2, slots
    tips = []
    for number, i in enumerate(slots, 1):
        assert trace[i].path == root + SLOTS + str(number), trace[i]
        ref = server.objects[trace[i].path]
        assert ref[:8] == b'H5OSREF1', ref
        tip = ref[12:44].hex()
        commit = server.objects[root + 'lineage/commits/' + tip]
        assert commit[:8] == b'H5OSCOM1' and commit[16:48].hex() == (tips[-1] if tips else '0' * 64), tip
        tips.append(tip)
    # Check native publication, not just direct backend calls in setup. Each fresh
    # commit needs full readback but no redundant ledger HEAD before the slot PUT.
    for slot, tip in zip(slots[2:], tips[2:]):
        key = root + 'lineage/commits/' + tip
        ops = [(r.method, r.ranged) for r in trace[:slot] if r.path == key]
        assert ops == [('PUT', False), ('GET', False)], ops
    assert len(set(tips)) == len(tips), tips
    assert [v['version'] for v in verified] == list(range(versions)), verified
    assert [v['commit'] for v in verified] == tips[2:], verified
    assert all(v['ok'] is True and v['elements'] == ELEMENTS for v in verified), verified
    assert summary['ok'] is True and summary['verified'] == versions, summary
    assert tx['commit'] == tips[-1] and tx['mode'] == mode and tx['version'] == versions - 1, tx
    assert tx['start'] == 0 and tx['elements'] == (ELEMENTS if mode == 'write' else WIDTH), tx
    cli.check_envelope_timers(tx['timers_s'], {'open', 'read', 'write', 'close', 'decide'}
                              if mode == 'commit' else {'read'})

    http, counters = tx['http'], tx['counters']
    assert counters['logical_bytes'] == 4 * tx['elements'], counters
    assert counters['eoa_bytes'] == counters['eof_bytes'] > 0, counters
    assert counters['store_dir_bytes'] is counters['store_dir_bytes_delta'] is None, counters
    for key in ('requests', 'retries', 'cache_hits', 'cache_misses'):
        assert counters[key] == http[key], counters
    assert counters['bytes_written'] == http['request_body_bytes'] > 0, counters
    assert counters['bytes_read'] == http['response_body_bytes'] > 0, counters
    assert http['head'] > 0 and http['ranged_get'] > 0, http
    check_http(http, trace, read_rate, put_rate)

    # Slot PUTs end setup and publication. Only the prepare/publish boundary
    # is internal to the process; check that it separates staging from the ref.
    phases = http['phases']
    assert set(phases) == {'setup', 'prepare', 'publish', 'verify'}, phases
    start, end = slots[-2] + 1, slots[-1] + 1
    split = start + phases['prepare']['requests']
    assert start < split < end, phases
    for name, part in (('setup', trace[:start]), ('prepare', trace[start:split]),
                       ('publish', trace[split:end]), ('verify', trace[end:])):
        check_http(phases[name], part, read_rate, put_rate)
    assert phases['prepare']['get'] and phases['prepare']['objects']['slot'], phases
    assert any(r.method == 'PUT' and '/packs/' in r.path for r in trace[start:split]), phases
    assert any(r.method == 'PUT' and r.path.endswith('/commits/' + tips[-1]) for r in trace[split:end]), phases
    # After the pinned reads, main must be scanned through the first absent slot.
    scan = [root + SLOTS + str(n) for n in range(1, len(slots) + 2)]
    assert not phases['verify']['put'] and phases['verify']['objects']['slot'] == len(scan), phases
    assert [(r.method, r.path) for r in trace[-len(scan):]] == [('GET', path) for path in scan], trace[end:]
    assert scan[-1] not in server.objects, scan
    assert phases['verify']['ranged_get'] > 0 and phases['verify']['objects']['pack'] > 0, phases
    reads = [r.path for r in trace[end:] if r.method == 'GET' and '/commits/' in r.path]
    assert reads == [root + 'lineage/commits/' + tip for tip in tips[2:]], (reads, tips)
    for field in ('acquire_total_ns', 'stream_total_ns', 'ttfb_total_ns', 'busy_ns', 'overlap_ns'):
        assert http[field] == sum(p[field] for p in phases.values()), (field, http)
    assert http['peak_in_flight'] == max(p['peak_in_flight'] for p in phases.values()), http


def main(objperf):
    objperf = os.path.abspath(objperf)
    if cli.jsonschema is not None:
        schema_path = os.environ.get('OBJPERF_SCHEMA') or Path(__file__).resolve().parents[2] / 'docs/objperf.schema.json'
        schema = json.loads(Path(schema_path).read_text())
        validator = cli.jsonschema.validators.validator_for(schema)
        validator.check_schema(schema)
        cli.VALIDATOR = validator(schema)
    with tempfile.TemporaryDirectory() as directory, ThreadingHTTPServer(('127.0.0.1', 0), WriterS3) as server:
        tmp = Path(directory)
        env = {'HOME': directory, 'TMPDIR': directory, 'LC_ALL': 'C', 'AWS_EC2_METADATA_DISABLED': 'true',
               'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}

        def run(*args, expect=0, error=None):
            p = subprocess.run([objperf, *args], cwd=tmp, env=env, capture_output=True, text=True, timeout=20)
            assert p.returncode == expect, p
            if error:
                assert error in p.stderr and not p.stdout, p
            return p

        server.lock = threading.Lock()
        server.trace, server.unexpected, server.objects = [], [], {}
        server.puts, server.reads, server.active, server.peak = [], [], 0, 0
        port = f'--s3-loopback-port={server.server_port}'
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            check_gates(run, server, tmp, port)
            for mode, read_rate, put_rate in (('write', None, None), ('update', 0.25, 1.5), ('commit', 0.25, None)):
                with server.lock:
                    server.trace.clear()
                    server.puts.clear()
                    server.reads.clear()
                prices = []
                if read_rate is not None:
                    prices.append(f'--read-usd-per-1000={read_rate}')
                if put_rate is not None:
                    prices.append(f'--put-usd-per-1000={put_rate}')
                p = run('--mode=' + mode, '--store=' + mode, '--format=jsonl', '--s3-bucket=' + BUCKET,
                        '--s3-region=' + REGION, port, f'--elements={ELEMENTS}', f'--update-elements={WIDTH}', *prices)
                check_run(cli.records(p), mode, tmp / mode, server, read_rate, put_rate)
        finally:
            server.shutdown()
            thread.join()


if __name__ == '__main__':
    main(*sys.argv[1:])
