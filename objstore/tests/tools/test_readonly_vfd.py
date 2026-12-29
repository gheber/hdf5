"""Read an imported commit through the dynamic plug-in, not through export."""

from contextlib import contextmanager
import difflib
from http.server import ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile
import threading

from test_h5objstore import S3, conventional_tip


class ReadS3(S3):
    def reply(self, status, data=b'', interval=None):
        if '/packs/' in self.path and self.command in ('HEAD', 'GET'):
            request = (self.command, self.headers.get('Range'))
            with self.server.lock:
                trace = self.server.pack_trace
                trace.append((self.path, request))
                pair = self.server.pair
                # At concurrency 3 the fourth range must not start another barrier cycle.
                if pair and request in pair[0] and sum(r in pair[0] for _, r in trace) == pair[1].parties:
                    self.server.pair = None
                fault = self.server.range_faults.pop(request, None)
                if self.server.fault and len(trace) == self.server.fault[0]:
                    _, fault = self.server.fault
                    self.server.fault = None
            if pair and request in pair[0]:
                # Hold replies until the requested number of ranges arrive. A serial client breaks the barrier.
                try:
                    pair[1].wait()
                except threading.BrokenBarrierError:
                    pass
            if fault is not None:
                if fault in (404, 416):
                    return self.emit(fault)
                if interval:
                    bounds, total = interval.split('/')
                    interval = f'{bounds}/{int(total) + fault}'
                else:
                    data = data[:-1]
        self.emit(status, data, interval)

    def emit(self, status, data=b'', interval=None):
        # Independent ledger of what the server really sent, for commits, nodes and packs alike.
        ledger = self.server.ledger
        with self.server.lock:
            self.server.requests.append((self.command, self.path, self.headers.get('Range')))
            ledger[self.command] = ledger.get(self.command, 0) + 1
            if self.command != 'HEAD':
                ledger['body'] = ledger.get('body', 0) + len(data)
        if self.path == self.server.bad_range_path:
            interval = f'bytes 0-{len(data) - 1}/{len(data)}'
        super().reply(status, data, interval)

    def log_request(self, *args):
        super().log_request(*args)
        with self.server.lock:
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


def check_pack_reads(server, dump, store, config, tmp, env):
    # The first and last 50x50 chunks lie wholly in different 64 KiB import pages.
    head = ('HEAD', None)
    first = [('GET', 'bytes=0-63'), ('GET', 'bytes=64-65599'), ('GET', 'bytes=131136-131139')]
    second = [('GET', 'bytes=65600-131135'), ('GET', 'bytes=131140-131143')]

    def subset(start, prefix=None, fault=None, error=None):
        server.pack_trace.clear()
        server.fault = (len(prefix), fault) if prefix else None
        stack = ['--enable-error-stack=2'] if prefix else []
        p = subprocess.run([dump, *stack, '--vfd-name=objstore', '--vfd-info=' + config,
                            '-d', '/DS_chunked_layout_4', '-s', start, '-c', '1,2', store],
                           cwd=tmp, env=env, timeout=10, capture_output=True, text=True)
        trace = server.pack_trace
        assert len({path for path, _ in trace}) == 1, trace
        requests = [request for _, request in trace]
        if prefix:
            assert server.fault is None and requests[:len(prefix)] == prefix, (fault, prefix, requests)
            # h5dump can return success with an empty subset on a failed read.
            assert p.returncode in (0, 1) and 'H5Dread' in p.stderr and error in p.stderr, (fault, prefix, p)
            assert not re.search(r'\(\d+,\s*\d+\):', p.stdout), (fault, prefix, p)
        else:
            assert p.returncode == 0 and not p.stderr and f'({start}): 100, 100' in p.stdout, p
        return requests

    warm = subset('0,0')
    assert warm[:3] == first and warm[3:] and set(warm[3:]) == {head}, warm
    # The same metadata reads, but replace one warm chunk HEAD with payload and CRC GETs.
    cold = subset('99,198')
    assert cold[:3] == first and cold.count(head) == warm.count(head) - 1, (warm, cold)
    assert [r for r in cold[3:] if r != head] == second, cold
    # Target the chunk's fresh HEAD, not an earlier metadata read of the same page.
    chunk = cold.index(second[0])
    assert warm[:chunk] == cold[:chunk] and warm[chunk] == head, (warm, cold)
    for fault, error in ((-1, 'object shorter than expected'), (404, 'S3 object not found')):
        failed = subset('0,0', warm[:chunk + 1], fault, error)
        assert all(r == head for r in failed[chunk:]), failed
    for request in second:
        prefix = cold[:cold.index(request) + 1]
        for fault, error in ((1, 'S3 Content-Range mismatch'), (-1, 'S3 Content-Range mismatch'),
                             (404, 'S3 object not found'), (416, 'S3 range no longer available')):
            subset('99,198', prefix, fault, error)


