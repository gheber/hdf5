#!/usr/bin/env python3
"""List the commit IDs stored in an objstore store, one per line, sorted.

    list_commits.py STORE [--region REGION] [--verbose]

STORE is a local store directory or s3://bucket/prefix. A commit is any object whose key is exactly
commits/<64 lowercase hex digits> under the store root, whether or not a ref points at it. That
includes commits written by `h5objstore import`, which writes no ref. By default commit payloads are
never read.

--verbose reads every commit object (a local file, or `aws s3api get-object` with a bounded range)
and prints one line per commit: ID, parent ID (`<none>` for a root commit) and the logical size in
bytes, separated by tabs. The size is the `eof` field of the commit, as laid out in
docs/store-format.md (Commit). Each object must hash to its own ID and must pass the same header,
CRC-32C and field checks as `decode_commit` in src/store/format.cpp, or the run fails. Needs also
s3:GetObject on S3.

S3 is listed with the AWS CLI (`aws s3api list-objects-v2`, one request per page, restricted to the
`<prefix>/commits/` key prefix), so it needs only s3:ListBucket and the CLI's own credential chain.
The tool never writes. Any unexpected entry under commits/, a failed listing or malformed CLI
output is an error: exit 1, a message on standard error and nothing on standard output.
"""

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
import hashlib
import struct

KEY = re.compile(r'[0-9a-f]{64}')
BUCKET = re.compile(r'[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]')
PREFIX_CHARS = re.compile(r'[A-Za-z0-9._~/-]+')


HEADER, CRC_BYTES, MAX_VAR_V1, MAX_VAR_V2 = 176, 4, 9479, 9479 + 48 + 4096 + 1024
MAX_COMMIT = HEADER + MAX_VAR_V2 + CRC_BYTES
BRANCH = re.compile(r'[A-Za-z0-9_-][A-Za-z0-9._-]{0,254}')


class Failure(Exception):
    pass


def _crc_table():
    table = []
    for i in range(256):
        c = i
        for _ in range(8):
            c = (c >> 1) ^ (0x82F63B78 if c & 1 else 0)
        table.append(c)
    return table


CRC_TABLE = _crc_table()


def crc32c(data):
    c = 0xFFFFFFFF
    for b in data:
        c = CRC_TABLE[(c ^ b) & 0xFF] ^ (c >> 8)
    return c ^ 0xFFFFFFFF


def valid_text(raw):
    if b'\0' in raw:
        return False
    try:
        raw.decode('utf-8')
    except UnicodeDecodeError:
        return False
    return True


def valid_version(raw):
    return len(raw) <= 1024 and valid_text(raw)


def valid_key(raw):
    if not 1 <= len(raw) <= 4096 or b'\\' in raw or not valid_text(raw):
        return False
    return all(seg not in (b'', b'.', b'..') for seg in raw.split(b'/'))


