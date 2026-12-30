"""Exercise the native HTTP client without credentials or a live bucket."""
import re
import subprocess
import sys
import tempfile
import threading
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path


class Fixture(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *args):
        pass

    def parse_request(self):
        if not super().parse_request():
            return False
        self.server.trace.append((self.command, self.path, self.headers.get('Range'),
                                  self.headers.get('Authorization')))
        return True

    def do_GET(self):
        obj = self.server.objects.get(self.path)
        if not obj:
            return self.send_error(404)
        size = obj.stat().st_size
        interval = self.headers.get('Range')
        if interval:
            match = re.fullmatch(r'bytes=(\d+)-(\d+)', interval)
            if not match:
                return self.send_error(416)
            start, end = map(int, match.groups())
            if not start <= end < size:
                return self.send_error(416)
            fault = self.server.fault
            self.send_response(200 if fault == 'status200' else 206)
            total = size + (1 if fault == 'total' else -1 if fault == 'total_low' else 0)
            if fault == 'total_unknown':
                total = '*'
            if fault == 'range_shift':
                start, end = start + 1, end + 1
            if fault != 'no_range':
                self.send_header('Content-Range', f'bytes {start}-{end}/{total}')
        else:
            start, end = 0, size - 1
            self.send_response(200)
        length = end - start + 1
        if interval and self.server.fault == 'short_length':
            length -= 1
        self.send_header('Content-Length', str(length))
        self.end_headers()
        if self.command == 'GET':
            with obj.open('rb') as stream:
                stream.seek(start)
                body = bytearray(stream.read(length))
            if interval and self.server.fault == 'crc':
                body[0] ^= 1
            self.wfile.write(body)

    do_HEAD = do_GET


def test(local, remote, store, server):
    page = 4096
    offset = 2**31 + 4 * page
    payload = b'A' * page + bytes(range(256)) * 16 + b'Z' * page

    def write(parent, pos, data):
        return subprocess.check_output([local, store, 'write', parent, str(pos)], input=data,
                                       stderr=subprocess.PIPE).decode().strip()

    first = write('-', 0, b'unrelated')
    root = write(first, offset, payload)
    prefix = '/fixture/test/lineage/'
    lineage = store / 'lineage'
    server.objects = {prefix + str(p.relative_to(lineage)): p for p in lineage.rglob('*') if p.is_file()}
    cmd = [remote, '--loopback', str(server.server_port), 'fixture', 'us-east-1', 'test/lineage', root]

    def read(pos, length, fault=None):
        server.trace = []
        server.fault = fault
        result = subprocess.run([*cmd, str(pos), str(length)], capture_output=True, timeout=20)
        trace = server.trace
        assert all(method in ('GET', 'HEAD') and auth is None for method, _, _, auth in trace), trace
        assert trace[0] == ('GET', prefix + 'nodes/' + root, None, None), trace
        assert (result.returncode != 0) == bool(fault), (result.stderr, trace)
        if fault:
            assert not result.stdout
        return result.stdout, trace

    data, trace = read(offset + page + 17, 97)
    assert data == payload[page + 17:page + 114]
    assert len(trace) == 4 and all(m == 'GET' and p.startswith(prefix + 'nodes/') and not r
                                   for m, p, r, _ in trace[:3]), trace
    pack = trace[-1][1]
    assert pack.startswith(prefix + 'packs/')
    assert trace[3:] == [('GET', pack, 'bytes=4160-8255', None)], trace
    assert not any(m == 'HEAD' for m, _, _, _ in trace), trace
    hole, trace = read(2**30, 31)
    assert hole == bytes(31) and len(trace) == 1, trace
    for fault in ('total', 'total_low', 'total_unknown', 'status200', 'no_range', 'range_shift',
                  'short_length', 'crc'):
        _, trace = read(offset + page + 17, 97, fault)
        assert trace[-1][2] == 'bytes=4160-8255', (fault, trace)
        assert not any(m == 'HEAD' for m, _, _, _ in trace), (fault, trace)
    print('PASS: sparse pinned read, one page range and no pack HEAD, root-only hole, '
          'wrong total, status, range, length and CRC rejected, no writes')


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as tmp, HTTPServer(('127.0.0.1', 0), Fixture) as server:
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            test(sys.argv[1], sys.argv[2], Path(tmp), server)
        finally:
            server.shutdown()
            thread.join()