def check_validation(server, dump, store, config, tmp, env):
    # Reuse reads the small CRC table once, but still checks each fresh payload.
    head = ('HEAD', None)
    reuse = config + ';validation=reuse'

    def trace(info, start, prefix=None, fault=None, error=None):
        server.pack_trace.clear()
        server.fault = (len(prefix), fault) if prefix else None
        p = subprocess.run([dump, '--enable-error-stack=2', '--vfd-name=objstore', '--vfd-info=' + info,
                            '-d', '/DS_chunked_layout_4', '-s', start, '-c', '1,2', store],
                           cwd=tmp, env=env, timeout=10, capture_output=True, text=True)
        requests = [request for _, request in server.pack_trace]
        if prefix:
            assert server.fault is None and requests[:len(prefix)] == prefix, (fault, prefix, requests)
            assert p.returncode in (0, 1) and error in p.stderr, (fault, prefix, p)
            assert not re.search(r'\(\d+,\s*\d+\):', p.stdout), (fault, prefix, p)
        else:
            assert p.returncode == 0 and not p.stderr and f'({start}): 100, 100' in p.stdout, p
        return requests

    for start in ('0,0', '99,198'):
        strict = trace(config, start)
        assert trace(config + ';validation=strict', start) == strict, start
        reused = trace(reuse, start)
        assert head not in reused and head in strict, (strict, reused)
    first = [('GET', 'bytes=0-63'), ('GET', 'bytes=64-65599'), ('GET', 'bytes=131136-131143')]
    second = [('GET', 'bytes=65600-131135')]
    assert trace(reuse, '0,0') == first
    cold = trace(reuse, '99,198')
    assert cold == first + second, cold
    for fault, error in ((1, 'object longer than expected'), (-1, 'object shorter than expected'),
                         (404, 'S3 object not found'), (416, 'S3 range no longer available')):
        assert trace(reuse, '99,198', first[:1], fault, error) == first[:1]
    # Neither a damaged cached entry nor a damaged second payload can pass verification.
    path = server.pack_trace[0][0]
    pack = server.objects[path]
    for offset in (65600, 131140):
        damaged = bytearray(pack)
        damaged[offset] ^= 1
        server.objects[path] = bytes(damaged)
        try:
            trace(reuse, '99,198', cold, None, 'pack page checksum mismatch')
        finally:
            server.objects[path] = pack
    for request in first[1:] + second:
        prefix = cold[:cold.index(request) + 1]
        for fault, error in ((1, 'S3 Content-Range mismatch'), (-1, 'S3 Content-Range mismatch'),
                             (404, 'S3 object not found'), (416, 'S3 range no longer available')):
            trace(reuse, '99,198', prefix, fault, error)


def check_prefetch(server, dump, store, config, tmp, env):
    # prefetch_bytes warms the logical prefix at open through ordinary verified reads. Both pages of this
    # pack are 64 KiB, so 131072 bytes cover the whole prefix that the two subsets below need.
    head = ('HEAD', None)
    pf = config + ';prefetch_bytes=131072'

    def trace(info, start, fault=None):
        server.pack_trace.clear()
        server.fault = fault
        p = subprocess.run([dump, '--enable-error-stack=2', '--vfd-name=objstore', '--vfd-info=' + info,
                            '-d', '/DS_chunked_layout_4', '-s', start, '-c', '1,2', store],
                           cwd=tmp, env=env, timeout=10, capture_output=True, text=True)
        assert p.returncode == 0 and not p.stderr and f'({start}): 100, 100' in p.stdout, p
        return [request for _, request in server.pack_trace]

    # The snapshot is two pages and EOF lies inside the second, so prefetch_bytes=131072 is clipped to EOF.
    # That is an eligible whole snapshot: exactly one GET of the complete pack and no slice or CRC GET.
    whole = ('GET', 'bytes=0-131143')
    plain = trace(config, '0,0')
    assert whole not in plain and ('GET', 'bytes=64-131135') not in plain, plain
    warmed = trace(pf, '0,0')
    gets = [r for r in warmed if r[0] == 'GET']
    assert gets == [whole], warmed
    assert [r for r in trace(pf, '99,198') if r[0] == 'GET'] == gets
    # A fault in the whole-pack GET fails the open: h5dump cannot open the file and prints no object.

    def failing(info, at, fault, error):
        server.pack_trace.clear()
        server.fault = (at, fault)
        p = subprocess.run([dump, '--enable-error-stack=2', '--vfd-name=objstore', '--vfd-info=' + info,
                            '-d', '/DS_chunked_layout_4', '-s', '99,198', '-c', '1,2', store],
                           cwd=tmp, env=env, timeout=10, capture_output=True, text=True)
        assert server.fault is None, fault
        assert p.returncode == 1 and error in p.stderr, (fault, p)
        assert not re.search(r'\(\d+,\s*\d+\):', p.stdout) and 'DATASET' not in p.stdout, (fault, p)

    faults = ((404, 'S3 object not found'), (416, 'S3 range no longer available'),
              (1, 'S3 Content-Range mismatch'), (-1, 'S3 Content-Range mismatch'))
    at = warmed.index(whole) + 1
    for fault, error in faults:
        failing(pf, at, fault, error)

    # The full digest of the one complete pack is verified: a flipped byte of page two's CRC, which the
    # partial path below never reads, is rejected as a digest mismatch with the same single GET and no
    # fallback to slices.
    def corrupt(info, offset, error):
        damaged = bytearray(pack)
        damaged[offset] ^= 1
        server.objects[path] = bytes(damaged)
        try:
            server.pack_trace.clear()
            p = subprocess.run([dump, '--enable-error-stack=2', '--vfd-name=objstore', '--vfd-info=' + info,
                                '-d', '/DS_chunked_layout_4', '-s', '99,198', '-c', '1,2', store],
                               cwd=tmp, env=env, timeout=10, capture_output=True, text=True)
            assert p.returncode == 1 and error in p.stderr and 'DATASET' not in p.stdout, (offset, p)
            return [r for _, r in server.pack_trace if r[0] == 'GET']
        finally:
            server.objects[path] = pack

    path, = {path for path, _ in server.pack_trace}
    pack = server.objects[path]
    assert len(pack) == 131144, len(pack)
    assert corrupt(pf, len(pack) - 1, 'immutable object digest mismatch') == [whole]
    assert corrupt(pf, 64, 'immutable object digest mismatch') == [whole]

    # Ineligible input: 65536 bytes is not the whole snapshot, since EOF lies in page two. This keeps the
    # explicit partial path: one payload GET and one CRC GET for page one, each range and CRC checked.
    pf1 = config + ';prefetch_bytes=65536'
    payload, crc = ('GET', 'bytes=64-65599'), ('GET', 'bytes=131136-131139')
    requests = trace(pf1, '0,0')
    assert whole not in requests and payload in requests and crc in requests, requests
    for target in (payload, crc):
        for fault, error in faults:
            failing(pf1, requests.index(target) + 1, fault, error)
    for offset in (64, 131136):
        corrupt(pf1, offset, 'pack page checksum mismatch')


