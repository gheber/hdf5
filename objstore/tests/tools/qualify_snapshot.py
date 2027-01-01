"""Opt-in Banana snapshot qualification. See qualify_snapshot.md."""

import argparse
from contextlib import contextmanager
from datetime import datetime, timedelta, timezone
from hashlib import sha256
import hmac
from http.client import HTTPSConnection
from http.server import BaseHTTPRequestHandler, HTTPServer
from ipaddress import ip_address
import json
from pathlib import Path
import re
import ssl
import subprocess
import tempfile
import threading

from botocore.auth import S3SigV4Auth
from botocore.awsrequest import AWSRequest
from botocore.credentials import Credentials
from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec


SOURCE = Path.home() / 'Banana-1_UDAR_NWDF_v2.h5'
PIN = 'c63f1ebb57f529820ff43f18c8050fc85c40ebf51639cd6786ddad273d3fc505'
HOST = '127.0.0.1'
PREFIX = '/offline-bucket/banana/'
ACCESS, SECRET = 'offline-dummy', 'offline-dummy-secret'
MAX_OBJECT = 10 << 20
HEX = r'[0-9a-f]{64}'


def digest(data):
    return sha256(data).hexdigest()


def manifest(store, tip, max_count=16, max_bytes=32 << 20):
    if not re.fullmatch(HEX, tip):
        raise ValueError('invalid tip')
    # Select from a fresh CLI import, not a history or a mutable ref tree.
    paths = sorted((store / 'packs').iterdir()) + sorted((store / 'nodes').iterdir())
    paths.append(store / 'commits' / tip)
    if len(paths) > max_count:
        raise ValueError('count cap')
    entries = []
    total = 0
    for path in paths:
        if not re.fullmatch(HEX, path.name) or path.is_symlink() or not path.is_file():
            raise ValueError('invalid object')
        size = path.stat().st_size
        total += size
        if not 0 < size <= MAX_OBJECT or total > max_bytes:
            raise ValueError('byte cap')
        if digest(path.read_bytes()) != path.name:
            raise ValueError('local digest mismatch')
        entries.append({'key': path.relative_to(store).as_posix(), 'bytes': size, 'sha256': path.name})
    return {'prefix': PREFIX, 'tip': tip, 'source_sha256': PIN, 'count': len(entries),
            'bytes': total, 'objects': entries}


def authentic(request, body):
    # Reconstruct the exact restricted SigV4 request without botocore.
    headers = request.headers
    stamp = headers.get('X-Amz-Date', '')
    if not re.fullmatch(r'[0-9]{8}T[0-9]{6}Z', stamp):
        return False
    fields = {'host': f'{HOST}:{request.server.server_port}',
              'x-amz-content-sha256': digest(body), 'x-amz-date': stamp}
    if request.command == 'PUT':
        fields['if-none-match'] = '*'
    if 'X-Amz-Security-Token' in headers or any(headers.get_all(k) != [v] for k, v in fields.items()):
        return False
    names = ';'.join(sorted(fields))
    block = ''.join(f'{k}:{fields[k]}\n' for k in sorted(fields))
    canonical = '\n'.join([request.command, request.path, '', block, names, digest(body)])
    scope = stamp[:8] + '/auto/s3/aws4_request'
    message = '\n'.join(['AWS4-HMAC-SHA256', stamp, scope, digest(canonical.encode())])
    key = ('AWS4' + SECRET).encode()
    for part in scope.split('/'):
        key = hmac.digest(key, part.encode(), 'sha256')
    signature = hmac.digest(key, message.encode(), 'sha256').hex()
    expected = (f'AWS4-HMAC-SHA256 Credential={ACCESS}/{scope}, '
                f'SignedHeaders={names}, Signature={signature}')
    return hmac.compare_digest(headers.get('Authorization', ''), expected)


class Fixture(BaseHTTPRequestHandler):
    def reply(self, status, data=b''):
        self.send_response(status)
        if status == 307:
            self.send_header('Location', '/forbidden')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_PUT(self):
        server = self.server
        server.trace.append((self.command, self.path))
        if not re.fullmatch(re.escape(PREFIX) + r'(packs|nodes|commits)/' + HEX, self.path):
            return self.reply(400)
        path = server.root / self.path[len(PREFIX):]
        size = int(self.headers.get('Content-Length', '0'))
        if not 0 <= size <= MAX_OBJECT:
            return self.reply(413)
        body = self.rfile.read(size)
        if not authentic(self, body):
            return self.reply(403)
        if server.fault == 'redirect':
            return self.reply(307)
        if self.command == 'GET':
            data = path.read_bytes()
            if server.fault == 'corrupt':
                data = bytes([data[0] ^ 1]) + data[1:]
            return self.reply(200, data)
        if digest(body) != path.name:
            return self.reply(400)
        path.parent.mkdir(parents=True, exist_ok=True)
        try:
            with path.open('xb') as output:
                output.write(body)
        except FileExistsError:
            return self.reply(412)
        self.reply(200)

    do_GET = do_PUT

    def log_request(self, *args):
        pass