def decode_commit(cid, data):
    """Mirror of decode_commit() in src/store/format.cpp, plus the ID digest. Returns (parent, eof)."""
    if len(data) < HEADER:
        raise ValueError('short commit header')
    if data[:8] != b'H5OSCOM1' or struct.unpack_from('<I', data, 172)[0] != crc32c(data[:172]):
        raise ValueError('invalid commit header')
    version, = struct.unpack_from('<H', data, 8)
    page_log2, height, flags = data[10], data[11], struct.unpack_from('<I', data, 12)[0]
    ext_count, var_bytes = struct.unpack_from('<II', data, 152)
    v2 = version == 2
    if version not in (1, 2, 3, 4) or not 5 <= page_log2 <= 16 or height > 8 or flags & ~7 \
            or any(data[160:172]) or ext_count != (1 if v2 else 0) \
            or not (58 if v2 else 9) <= var_bytes <= (MAX_VAR_V2 if v2 else MAX_VAR_V1):
        raise ValueError('invalid commit header fields')
    total = HEADER + var_bytes + CRC_BYTES
    if len(data) < total:
        raise ValueError('short commit')
    if len(data) > total:
        raise ValueError('commit is longer than its header says')
    if hashlib.sha256(data).hexdigest() != cid:
        raise ValueError('digest does not match the commit ID')
    if struct.unpack_from('<I', data, total - 4)[0] != crc32c(data[:total - 4]):
        raise ValueError('invalid commit checksum')

    zero32 = bytes(32)
    parent = data[16:48]
    if flags & 1:
        if parent == zero32:
            raise ValueError('zero parent ID')
    elif parent != zero32:
        raise ValueError('unexpected parent ID')
    if not any(data[48:64]):
        raise ValueError('zero operation ID')
    if (height == 0) != (data[80:112] == zero32):
        raise ValueError('inconsistent commit root')
    eof, base_limit = struct.unpack_from('<QQ', data, 64)
    if version >= 3:
        if page_log2 != 12 or flags & ~1 or not eof or not 1 <= height <= 7:
            raise ValueError('invalid scoped commit')
        if version == 3 and eof > 1 << (12 + 8 * height):
            raise ValueError('invalid scoped tree span')
        if version == 4 and (height != 1 or eof > 3061 * 4096):
            raise ValueError('invalid dense root span')
    base_size, = struct.unpack_from('<Q', data, 112)
    has_base, has_digest = bool(flags & 2), bool(flags & 4)
    digest = data[120:152]
    if not has_base and (base_size or has_digest):
        raise ValueError('unexpected base fields')
    if has_digest != (digest != zero32):
        raise ValueError('invalid base digest')
    if has_base:
        if base_limit > eof or base_limit > base_size:
            raise ValueError('invalid base binding')
    elif base_limit:
        raise ValueError('invalid base binding')

    tail = data[HEADER:total - 4]
    fields = []
    for _ in range(4):
        if len(tail) < 2:
            raise ValueError('invalid commit strings')
        n, = struct.unpack_from('<H', tail)
        if len(tail) < 2 + n:
            raise ValueError('invalid commit strings')
        fields.append(tail[2:2 + n])
        tail = tail[2 + n:]
    branch, key, base_version, provenance = fields
    if not BRANCH.fullmatch(branch.decode('latin-1')) or branch.startswith(b'.'):
        raise ValueError('invalid branch name')
    if has_base:
        if not valid_key(key) or not valid_version(base_version):
            raise ValueError('invalid base key or version')
    elif key or base_version:
        raise ValueError('invalid commit strings')
    if len(provenance) > 4096 or not valid_text(provenance):
        raise ValueError('invalid provenance')
    if v2:
        if len(tail) < 48 or tail[0] != 1 or tail[1] > 1 or any(tail[2:4]):
            raise ValueError('invalid Onion binding')
        size, = struct.unpack_from('<Q', tail, 4)
        klen, vlen = struct.unpack_from('<HH', tail, 44)
        sha = tail[12:44]
        if len(tail) != 48 + klen + vlen or size < 60 or (tail[1] == 1) != (sha != zero32) \
                or not valid_key(tail[48:48 + klen]) or not valid_version(tail[48 + klen:]):
            raise ValueError('invalid Onion binding')
        if has_base and has_digest != (tail[1] == 1):
            raise ValueError('invalid Onion digest pair')
    elif tail:
        raise ValueError('unexpected commit data')
    return (None if not flags & 1 else parent.hex()), eof


def read_local(root, cid):
    path = os.path.join(root, 'commits', cid)
    try:
        with open(path, 'rb') as f:
            return f.read(MAX_COMMIT + 1)
    except OSError as e:
        raise Failure(f'cannot read {path}: {e.strerror}')


def read_s3(bucket, prefix, region, cid):
    with tempfile.TemporaryDirectory() as d:
        out = os.path.join(d, 'object')
        cmd = ['aws', 's3api', 'get-object', '--bucket', bucket, '--key', f'{prefix}/commits/{cid}',
               '--range', f'bytes=0-{MAX_COMMIT}']
        if region:
            cmd += ['--region', region]
        cmd.append(out)
        p = run_aws(cmd)
        if p.returncode:
            raise Failure(f'aws failed with status {p.returncode}: {p.stderr.strip()}')
        try:
            with open(out, 'rb') as f:
                return f.read(MAX_COMMIT + 1)
        except OSError as e:
            raise Failure(f'aws wrote no object for {cid}: {e.strerror}')