def check_cold_direct(server, run, dump, store, config):
    # A fresh reader prefetches the short pack. Reuse suppresses subsequent warm checks.
    info = config + ';prefetch_bytes=131072;validation=reuse'

    def subset(error=None):
        server.requests.clear()
        out, err = run(dump, '--enable-error-stack=2', '--vfd-name=objstore', '--vfd-info=' + info,
                       '-d', '/DS_chunked_layout_4', '-s', '99,198', '-c', '1,2', store, error=error)
        if error:
            assert 'H5Fopen' in err and 'DATASET' not in out, (out, err)
        else:
            assert not err and '(99,198): 100, 100' in out, (out, err)
        return server.requests.copy()

    trace = subset()
    assert [(method, path.split('/')[-2], interval) for method, path, interval in trace] == [
        ('GET', 'commits', None), ('GET', 'nodes', None), ('GET', 'packs', 'bytes=0-131143')], trace
    for i, (_, path, _) in enumerate(trace[:2]):
        # Reject Content-Range on a 200 and oversized metadata without a HEAD retry.
        server.bad_range_path = path
        try:
            assert subset('unexpected S3 response type') == trace[:i + 1]
        finally:
            server.bad_range_path = None
        original = server.objects[path]
        try:
            server.objects[path] = original + bytes(65536)
            assert subset('S3 object exceeds size limit') == trace[:i + 1]
        finally:
            server.objects[path] = original


def check_complete_pack(server, run, dump, store, config):
    head = ('HEAD', None)
    info = config + ';cache_bytes=8388608;locality=adaptive;prefetch_bytes='

    def subset(size, error=None, extra=''):
        with server.lock:
            server.pack_trace.clear()
        out, err = run(dump, '--enable-error-stack=2', '--vfd-name=objstore', '--vfd-info=' + info + str(size) + extra,
                       '-d', '/g1/g1.1/dset1.1.1', '-s', '2,3', '-c', '2,3', store, error=error)
        if error:
            assert 'H5Fopen' in err and 'DATASET' not in out, (out, err)
        else:
            assert not err and '(2,3): 6, 8, 10' in out and '(3,3): 9, 12, 15' in out, (out, err)
        with server.lock:
            path, = {path for path, _ in server.pack_trace}
            return path, [request for _, request in server.pack_trace]

    path, requests = subset(8388608)
    pack = server.objects[path]
    whole = [head, ('GET', f'bytes=0-{len(pack) - 1}')]
    # Strict demand hits still HEAD the pack after the single prefetch GET.
    assert requests[:2] == whole and set(requests[2:]) == {head}, requests

    assert subset(8388608, extra=';concurrency=2') == (path, requests)

    # Damage the last page's checksum outside the selection. No retry with slices.
    server.objects[path] = pack[:-1] + bytes([pack[-1] ^ 1])
    try:
        failed = subset(8388608, 'immutable object digest mismatch')
        assert failed == (path, whole), failed
        assert subset(8388608, 'immutable object digest mismatch', ';concurrency=2') == failed
    finally:
        server.objects[path] = pack

    partial_path, requests = subset(65536)
    table = 64 + 8388608
    slices = [('GET', 'bytes=0-63'), ('GET', 'bytes=64-65599'), ('GET', f'bytes={table}-{table + 3}')]
    assert partial_path == path and requests[:3] == slices and set(requests[3:]) == {head}, requests

    # Put concurrency last so truncation at 192 bytes cannot pass unnoticed.
    extra = ';validation=reuse;concurrency=2'
    assert len(info + '65536' + extra) > 192
    payload, crc = slices[1], ('GET', f'bytes={table}-{table + 511}')
    for faults, error in (({}, None), ({payload: 404}, 'S3 object not found'),
                          ({crc: 416}, 'S3 range no longer available'),
                          # The payload error takes precedence regardless of arrival order.
                          ({payload: 404, crc: 416}, 'S3 object not found')):
        barrier = threading.Barrier(2, timeout=3)
        with server.lock:
            server.pair = (payload, crc), barrier
            server.range_faults = faults.copy()
        try:
            actual_path, actual = subset(65536, error, extra)
            assert actual_path == path and actual[:1] == slices[:1], actual
            assert sorted(actual[1:]) == sorted((payload, crc)), actual
            assert not barrier.broken, (faults, actual)
        finally:
            with server.lock:
                server.pair = None
                remaining, server.range_faults = server.range_faults, {}
        assert not remaining, remaining

    # Damage either range without changing its length or Content-Range.
    for offset in (64, table):
        damaged = bytearray(pack)
        damaged[offset] ^= 1
        server.objects[path] = bytes(damaged)
        try:
            failed_path, failed = subset(65536, 'pack page checksum mismatch', ';concurrency=2')
            assert failed_path == path and failed[:1] == slices[:1], failed
            assert sorted(failed[1:]) == sorted(slices[1:]), failed
        finally:
            server.objects[path] = pack