@contextmanager
def loopback(tmp):
    key = ec.generate_private_key(ec.SECP256R1())
    name = x509.Name([x509.NameAttribute(x509.NameOID.COMMON_NAME, HOST)])
    now = datetime.now(timezone.utc)
    cert = (x509.CertificateBuilder().subject_name(name).issuer_name(name)
            .public_key(key.public_key()).serial_number(x509.random_serial_number())
            .not_valid_before(now - timedelta(minutes=1)).not_valid_after(now + timedelta(hours=1))
            .add_extension(x509.SubjectAlternativeName([x509.IPAddress(ip_address(HOST))]), False)
            .sign(key, hashes.SHA256()))
    pem = tmp / 'fixture.pem'
    pem.write_bytes(cert.public_bytes(serialization.Encoding.PEM) + key.private_bytes(
        serialization.Encoding.PEM, serialization.PrivateFormat.PKCS8, serialization.NoEncryption()))
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(pem)
    client = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
    client.load_verify_locations(cadata=cert.public_bytes(serialization.Encoding.PEM).decode())
    with HTTPServer((HOST, 0), Fixture) as server:
        server.socket = tls.wrap_socket(server.socket, server_side=True)
        thread = threading.Thread(target=server.serve_forever)
        thread.start()
        try:
            yield server, client
        finally:
            server.shutdown()
            thread.join()


def exchange(port, tls, path, body=None, tamper=False):
    method = 'GET' if body is None else 'PUT'
    headers = {} if body is None else {'If-None-Match': '*'}
    request = AWSRequest(method=method, url=f'https://{HOST}:{port}{path}', headers=headers, data=body)
    S3SigV4Auth(Credentials(ACCESS, SECRET), 's3', 'auto').add_auth(request)
    headers = dict(request.headers)
    if tamper:
        headers['Authorization'] += '0'
    # Single direct connection: no SDK credential chain, proxies, retries or redirects.
    conn = HTTPSConnection(HOST, port, context=tls, timeout=10)
    try:
        conn.request(method, path, body, headers)
        response = conn.getresponse()
        if response.status != 200:
            raise ValueError(f'HTTP {response.status}')
        return response.read(MAX_OBJECT + 1)
    finally:
        conn.close()


def publish(store, plan, port, tls, tamper=False):
    for entry in plan['objects']:
        path = PREFIX + entry['key']
        exchange(port, tls, path, (store / entry['key']).read_bytes(), tamper)
        received = exchange(port, tls, path)
        if len(received) != entry['bytes'] or digest(received) != entry['sha256']:
            raise ValueError('GET digest mismatch')


def expect_error(message, function, *args, **kwargs):
    try:
        function(*args, **kwargs)
    except ValueError as error:
        if str(error) != message:
            raise
    else:
        raise AssertionError(f'expected {message}')


def qualify(cli, tmp):
    def run(*args):
        return subprocess.check_output([cli, *args], env={'HOME': str(tmp), 'TMPDIR': str(tmp)},
                                       timeout=60, text=True).strip()

    original = SOURCE.read_bytes()
    if digest(original) != PIN:
        raise ValueError('wrong Banana SHA256')
    source = tmp / SOURCE.name
    source.write_bytes(original)
    store = tmp / 'import'
    tip = run('import', source, store)
    plan = manifest(store, tip)
    expect_error('count cap', manifest, store, tip, max_count=plan['count'] - 1)
    expect_error('byte cap', manifest, store, tip, max_bytes=plan['bytes'] - 1)
    trace = [(method, PREFIX + obj['key']) for obj in plan['objects'] for method in ('PUT', 'GET')]
    faults = {'conflict': 'HTTP 412', 'corrupt': 'GET digest mismatch',
              'redirect': 'HTTP 307', 'bad_signature': 'HTTP 403'}
    with loopback(tmp) as (server, tls):
        for fault in [*faults, 'received']:
            server.root, server.fault, server.trace = tmp / fault, fault, []
            first = server.root / plan['objects'][0]['key']
            if fault == 'conflict':
                first.parent.mkdir(parents=True)
                first.write_bytes(b'existing')
            args = store, plan, server.server_port, tls
            if fault in faults:
                expect_error(faults[fault], publish, *args, tamper=fault == 'bad_signature')
                if server.trace != trace[:2 if fault == 'corrupt' else 1]:
                    raise AssertionError(f'unexpected requests after {fault}')
                if fault == 'conflict' and first.read_bytes() != b'existing':
                    raise AssertionError('overwrote conflicting object')
            else:
                publish(*args)
                if server.trace != trace:
                    raise AssertionError('unexpected publication order')
    # The local backend requires its sequence counter even for read-only export.
    meta = tmp / 'received' / '.meta'
    for directory in store.rglob('*'):
        if directory.is_dir():
            (tmp / 'received' / directory.relative_to(store)).mkdir(parents=True, exist_ok=True)
    (tmp / 'received' / '.lock').touch()
    (meta / 'token_seq').write_bytes((store / '.meta' / 'token_seq').read_bytes())
    output = tmp / 'export.h5'
    run('export', tmp / 'received', tip, output)
    if output.read_bytes() != original:
        raise AssertionError('export differs from Banana')
    return plan, {'result': 'pass', 'tip': tip, 'identical_bytes': len(original),
                  'verified_requests': len(trace), 'negative_tests': [*faults, 'count cap', 'byte cap']}


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('h5objstore', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as directory:
        plan, report = qualify(args.h5objstore.resolve(), Path(directory))
    for name, data in [('manifest', plan), ('report', report)]:
        (args.output / f'{name}.json').write_text(json.dumps(data, indent=2) + '\n')
    print(json.dumps(report))
