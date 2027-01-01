"""Offline signed HEAD and GET through H5FDopen, with real TLS and dummy keys."""

import hashlib
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import os
from pathlib import Path
import re
import ssl
import subprocess
import sys
import tempfile
import threading

from test_h5objstore import conventional_tip

HOST = 'account.storage.test'
ORIGIN = 'https://' + HOST
PIN = 'HDF5_OBJSTORE_TRUSTED_ENDPOINT'
ACCESS = 'HDF5_OBJSTORE_ENDPOINT_ACCESS_KEY_ID'
SECRET = 'HDF5_OBJSTORE_ENDPOINT_SECRET_ACCESS_KEY'
AWS_HOST = 'test-bucket.s3.us-east-2.amazonaws.com'
CHINA_HOST = 's3.cn-north-1.amazonaws.com.cn'
STORE = 's3://test-bucket/images'


def verify(method, path, headers, host, region, access, secret):
    # Recompute the signature from the received method, raw target and headers, not CRT state.
    assert headers.get_all('Host') == [host]
    assert 'X-Amz-Security-Token' not in headers
    date = headers['X-Amz-Date']
    assert re.fullmatch(r'\d{8}T\d{6}Z', date)
    scope = f'{date[:8]}/{region}/s3/aws4_request'
    auth = headers.get_all('Authorization', [])
    assert len(auth) == 1
    match = re.fullmatch(f'AWS4-HMAC-SHA256 Credential={access}/{scope}, '
                         r'SignedHeaders=([a-z0-9;-]+), Signature=([0-9a-f]{64})', auth[0])
    assert match
    signed, signature = match.groups()
    names = signed.split(';')
    assert names == sorted(set(names)) and {'host', 'x-amz-date'} <= set(names)
    assert ('range' in names) == ('Range' in headers)
    fields = ''.join(f'{name}:{headers[name]}\n' for name in names)
    payload = headers.get('X-Amz-Content-SHA256', 'UNSIGNED-PAYLOAD')
    canonical = f'{method}\n{path}\n\n{fields}\n{signed}\n{payload}'
    digest = hashlib.sha256(canonical.encode()).hexdigest()
    message = f'AWS4-HMAC-SHA256\n{date}\n{scope}\n{digest}'
    key = ('AWS4' + secret).encode()
    for value in scope.split('/'):
        key = hmac.digest(key, value.encode(), 'sha256')
    assert hmac.digest(key, message.encode(), 'sha256').hex() == signature