STATS = ('read_calls', 'read_bytes', 'page_hits', 'page_misses', 'admissions', 'evictions',
         'rejections', 'invalidations', 'prefetch_pages', 'prefetch_admitted', 'prefetch_used',
         'prefetch_unused', 'warm_check_reused', 'warm_check_fresh', 'coalesced_runs',
         'coalesced_pages', 'http_head', 'http_get', 'http_body_bytes', 'http_peak')


def check_probe(server, run, helper, store, config):
    info = config + ';cache_bytes=8388608;locality=probe;prefetch_bytes=8388608'

    def trace(which, validation='reuse', error=None):
        with server.lock:
            server.pack_trace.clear()
        run(helper, which, store, info + ';validation=' + validation, error=error)
        with server.lock:
            return [request for _, request in server.pack_trace]

    initial = [('GET', 'bytes=0-1048639'), ('GET', 'bytes=8388672-8389183')]
    rest = ('GET', 'bytes=1048640-8388671')
    assert trace('--near') == initial + [rest]
    # First byte outside the ceiling cancels growth. Returning to page 16 of the first
    # pack needs its payload but no second CRC GET, even after reading another pack.
    assert trace('--far') == initial + [('GET', 'bytes=0-65599'), ('GET', 'bytes=131136-131143'),
                                       ('GET', 'bytes=1048640-1114175')]
    assert trace('--near', 'strict') == [initial[0], ('GET', 'bytes=8388672-8388735'), rest,
                                         ('GET', 'bytes=8388736-8389183'), ('HEAD', None)]
    # The final checksum is not used until growth. Never silently fall back on a bad table.
    path = server.pack_trace[0][0]
    pack = server.objects[path]
    try:
        server.objects[path] = pack[:-1] + bytes([pack[-1] ^ 1])
        assert trace('--near', error='pack page checksum mismatch') == initial + [rest]
    finally:
        server.objects[path] = pack


