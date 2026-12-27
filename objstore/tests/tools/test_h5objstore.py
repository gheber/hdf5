"""Exercise the actual CLI with local files or an anonymous loopback S3 endpoint."""

import fcntl
import hashlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import threading
import time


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
        server = self.server
        with server.lock:
            server.active += 1
            server.peak = max(server.peak, server.active)
        try:
            body = self.rfile.read(int(self.headers['Content-Length']))
            # Hold the handler open so that overlapping requests are really observed.
            time.sleep(0.05)
            with server.lock:
                server.puts.append(self.path)
                if self.headers.get('If-None-Match') != '*':
                    status = 400
                elif self.path in server.objects:
                    status = 412
                else:
                    server.objects[self.path] = body
                    status = 200
        finally:
            with server.lock:
                server.active -= 1
        self.reply(status)

    def do_GET(self):
        with self.server.lock:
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
            with self.server.lock:
                self.server.unexpected.append(self.command)


def crc32c(data):
    crc = 0xffffffff
    for byte in data:
        crc ^= byte
        for _ in range(8):
            crc = (crc >> 1) ^ (0x82f63b78 if crc & 1 else 0)
    return struct.pack('<I', crc ^ 0xffffffff)


def conventional_tip(server, tip):
    # These imports have a single sparse root. Reuse its original bitmap header
    # and expand compact ordinals into conventional page slots for range tests.
    def read(key):
        if isinstance(server, Path):
            return (server / key).read_bytes()
        return server.objects['/test-bucket/images/' + key]

    def put(kind, data):
        digest = hashlib.sha256(data).hexdigest()
        key = kind + '/' + digest
        if isinstance(server, Path):
            (server / key).write_bytes(data)
        else:
            server.objects['/test-bucket/images/' + key] = data
        return digest

    body = bytearray(read('commits/' + tip)[:-4])
    leaf = read('nodes/' + body[80:112].hex())
    assert leaf[:8] == b'X5OSNOD1' and leaf[10] == 0
    packs = []
    pos = 36
    for _ in range(struct.unpack_from('<I', leaf, 32)[0]):
        key, stride, pages = struct.unpack_from('<32sII', leaf, pos)
        packs.append((key, stride))
        pos += 40 + 4 * pages
    bitmap = bytearray(32)
    slots = bytearray()
    for slot, index, ordinal in struct.iter_unpack('<HHI', leaf[pos:]):
        bitmap[slot // 8] |= 1 << (slot % 8)
        key, stride = packs[index]
        slots.extend(struct.pack('<B7x32sQ', 2, key, 64 + ordinal * stride))
    assert crc32c(bitmap) == leaf[16:20]
    node = b'H' + leaf[1:32] + bitmap + slots
    body[80:112] = bytes.fromhex(put('nodes', node))
    body[48:64] = os.urandom(16)
    body[172:176] = crc32c(body[:172])
    return put('commits', bytes(body) + crc32c(body))


def commit_variant(original, case):
    # Preserve both CRC32C fields so export reaches the binding or image check.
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
    # About 40 MiB: several packs, so that several uploads are really in flight together.
    large = tmp / 'large.h5'
    large.write_bytes(compressed.read_bytes() + bytes(range(256)) * (40 << 12))
    with extended.open('rb') as f:
        fcntl.flock(f, fcntl.LOCK_EX)
        env['HDF5_USE_FILE_LOCKING'] = 'FALSE'
        run('import', extended, store, error='cannot lock HDF5 file')
        del env['HDF5_USE_FILE_LOCKING']
    if server:
        assert not server.puts and not server.reads
    else:
        assert not store.exists()
    for source in (fixtures / 'twithub.h5', compressed, large, extended):
        if server:
            server.peak = 0
        tip = run('import', source, store)
        assert re.fullmatch('[0-9a-f]{64}', tip), tip
        if server:
            assert server.puts[-1] == '/test-bucket/images/commits/' + tip, server.puts
            # The tip commit is sent alone, after every other object.
            assert [p for p in server.puts if '/commits/' in p].count(server.puts[-1]) == 1
            if source == large:
                packs = [p for p in server.puts if '/packs/' in p]
                assert len(packs) >= 3 and server.peak > 1, (len(packs), server.peak)
            for key, data in server.objects.items():
                assert key.endswith('/' + hashlib.sha256(data).hexdigest()), key
            server.puts.clear()
            server.reads.clear()
        run('export', store, tip, invalid, error='output exists')
        assert invalid.read_bytes() == b'not HDF5'
        run('export', store, tip, output)
        assert output.read_bytes() == source.read_bytes(), source
        output.unlink()
        if source == large:
            # Several 8 MiB segments and an eof that is not a page multiple.
            assert len(source.read_bytes()) > 4 * (8 << 20) and len(source.read_bytes()) % (1 << 16)
            kept = list(server.reads) if server else None
            for width in ('1', '2', '3', '8'):
                run('export', store, tip, output, '--width', width)
                assert output.read_bytes() == source.read_bytes(), (source, width)
                output.unlink()
            if server:
                server.reads[:] = kept  # The coalescing check below counts the serial export only.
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
        # Compact reads trust the mapping; conventional reads require the physical CRC.
        run('export', store, tip, output)
        assert output.read_bytes() == source.read_bytes()
        output.unlink()
        run('export', store, conventional_tip(server, tip), output, error='pack page checksum mismatch')
        assert not output.exists() and not list(tmp.glob('.h5objstore-*'))
        server.objects[last] = data[:64] + bytes([data[64] ^ 1]) + data[65:]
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
        server.puts.clear()
        run('import', source, store, error='S3 verification failed')
        # Several objects may be sent before the first failure is seen. The genesis commit is an
        # ordinary object and may be among them, but the tip commit (a second commit) never is.
        commits = [path for path in server.puts if '/commits/' in path]
        assert server.puts and len(commits) <= 1, server.puts
        assert not server.unexpected, server.unexpected


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory:
        if sys.argv[3] == 'local':
            exercise(Path(directory))
        else:
            with ThreadingHTTPServer(('127.0.0.1', 0), S3) as http:
                http.daemon_threads = True
                http.lock = threading.Lock()
                http.objects, http.puts, http.reads, http.unexpected = {}, [], [], []
                http.active = http.peak = 0
                thread = threading.Thread(target=http.serve_forever)
                thread.start()
                try:
                    exercise(Path(directory), http)
                finally:
                    http.shutdown()
                    thread.join()