class Reader(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'
    def log_message(self, *args):
        pass

    def parse_request(self):
        if not super().parse_request():
            return False
        self.server.trace.append((self.command, self.path, self.headers))
        return True

    def do_GET(self):
        server = self.server
        if isinstance(server.fault, int):
            self.send_response(server.fault)
            if server.fault == 307:
                self.send_header('Location', ORIGIN + '/redirect')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        data = server.objects.get(self.path)
        if data is None:
            return self.send_error(404)
        interval = self.headers.get('Range')
        if interval:
            start, end = map(int, re.fullmatch(r'bytes=(\d+)-(\d+)', interval).groups())
            self.send_response(206)
            total = len(data) + (server.fault == 'range')
            self.send_header('Content-Range', f'bytes {start}-{end}/{total}')
            data = data[start:end + 1]
        else:
            self.send_response(200)
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        if self.command == 'GET':
            self.wfile.write(data)

    do_HEAD = do_GET


def exercise(tmp, server):
    openssl, cli, plugins, api, fixture = sys.argv[1:]
    env = {'HOME': str(tmp), 'LC_ALL': 'C', 'AWS_EC2_METADATA_DISABLED': 'true',
           'LD_LIBRARY_PATH': os.getenv('LD_LIBRARY_PATH', '')}
    local = tmp / 'store'
    tip = subprocess.check_output([cli, 'import', fixture, local], env=env, text=True).strip()
    tip = conventional_tip(local, tip)
    objects = {p.relative_to(local).as_posix(): p.read_bytes() for kind in ('commits', 'nodes', 'packs')
               for p in (local / kind).iterdir() if p.is_file()}
    cert, key = tmp / 'cert.pem', tmp / 'key.pem'
    names = ','.join('DNS:' + name for name in (HOST, AWS_HOST, CHINA_HOST))
    subprocess.run([openssl, 'req', '-x509', '-newkey', 'rsa:2048', '-nodes', '-days', '1',
                    '-subj', '/CN=' + HOST, '-addext', 'subjectAltName=' + names,
                    '-out', cert, '-keyout', key], check=True, env=env, capture_output=True)
    tls = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    tls.load_cert_chain(str(cert), str(key))
    tls.set_servername_callback(lambda sock, name, ctx: server.sni.append(name))
    server.socket = tls.wrap_socket(server.socket, server_side=True)
    env.update({PIN: ORIGIN, ACCESS: 'DummyEndpoint', SECRET: 'DummyEndpointSecret',
                'AWS_ACCESS_KEY_ID': 'Ambient', 'AWS_SECRET_ACCESS_KEY': 'AmbientSecret',
                'AWS_SESSION_TOKEN': 'AmbientToken', 'HDF5_PLUGIN_PATH': plugins,
                'TEST_PORT': str(server.server_port), 'TEST_HOST': HOST, 'TEST_CA': str(cert)})
    config = f'commit={tip};region=auto;endpoint={ORIGIN}'

    def run(info=config, store=STORE, changes=None, fault=None, expected=1, managers=0,
            prefix='/test-bucket/images/', region='auto'):
        server.trace, server.sni, server.fault = [], [], fault
        server.objects = {prefix + path: data for path, data in objects.items()}
        child = {**env, **(changes or {})}
        child = {k: v for k, v in child.items() if v is not None}
        p = subprocess.run([api, '--endpoint', store, info], cwd=tmp, env=child, timeout=40 if fault == 'tls' else 8,
                           text=True, capture_output=True)
        assert p.returncode == expected, (info, p.returncode, p.stderr)
        assert p.stderr.count('test: manager') == managers, (info, p.stderr)
        assert not any(s in p.stdout + p.stderr for s in ('Ambient', 'DummyEndpoint', 'Authorization'))
        assert all(name == child['TEST_HOST'] for name in server.sni)
        if not managers:
            assert not server.sni and not server.trace
        creds = ('DummyAWS', 'DummyAWSSecret') if region != 'auto' else (env[ACCESS], env[SECRET])
        for method, path, headers in server.trace:
            assert path in server.objects and method in ('HEAD', 'GET')
            verify(method, path, headers, child['TEST_HOST'], region, *creds)
        return [(method, path, headers.get('Range')) for method, path, headers in server.trace]

    thread = threading.Thread(target=server.serve_forever, daemon=True)
    thread.start()
    try:
        trace = run(expected=0, managers=1)
        assert server.sni and trace[0] == ('GET', '/test-bucket/images/commits/' + tip, None)
        assert '/nodes/' in trace[1][1] and trace[1][0] == 'GET'
        assert '/packs/' in trace[2][1] and trace[2][2] == 'bytes=0-63'
        assert trace[-1] == ('HEAD', trace[2][1], None)
        for fault in (307, 403, 429, 503):
            assert run(fault=fault, managers=1) == trace[:1]
        assert run(fault='range', managers=1) == trace[:3]
        # No HTTP bytes after an untrusted chain or hostname mismatch.
        # Allow for the TLS library's randomized delay on failed handshakes.
        assert not run(changes={'TEST_CA': None}, fault='tls', managers=1) and server.sni
        other = 'other.storage.test'
        assert not run(config.replace(HOST, other), changes={PIN: 'https://' + other,
                                                             'TEST_HOST': other}, fault='tls', managers=1) and server.sni
        for name in (ACCESS, SECRET, PIN):
            for value in (None, '', 'bad value', 'bad\nvalue'):
                run(changes={name: value})
        run(changes={PIN: 'https://' + other})
        run(changes={ACCESS: 'id/scope'})
        for origin in ('', 'http://' + HOST, 'HTTPS://' + HOST, HOST, 'https://', 'https://localhost',
                       'https://127.0.0.1', 'https://[::1]', 'https://user@' + HOST, 'https://a..b',
                       'https://-a.test', 'https://a-.test', 'https://A.test', 'https://a_b.test',
                       'https://a%2eb.test', 'https://' + 'a' * 64 + '.test', 'https://' + 'abc.' * 64 + 'test',
                       *(ORIGIN + tail for tail in ('.', '/', '/path', ':443', ':123', '?q', '#f', ' ', '\r\n'))):
            run(config.replace(ORIGIN, origin), changes={PIN: origin})
        for info in (config + ';endpoint=' + ORIGIN, config + ';loopback-port=1',
                     config.replace(';region=auto', ''), config.replace('auto', 'us-east-2'),
                     config.split(';endpoint=')[0], config + ';secret=bad'):
            run(info)
        for store in (local, 's3://bad.-bucket/images', STORE + '/../x', STORE + '?query'):
            run(store=store)
        # Even with the endpoint environment present, ordinary AWS selects the default chain
        # (stubbed by the test plugin), its own signing region and original addressing rules.
        for host, region, store, prefix in ((AWS_HOST, 'us-east-2', STORE, '/images/'),
                                            (CHINA_HOST, 'cn-north-1', 's3://test.bucket/images',
                                             '/test.bucket/images/')):
            aws = run(f'commit={tip};region={region}', store, {'TEST_AWS': '1', 'TEST_HOST': host},
                      expected=0, managers=1, prefix=prefix, region=region)
            assert aws[0] == ('GET', prefix + 'commits/' + tip, None)
    finally:
        server.shutdown()
        thread.join()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as directory, ThreadingHTTPServer(('127.0.0.1', 0), Reader) as listener:
        exercise(Path(directory), listener)
