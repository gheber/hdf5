#!/usr/bin/env python3
"""List the commit IDs stored in an objstore store, one per line, sorted.

    list_commits.py STORE [--region REGION]

STORE is a local store directory or s3://bucket/prefix. A commit is any object whose key is exactly
commits/<64 lowercase hex digits> under the store root, whether or not a ref points at it. That
includes commits written by `h5objstore import`, which writes no ref. Commit payloads are never read.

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

KEY = re.compile(r'[0-9a-f]{64}')
BUCKET = re.compile(r'[a-z0-9][a-z0-9.-]{1,61}[a-z0-9]')
PREFIX_CHARS = re.compile(r'[A-Za-z0-9._~/-]+')


class Failure(Exception):
    pass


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
        try:
            p = subprocess.run(cmd, capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=120)
        except FileNotFoundError:
            raise Failure('the AWS CLI (aws) is not installed')
        except subprocess.TimeoutExpired:
            raise Failure('aws timed out')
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
    args = ap.parse_args(argv)
    try:
        if args.store.startswith('s3://'):
            ids = list_s3(args.store, args.region)
        elif '://' in args.store or args.region:
            raise Failure('--region and URIs apply only to s3://bucket/prefix')
        else:
            ids = list_local(args.store)
    except Failure as e:
        print(f'list_commits: {e}', file=sys.stderr)
        return 1
    # A key repeated across pages is still one commit.
    sys.stdout.write(''.join(i + '\n' for i in sorted(set(ids))))
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))
