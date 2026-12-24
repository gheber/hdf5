"""Exercise the actual CLI with local files or an anonymous loopback S3 endpoint."""

import fcntl
import hashlib
from http.server import BaseHTTPRequestHandler, HTTPServer
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading


class S3(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def reply(self, status, data=b'', interval=None):
        self.send_response(status)
        self.send_header('Connection', 'close')
        self.send_header('Content-Length', str(len(data)))
        if interval:
            self.send_header('Content-Range', interval)
        self.end_headers()
        if self.command != 'HEAD':
            self.wfile.write(data)

    def do_PUT(self):
        body = self.rfile.read(int(self.headers['Content-Length']))
        self.server.puts.append(self.path)
        if self.headers.get('If-None-Match') != '*':
            return self.reply(400)
        if self.path in self.server.objects:
            return self.reply(412)
        self.server.objects[self.path] = body
        self.reply(200)

    def do_GET(self):
        self.server.reads.append(self.path)
        data = self.server.objects.get(self.path)
        if data is None:
            return self.reply(404)
        if 'Range' not in self.headers:
            return self.reply(200, data)
        first, last = map(int, re.fullmatch(r'bytes=(\d+)-(\d+)', self.headers['Range']).groups())
        if not first <= last < len(data):
            return self.reply(416)
        self.reply(206, data[first:last + 1], f'bytes {first}-{last}/{len(data)}')

    do_HEAD = do_GET

    def log_request(self, *args):
        if ('Authorization' in self.headers or 'X-Amz-Security-Token' in self.headers or
                not re.fullmatch(r'/test-bucket/images/(packs|nodes|commits)/[0-9a-f]{64}', self.path)):
            self.server.unexpected.append(self.command)


def commit_variant(original, case):
    # Preserve both CRC32C fields so export reaches the binding or image check.
    def crc32c(data):
        crc = 0xffffffff
        for byte in data:
            crc ^= byte
            for _ in range(8):
                crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
        return struct.pack('<I', crc ^ 0xffffffff)

    body = bytearray(original[:-4])
    if case == 'signature':
        struct.pack_into('<Q', body, 64, 8)  # Logical EOF, just the signature.
    elif case == 'base':
        body[12] |= 2  # has_base, even though all pages are native.
        struct.pack_into('<Q', body, 112, 64)
        assert body[176:182] == b'\x04\x00main'
        body[182:184] = b'\x04\x00base'
    else:
        assert case == 'onion'
        body[8] = 2  # v2, one Onion descriptor without a base.
        body[152] = 1
        body.extend(struct.pack('<B3xQ32xHH', 1, 64, 5, 0) + b'onion')
    struct.pack_into('<I', body, 156, len(body) - 176)
    body[172:176] = crc32c(body[:172])
    return bytes(body) + crc32c(body)


def exercise(tmp, server=None):
    store = tmp / 'store'
    options = []
    if server:
        store = 's3://test-bucket/images'
        options = ['--region', 'us-east-1', '--loopback-port', str(server.server_port)]
    env = {'HOME': str(tmp), 'TMPDIR': str(tmp), 'AWS_EC2_METADATA_DISABLED': 'true',
           'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}

    def run(*args, error=None):
        p = subprocess.run([sys.argv[1], *args, *options], env=env, timeout=15,
                           capture_output=True, text=True)
        assert p.returncode == (1 if error else 0), (args, p.returncode, p.stderr)
        if error:
            assert not p.stdout and error in p.stderr, (args, p.stdout, p.stderr)
        return p.stdout.strip()

    invalid = tmp / 'invalid.h5'
    invalid.write_bytes(b'not HDF5')
    output = tmp / 'output.h5'
    run('import', invalid, store, error='not an accessible HDF5 file')
    fixtures = Path(sys.argv[2])
    compressed = fixtures / 'h5repack_deflate.h5'
    extended = tmp / 'extended.h5'
    extended.write_bytes(compressed.read_bytes()[:8])
    run('import', extended, store, error='not an accessible HDF5 file')
    with extended.open('wb') as f:
        f.write(compressed.read_bytes())
        f.truncate((16 << 30) + 1)
    run('import', extended, store, error='exceeds 16 GiB import limit')
    extended.write_bytes(compressed.read_bytes() + bytes(range(256)) * 32768)
    with extended.open('rb') as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        env['HDF5_USE_FILE_LOCKING'] = 'FALSE'
        run('import', extended, store, error='cannot lock HDF5 file')
        del env['HDF5_USE_FILE_LOCKING']
    if server:
        assert not server.puts and not server.reads
    else:
        assert not store.exists()
    for source in (fixtures / 'twithub.h5', compressed, extended):
        tip = run('import', source, store)
        assert re.fullmatch('[0-9a-f]{64}', tip), tip
        if server:
            assert server.puts[-1] == '/test-bucket/images/commits/' + tip, server.puts
            for key, data in server.objects.items():
                assert key.endswith('/' + hashlib.sha256(data).hexdigest()), key
            server.puts.clear()
            server.reads.clear()
        run('export', store, tip, invalid, error='output exists')
        assert invalid.read_bytes() == b'not HDF5'
        run('export', store, tip, output)
        assert output.read_bytes() == source.read_bytes(), source
        output.unlink()
        if server:
            assert not server.puts, 'export wrote to S3'

    if server:
        # Count HEADs as well as range reads. Coalescing should need fewer
        # requests than there are pages, even across the pack boundary.
        packs = [path for path in server.reads if '/packs/' in path]
        assert len(set(packs)) == 2 and len(packs) < 128, len(packs)
        last = packs[-1]
        data = server.objects[last]
        server.objects[last] = data[:-1] + bytes([data[-1] ^ 1])
        run('export', store, tip, output, error='pack page checksum mismatch')
        assert not output.exists() and not list(tmp.glob('.h5objstore-*'))
        server.objects[last] = data

        prefix = '/test-bucket/images/commits/'
        for case in ('signature', 'base', 'onion'):
            body = commit_variant(server.objects[prefix + tip], case)
            variant = hashlib.sha256(body).hexdigest()
            server.objects[prefix + variant] = body
            server.reads.clear()
            error = 'not an accessible HDF5 file' if case == 'signature' else 'self-contained commit'
            run('export', store, variant, output, error=error)
            assert not output.exists() and not list(tmp.glob('.h5objstore-*')), case
            if case != 'signature':
                assert set(server.reads) == {prefix + variant}, server.reads
        assert not server.puts, 'failed export wrote to S3'

        # A 412 on an existing pack must not be accepted without checking its bytes.
        for key, data in server.objects.items():
            if '/packs/' in key:
                server.objects[key] = bytes(len(data))
        run('import', source, store, error='S3 verification failed')
        assert len(server.puts) == 1 and '/packs/' in server.puts[0], server.puts
        assert not server.unexpected, server.unexpected


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        if sys.argv[3] == 'local':
            exercise(Path(directory))
        else:
            with HTTPServer(('127.0.0.1', 0), S3) as http:
                http.objects, http.puts, http.reads, http.unexpected = {}, [], [], []
                thread = threading.Thread(target=http.serve_forever)
                thread.start()
                try:
                    exercise(Path(directory), http)
                finally:
                    http.shutdown()
                    thread.join()