def run_aws(cmd):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=120)
    except FileNotFoundError:
        raise Failure('the AWS CLI (aws) is not installed')
    except subprocess.TimeoutExpired:
        raise Failure('aws timed out')


def list_local(root):
    root = os.path.join(root, 'commits')
    ids = []
    try:
        entries = list(os.scandir(root))
    except OSError as e:
        raise Failure(f'cannot list {root}: {e.strerror}')
    for entry in entries:
        if not KEY.fullmatch(entry.name) or not entry.is_file(follow_symlinks=False):
            raise Failure(f'unexpected entry in {root}: {entry.name!r}')
        ids.append(entry.name)
    return ids


def parse_s3(uri):
    rest = uri[len('s3://'):].rstrip('/')
    bucket, _, prefix = rest.partition('/')
    if not BUCKET.fullmatch(bucket) or not prefix:
        raise Failure('expected s3://bucket/prefix with a nonempty prefix')
    if not PREFIX_CHARS.fullmatch(prefix) or any(p in ('', '.', '..') for p in prefix.split('/')):
        raise Failure('invalid S3 prefix')
    return bucket, prefix


def list_s3(uri, region):
    bucket, prefix = parse_s3(uri)
    key_prefix = prefix + '/commits/'
    ids, token = [], None
    while True:
        cmd = ['aws', 's3api', 'list-objects-v2', '--bucket', bucket, '--prefix', key_prefix,
               '--no-paginate', '--output', 'json']
        if region:
            cmd += ['--region', region]
        if token:
            cmd += ['--continuation-token', token]
        p = run_aws(cmd)
        if p.returncode:
            raise Failure(f'aws failed with status {p.returncode}: {p.stderr.strip()}')
        try:
            page = json.loads(p.stdout) if p.stdout.strip() else {}
            contents = page.get('Contents') or []  # An empty page has no Contents key, or null.
            keys = [item['Key'] for item in contents]
            token = page.get('NextContinuationToken') if page.get('IsTruncated') else None
            if not all(isinstance(k, str) for k in keys) or (token is not None and not isinstance(token, str)):
                raise TypeError
            if page.get('IsTruncated') and not token:
                raise Failure('truncated listing without a continuation token')
        except (ValueError, TypeError, KeyError, AttributeError):
            raise Failure('malformed aws output')
        for key in keys:
            name = key[len(key_prefix):] if key.startswith(key_prefix) else None
            if name == '':
                continue  # A console-created folder marker for commits/ itself.
            if name is None or not KEY.fullmatch(name):
                raise Failure(f'unexpected key {key!r}')
            ids.append(name)
        if not token:
            return ids


def main(argv):
    ap = argparse.ArgumentParser(description='List commit IDs of an objstore store.')
    ap.add_argument('store', help='local directory or s3://bucket/prefix')
    ap.add_argument('--region', help='AWS region (S3 only; default: the AWS CLI configuration)')
    ap.add_argument('--verbose', action='store_true',
                    help='read each commit and print ID, parent ID (<none> for a root) and logical bytes')
    args = ap.parse_args(argv)
    try:
        if args.store.startswith('s3://'):
            ids = sorted(set(list_s3(args.store, args.region)))  # A key repeated across pages is one commit.
            bucket, prefix = parse_s3(args.store)
            read = lambda cid: read_s3(bucket, prefix, args.region, cid)
        elif '://' in args.store or args.region:
            raise Failure('--region and URIs apply only to s3://bucket/prefix')
        else:
            ids = sorted(set(list_local(args.store)))
            read = lambda cid: read_local(args.store, cid)
        lines = []
        for cid in ids:
            if not args.verbose:
                lines.append(cid)
                continue
            try:
                parent, eof = decode_commit(cid, read(cid))
            except ValueError as e:
                raise Failure(f'malformed commit {cid}: {e}')
            lines.append(f'{cid}\t{parent or "<none>"}\t{eof}')
    except Failure as e:
        print(f'list_commits: {e}', file=sys.stderr)
        return 1
    sys.stdout.write(''.join(line + '\n' for line in lines))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