def check_hot_direct(server, run, helper, store, config, env):
    # Direct S3 probe with readahead=hot and no metadata index. The radix tree supplies the mapping.
    base = config + ';validation=reuse;locality=probe;cache_bytes=262144'
    hot = base + ';readahead=hot'

    def read(options, mode, error=None):
        with server.lock:
            server.pack_trace.clear()
        run(helper, mode, store, options, error=error)
        with server.lock:
            return [request for _, request in server.pack_trace]

    def stats(options, mode):
        env['HDF5_OBJSTORE_STATS'] = '1'
        try:
            return json.loads(run(helper, mode, store, options)[1])
        finally:
            del env['HDF5_OBJSTORE_STATS']

    run(helper, '--policies', store, base, hot)
    assert not read(config + ';readahead=hot', '--hot', 'requires locality=probe')
    assert not read(config + ';locality=adaptive;readahead=hot', '--hot', 'requires locality=probe')
    assert not read(hot + ';readahead=off', '--hot', 'unknown, duplicate')

    # Enlarged demand run: 20 pages in one payload GET instead of the 16 page ordinary cap.
    plain = read(base.replace('262144', '8388608'), '--wide')
    wide = read(hot.replace('262144', '8388608'), '--wide')
    sizes = lambda trace: sorted(int(r[1].split('-')[1]) - int(r[1].split('=')[1].split('-')[0]) + 1
                                 for r in trace if r[0] == 'GET' and r[1])
    assert max(sizes(plain)) == 16 * 65536 and max(sizes(wide)) >= 20 * 65536, (plain, wide)
    # A four page cache never lowers the ordinary 1 MiB demand run, and never raises it.
    small = read(hot, '--wide')
    assert max(sizes(small)) <= 16 * 65536, small
    # Off is byte for byte the default.
    assert read(base + ';readahead=off', '--wide') == read(base, '--wide')

    # Bounded prediction: the header seen on the first read of the pack bounds the page count. The window
    # starts at four pages, but the four slot cache holds one protected hit, so only two pages fit with the
    # demanded one.
    normal = read(base, '--hot')
    ahead = read(hot, '--hot')
    assert ahead != normal and len(ahead) <= len(normal) + 1, (normal, ahead)
    pages = [r for r in ahead if r[0] == 'GET' and r[1] and 'bytes=' in r[1]]
    assert any(int(r[1].split('-')[1]) - int(r[1].split('=')[1].split('-')[0]) + 1 == 3 * 65536
               for r in pages), ahead
    got = stats(hot, '--hot')
    assert got['prefetch_pages'] == got['prefetch_admitted'] == 2 and got['prefetch_used'] == 1, got
    assert got['prefetch_unused'] == 1, got
    # A sequential scan with room in the cache grows the window by doubling, from 4 pages to the cap of 16.
    big = hot.replace('262144', '8388608')
    scan = [int(r[1].split('-')[1]) - int(r[1].split('=')[1].split('-')[0]) + 1
            for r in read(big, '--scan') if r[0] == 'GET' and r[1] and 'bytes=' in r[1]]
    pages_per_get = sorted({n // 65536 for n in scan if n >= 65536})
    assert max(scan) == (1 + 16) * 65536, scan
    assert 5 in pages_per_get and 9 in pages_per_get, scan
    assert read(big.replace(';readahead=hot', ''), '--scan') != read(big, '--scan')
    # Strict validation still checks the size, never fewer GETs than the default.
    assert read(hot.replace('reuse', 'strict'), '--hot').count(('HEAD', None)) >= 1

    # Damage in the speculative page fails the read; nothing corrupt is admitted.
    key = server.pack_trace[0][0]
    original = server.objects[key]
    damaged = bytearray(original)
    damaged[64 + 3 * 65536] ^= 1
    server.objects[key] = bytes(damaged)
    try:
        read(hot, '--hot', 'pack page checksum mismatch')
    finally:
        server.objects[key] = original
    assert read(hot, '--hot')


def check_pack_wave(server, helper, store, config, tmp, env):
    # Last page of a full pack and first page of a two-page pack. Neither is a whole-pack read.
    left = [('GET', 'bytes=8323136-8388671'), ('GET', 'bytes=8389180-8389183')]
    right = [('GET', 'bytes=64-65599'), ('GET', 'bytes=131136-131139')]
    prefix = [('GET', 'bytes=0-63')]
    ranges = left + right

    def wave(limit, stats, fault=False):
        e = dict(env, HDF5_OBJSTORE_STATS='1') if stats else env
        barrier = threading.Barrier(limit, timeout=3)
        with server.lock:
            server.pack_trace.clear()
            server.ledger.clear()
            server.pair = ranges, barrier
            server.range_faults = {right[1]: 416} if fault else {}
        try:
            p = subprocess.run([helper, '--read-boundary', store, config + f';concurrency={limit}'],
                               cwd=tmp, env=e, timeout=10, capture_output=True, text=True)
        finally:
            with server.lock:
                server.pair = None
                remaining, server.range_faults = server.range_faults, {}
                trace = server.pack_trace.copy()
                ledger = server.ledger.copy()
        assert not remaining and not p.stdout, (remaining, p)
        assert not barrier.broken, (limit, stats, trace)
        # The first limit arrivals form the barrier. At three slots the right CRC must wait.
        arrivals = [request for _, request in trace if request in ranges]
        assert sorted(arrivals[:limit]) == sorted(ranges[:limit]), (limit, stats, trace)
        if limit == 1:
            assert arrivals == ranges, trace
        assert len({path for path, _ in trace}) == 2, trace
        for pack in (left, right):
            path, = {path for path, request in trace if request in pack}
            requests = [request for key, request in trace if key == path]
            assert requests[:1] == prefix and sorted(requests[1:]) == sorted(pack), trace
        if fault:
            # The helper exits at the failed read, before H5FDclose can print statistics.
            assert p.returncode == 1 and 'H5FDread' in p.stderr, p
            assert 'S3 range no longer available' in p.stderr, p
            return
        assert p.returncode == 0, p
        if not stats:
            assert not p.stderr, p
            return
        total = json.loads(p.stderr)
        assert set(total) == set(STATS) and total['http_peak'] == limit, total
        assert total['read_calls'] == 1 and total['read_bytes'] == 131072, total
        assert total['page_misses'] == 2 and total['page_hits'] == 0, total
        assert total['http_head'] == ledger.get('HEAD', 0) == 0 and total['http_get'] == ledger['GET'], total
        assert total['http_body_bytes'] == ledger['body'], total

    for stats in (False, True):
        for limit in (1, 2, 3, 4):
            wave(limit, stats)
        wave(4, stats, fault=True)


def check_lazy_prefetch(server, run, helper, store, config):
    # The initial warm-up waits for the first valid nonempty read, so open and close make no pack request.
    info = config + ';validation=reuse;locality=adaptive;cache_bytes=8388608;prefetch_bytes=131072'

    def packs():
        with server.lock:
            return [request for _, request in server.pack_trace]

    with server.lock:
        server.pack_trace.clear()
    run(helper, '--lazy', store, info)
    assert not packs(), packs()
    # A failed warm-up stays pending: the retry fetches the prefix again and succeeds.
    with server.lock:
        server.pack_trace.clear()
        server.fault = (1, 416)
    try:
        run(helper, '--lazy-retry', store, info)
    finally:
        server.fault = None
    gets = [r for r in packs() if r[0] == 'GET']
    assert len(gets) >= 2 and len(set(gets)) < len(gets), gets  # the faulted GET is repeated by the retry


def check_tuner_wave(server, helper, store, config, tmp, env):
    # Scan pages 1..16 of pack A to grow the window, then one demand across A and B (a parallel batch), then
    # return to pages 33..35. The batch is demand only, but its runs reach the tuner, so the jump resets the
    # window: the return reads 5 pages, not the 17 an unreset window would read.
    info = config + ';validation=reuse;locality=probe;cache_bytes=8388608;readahead=hot;concurrency=4'
    barrier = threading.Barrier(2, timeout=3)
    pair = [('GET', f'bytes={64 + 127 * 65536}-{64 + 128 * 65536 - 1}'), ('GET', 'bytes=0-65599')]
    with server.lock:
        server.pack_trace.clear()
        server.pair = pair, barrier
    p = subprocess.Popen([helper, '--tuner-wave', store, info, '16', '33'], cwd=tmp, env=env,
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        marks = []
        for name in ('grown', 'batch'):
            assert p.stdout.readline().strip() == 'PHASE ' + name, p.stderr.read() if p.poll() else name
            with server.lock:
                marks.append(len(server.pack_trace))
            p.stdin.write('\n')
            p.stdin.flush()
        out, err = p.communicate(timeout=20)
    finally:
        p.kill()
        with server.lock:
            server.pair = None
    assert p.returncode == 0, (out, err)
    assert not barrier.broken
    with server.lock:
        trace = [request for _, request in server.pack_trace]
    batch, back = trace[marks[0]:marks[1]], trace[marks[1]:]
    assert all(r in batch for r in pair), batch

    def pages(trace):
        return [(int(r[1].split('-')[1]) - int(r[1].split('=')[1].split('-')[0]) + 1) // 65536
                for r in trace if r[0] == 'GET' and r[1]]
    assert 5 in pages(back) and 17 not in pages(back), back


def check_stats(server, dump, store, config, tmp, env):
    # HDF5_OBJSTORE_STATS=1 prints one plain JSON line per reader at close; it is off by default.
    pf = config + ';prefetch_bytes=131072'

    def run(info, start, stats):
        server.ledger.clear()
        e = dict(env, HDF5_OBJSTORE_STATS='1') if stats else env
        p = subprocess.run([dump, '--vfd-name=objstore', '--vfd-info=' + info,
                            '-d', '/DS_chunked_layout_4', '-s', start, '-c', '1,2', store],
                           cwd=tmp, env=e, timeout=10, capture_output=True, text=True)
        assert p.returncode == 0 and f'({start}): 100, 100' in p.stdout, p
        ledger = dict(server.ledger)
        if not stats:
            assert p.stderr == '', p.stderr
            return p.stdout, None
        lines = p.stderr.splitlines()
        assert len(lines) == 1, p.stderr
        total = json.loads(lines[0])
        assert set(total) == set(STATS), total
        assert all(type(v) is int and v >= 0 for v in total.values()), total
        assert total['read_calls'] > 0 and total['read_bytes'] > 0, total
        # HTTP counts and body bytes must match the server's own count of commits, nodes and packs.
        assert total['http_head'] == ledger.get('HEAD', 0), (total, ledger)
        assert total['http_get'] == ledger.get('GET', 0), (total, ledger)
        assert total['http_body_bytes'] == ledger.get('body', 0), (total, ledger)
        assert total['http_get'] > 0 and total['page_hits'] > 0, total
        assert total['prefetch_used'] + total['prefetch_unused'] == total['prefetch_admitted'], total
        assert total['page_misses'] + total['prefetch_pages'] == total['admissions'] + total['rejections'], total
        active, inactive = 'warm_check_reused', 'warm_check_fresh'
        if 'validation=reuse' not in info:
            active, inactive = inactive, active
        assert total[active] > 0 and total[inactive] == 0, total
        return p.stdout, total

    # Reuse isolates one cold fill. Test overlap by request arrival, not elapsed time.
    prefix = [('GET', 'bytes=0-63')]
    ranges = [('GET', 'bytes=64-65599'), ('GET', 'bytes=131136-131143')]

    def cold_fill(option, stats):
        parallel = option not in ('', ';concurrency=1')
        barrier = threading.Barrier(2, timeout=3 if parallel else 0.5)
        with server.lock:
            server.pack_trace.clear()
            server.pair = ranges, barrier
        try:
            result = run(config + ';validation=reuse' + option, '0,0', stats)
        finally:
            with server.lock:
                server.pair = None
                records = server.pack_trace.copy()
        trace = [request for _, request in records]
        assert len({path for path, _ in records}) == 1, records
        assert trace[:1] == prefix and sorted(trace[1:]) == sorted(ranges), trace
        assert barrier.broken == (not parallel), (option, trace)
        if not parallel:
            assert trace == prefix + ranges, trace
        return result

    baseline = cold_fill('', True)
    assert baseline[1]['http_peak'] == 1, baseline
    for limit in (1, 2, 3, 4):
        result = cold_fill(f';concurrency={limit}', True)
        assert result == (baseline[0], dict(baseline[1], http_peak=min(limit, 2))), (limit, result, baseline)
    assert cold_fill(';concurrency=2', False) == (baseline[0], None)

    for tail in ('', ';validation=reuse'):
        info, fetch = config + tail, pf + tail
        for start, used in (('0,0', 1), ('99,198', 2)):
            plain_out, plain = run(info, start, True)
            assert plain['prefetch_pages'] == plain['prefetch_used'] == 0, plain
            assert plain['page_misses'] == plain['admissions'] == used, plain
            assert run(info, start, False)[0] == plain_out
            fetched_out, fetched = run(fetch, start, True)
            assert fetched['prefetch_pages'] == fetched['prefetch_admitted'] == 2, fetched
            assert fetched['prefetch_used'] == used and fetched['page_misses'] == 0, fetched
            assert fetched['coalesced_runs'] == 1 and fetched['coalesced_pages'] == 2, fetched
            assert fetched['page_hits'] == plain['page_hits'] + used, fetched
            assert run(fetch, start, False)[0] == fetched_out == plain_out
        # A full one-page prefix cache rejects the last chunk instead of evicting page zero.
        limited = info + ';cache_bytes=65536;locality=prefix'
        rejected_out, rejected = run(limited, '99,198', True)
        assert rejected['rejections'] == 1 and rejected['admissions'] == 1, rejected
        assert rejected['evictions'] == 0, rejected
        assert rejected['http_peak'] == 1, rejected
        out, total = run(limited + ';concurrency=2', '99,198', True)
        assert total['http_peak'] in (1, 2) and out == rejected_out, total
        assert dict(total, http_peak=1) == rejected, total
        # The same one-page cache with adaptive always admits and evicts. Output and counters do not depend on
        # whether statistics are printed.
        for extra in ('', ';prefetch_bytes=65536'):
            adaptive = info + ';cache_bytes=65536;locality=adaptive' + extra
            for start in ('0,0', '99,198'):
                out, total = run(adaptive, start, True)
                assert out == run(info, start, False)[0] == run(adaptive, start, False)[0], (adaptive, start)
                assert total['rejections'] == 0 and total['admissions'] - total['evictions'] <= 1, total
                assert total['admissions'] == total['page_misses'] + total['prefetch_pages'], total
                assert total['prefetch_admitted'] == total['prefetch_pages'] == (1 if extra else 0), total
                if start == '99,198':
                    assert total['evictions'] >= 1, total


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
        chunk_tip = import_commit(Path(fixture).with_name('bounds_latest_latest.h5'))
        # Pad beyond HDF5's stored EOF before import so the image fills one native pack.
        padded = tmp / 'padded.h5'
        padded.write_bytes(Path(fixture).read_bytes().ljust(8388608, b'\0'))
        padded_tip = import_commit(padded)
        with padded.open('r+b') as image:
            image.seek(8388608 - 65536)
            image.write(b'\x35' * 65536 + b'\xca' * 65536 + b'\0' * 65536)
        wave_tip = import_commit(padded)
        padded.unlink()
        # Keep the primary import compact, but exercise physical metadata on explicit fixtures.
        chunk_tip = conventional_tip(server, chunk_tip)
        padded_tip = conventional_tip(server, padded_tip)
        wave_tip = conventional_tip(server, wave_tip)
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
        run(tools[0], '--policies', store, config, config + ';concurrency=2')
        for limit in (3, 4):
            run(tools[0], '--policies', store, config + f';concurrency={limit - 1}',
                config + f';concurrency={limit}')
        run(tools[0], '--policies', store, config, config + ';validation=reuse')
        run(tools[0], '--policies', store, config, config + ';locality=prefix')
        run(tools[0], '--policies', store, config, config + ';locality=adaptive')
        run(tools[0], '--policies', store, config + ';locality=adaptive', config + ';locality=probe')
        run(tools[0], '--policies', store, config + ';locality=prefix', config + ';locality=adaptive')
        run(tools[0], '--policies', store, config, config + ';cache_bytes=65536')
        run(tools[0], '--policies', store, config + ';cache_bytes=1048576', config + ';cache_bytes=0')
        # Omitted means 16 native pages, so it is a different policy from any explicit budget.
        run(tools[0], '--policies', store, config, config + ';cache_bytes=1048576')
        run(tools[0], '--policies', store, config, config + ';prefetch_bytes=65536')
        run(tools[0], '--policies', store, config + ';prefetch_bytes=65536', config + ';prefetch_bytes=131072')
    else:
        compare_tools(run, tools, fixture, store, config)

    if server:
        assert '/test-bucket/images/commits/' + tip in server.reads, server.reads
        assert any('/packs/' in path for path in server.reads), server.reads
        check_pack_reads(server, tools[0], store, config.replace(tip, chunk_tip), tmp, env)
        check_validation(server, tools[0], store, config.replace(tip, chunk_tip), tmp, env)
        check_prefetch(server, tools[0], store, config.replace(tip, chunk_tip), tmp, env)
        check_cold_direct(server, run, tools[0], store, config.replace(tip, chunk_tip))
        check_complete_pack(server, run, tools[0], store, config.replace(tip, padded_tip))
        check_stats(server, tools[0], store, config.replace(tip, chunk_tip), tmp, env)
        helper = Path(cli).with_name('test_readonly_vfd' + Path(cli).suffix)
        check_probe(server, run, helper, store, config.replace(tip, wave_tip))
        check_pack_wave(server, helper, store, config.replace(tip, wave_tip), tmp, env)
        check_hot_direct(server, run, helper, store, config.replace(tip, wave_tip), env)
        check_lazy_prefetch(server, run, helper, store, config.replace(tip, wave_tip))
        check_tuner_wave(server, helper, store, config.replace(tip, wave_tip), tmp, env)
        assert set(server.methods) <= {'GET', 'HEAD'}, server.methods
        assert not server.puts and not server.unexpected, (server.puts, server.unexpected)
        assert server.objects == objects, 'reading changed S3 objects'
    elif mode == 'local':
        p = subprocess.run([tools[0], '--vfd-name=objstore', '--vfd-info=' + config, '-H', store],
                           cwd=tmp, env=dict(env, HDF5_OBJSTORE_STATS='1'), timeout=10,
                           capture_output=True, text=True, check=True)
        line, = p.stderr.splitlines()
        record = json.loads(line)
        assert set(record) == set(STATS) and record['read_calls'] > 0, record
        assert all(record[k] is None for k in STATS if k.startswith('http_')), record

        def bad(location, info, error):
            run(tools[0], '--enable-error-stack=2', '--vfd-name=objstore',
                '--vfd-info=' + info, '-H', location, error=error)

        bad(store, 'region=us-east-2', 'commit is required')
        bad(store, 'commit=invalid', 'expected a nonzero lowercase 64-digit commit ID')
        bad(store, 'commit=' + '0' * 64, 'expected a nonzero lowercase 64-digit commit ID')
        missing_id = 'f' * 64
        bad(store, 'commit=' + missing_id, missing_id + ': No such file or directory')
        policy = 'expected validation=strict or validation=reuse'
        for value in ('', 'Reuse', 'STRICT', 'reuse ', ' reuse', 'on', 'true', '1', 'reuse,strict'):
            bad(store, config + ';validation=' + value, policy)
        ambiguous = 'unknown, duplicate, or empty objstore option'
        for value in ('', '0', '5', '10', '01', '02', '03', '04', '-1', '+2', '+4', ' 3', '4 ', '2.0', 'two', '４'):
            bad(store, config + ';concurrency=' + value, 'expected concurrency')
        for suffix in (';concurrency', ';Concurrency=2', ';concurrency=1;concurrency=2',
                       ';concurrency=2;concurrency=2', ';concurrency=3;concurrency=4', ';concurrency=4;concurrency=4'):
            bad(store, config + suffix, ambiguous)
        for info in (config + ';validation', config + ';Validation=reuse', config + ';validation=reuse;',
                     config + ';;validation=reuse', config + ';validation=reuse;validation=reuse',
                     config + ';validation=strict;validation=reuse', 'validation=reuse;' + config + ';validation=strict'):
            bad(store, info, ambiguous)
        bad(store, 'validation=reuse', 'commit is required')
        size = 'expected cache_bytes as decimal digits, a multiple of 65536, at most 134217728'
        for value in ('', '-65536', '+65536', '65536 ', ' 65536', '0x10000', '065536', '00', '1', '65535', '65537',
                      '134283264', '18446744073709551616', '99999999999999999999999', '1e6', '1MiB', '١٢٣'):
            bad(store, config + ';cache_bytes=' + value, size)
        place = 'expected locality=normal, locality=prefix, locality=adaptive or locality=probe'
        for value in ('', 'Prefix', 'NORMAL', 'Adaptive', 'adaptive ', 'prefix ', 'low', '1'):
            bad(store, config + ';locality=' + value, place)
        for info in (config + ';cache_bytes=65536;cache_bytes=65536', config + ';cache_bytes=0;cache_bytes=65536',
                     config + ';locality=prefix;locality=prefix', config + ';locality=normal;locality=prefix',
                     config + ';locality=adaptive;locality=adaptive', config + ';locality=adaptive;locality=prefix',
                     config + ';cache_bytes', config + ';locality', config + ';Cache_bytes=0'):
            bad(store, info, ambiguous)
        for info in (config + ';cache_bytes=0', config + ';cache_bytes=65536;locality=prefix',
                     config + ';cache_bytes=134217728', 'locality=prefix;' + config + ';cache_bytes=131072;validation=reuse',
                     config + ';locality=normal', config + ';locality=adaptive',
                     config + ';cache_bytes=65536;locality=adaptive;prefetch_bytes=65536;validation=reuse'):
            run(tools[0], '--vfd-name=objstore', '--vfd-info=' + info, '-H', store)
        for info in (config + ';validation=strict', config + ';validation=reuse', 'validation=reuse;' + config):
            run(tools[0], '--vfd-name=objstore', '--vfd-info=' + info, '-H', store)
        fetch = 'expected prefetch_bytes as decimal digits, a multiple of 65536, at most 134217728'
        for value in ('', '-65536', '+65536', '65536 ', '0x10000', '065536', '00', '1', '65535', '134283264',
                      '18446744073709551616', '1MiB', '١٢٣'):
            bad(store, config + ';prefetch_bytes=' + value, fetch)
        for info in (config + ';prefetch_bytes=65536;prefetch_bytes=65536', config + ';prefetch_bytes=0;prefetch_bytes=0',
                     config + ';prefetch_bytes', config + ';Prefetch_bytes=0'):
            bad(store, info, ambiguous)
        # Larger than the effective page payload capacity: 16 pages when cache_bytes is omitted, none when zero.
        capacity = 'prefetch_bytes exceeds the page cache payload capacity'
        bad(store, config + ';prefetch_bytes=' + str(17 * 65536), capacity)
        bad(store, config + ';cache_bytes=0;prefetch_bytes=65536', capacity)
        bad(store, config + ';cache_bytes=131072;prefetch_bytes=196608', capacity)
        for info in (config + ';prefetch_bytes=0', config + ';cache_bytes=0;prefetch_bytes=0',
                     config + ';prefetch_bytes=65536', config + ';prefetch_bytes=' + str(16 * 65536),
                     # The fixture is far smaller than the request, so the prefix is clipped at EOF.
                     config + ';cache_bytes=131072;prefetch_bytes=131072;locality=prefix',
                     config + ';validation=reuse;prefetch_bytes=1048576;cache_bytes=134217728'):
            run(tools[0], '--vfd-name=objstore', '--vfd-info=' + info, '-H', store)
        compare_tools(run, tools, fixture, store, config + ';prefetch_bytes=1048576')
        absent = tmp / 'missing' / 'store'
        bad(absent, config, str(absent) + ': No such file or directory')
        assert not absent.parent.exists()
        assert snapshot(tmp) == before, 'reading or failed open changed the local store'

        conventional = 'commit=' + conventional_tip(store, tip)
        pack, = (store / 'packs').iterdir()
        content = pack.read_bytes()
        # A physical CRC change affects conventional reads only. Whole-pack
        # prefetch on that fixture must reject the digest before checking CRCs.
        pack.write_bytes(content[:-1] + bytes([content[-1] ^ 1]))
        before = snapshot(tmp)
        compare_tools(run, tools, fixture, store, config)
        bad(store, conventional, 'pack page checksum mismatch')
        bad(store, conventional + ';prefetch_bytes=65536', 'immutable object digest mismatch')
        assert snapshot(tmp) == before

        # Compact reads check the payload against the mapping even during prefetch.
        pack.write_bytes(content[:64] + bytes([content[64] ^ 1]) + content[65:])
        before = snapshot(tmp)
        bad(store, config, 'pack page checksum mismatch')
        bad(store, config + ';prefetch_bytes=65536', 'pack page checksum mismatch')
    assert snapshot(tmp) == before, 'reader created a path or changed existing files'


@contextmanager
def loopback_server():
    with ThreadingHTTPServer(('127.0.0.1', 0), ReadS3) as http:
        http.requests, http.bad_range_path = [], None
        http.pair = None
        http.lock = threading.Lock()
        http.range_faults = {}
        http.objects = {}
        http.pack_trace, http.fault, http.ledger = [], None, {}
        http.puts, http.reads, http.unexpected, http.methods = [], [], [], []
        http.active = http.peak = 0
        thread = threading.Thread(target=http.serve_forever)
        thread.start()
        try:
            yield http
        finally:
            http.shutdown()
            thread.join()


def main(cli, plugins, fixture, mode, *tools):
    with tempfile.TemporaryDirectory() as directory:
        tmp = Path(directory)
        if mode != 'loopback':
            exercise(tmp, cli, plugins, fixture, mode, tools)
            return
        with loopback_server() as http:
            exercise(tmp, cli, plugins, fixture, mode, tools, http)


if __name__ == '__main__':
    main(*sys.argv[1:])
