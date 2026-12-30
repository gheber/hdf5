#!/usr/bin/env python3
"""Run test.py EXE. Each operation reopens the store in a new process."""

import re
import subprocess
import sys
from tempfile import TemporaryDirectory

PAGE = 4096
REGION = 4 * 1024 * 1024


def test(exe, store):
    def call(*args, data=b'', reject=False):
        cmd = [exe, store, *map(str, args)]
        p = subprocess.run(cmd, input=data, capture_output=True)
        if reject:
            assert p.returncode > 0 and not p.stdout, cmd
        else:
            assert p.returncode == 0, (cmd, p.stderr.decode(errors='replace'))
            assert b'io.node.get_calls=' in p.stderr, cmd
        return p.stdout

    root = '-'
    ref = bytearray()
    history = []

    def check(snapshot, expected, offset, length):
        got = call('read', snapshot, offset, length)
        assert got == expected[offset:offset + length], (snapshot, offset, length, len(got))

    def update(command, offset, length=None, data=b''):
        nonlocal root
        args = () if length is None else (length,)
        out = call(command, root, offset, *args, data=data)
        assert re.fullmatch(rb'[0-9a-f]{64}\n', out), out
        root = out.decode().strip()
        if command == 'write' and data:
            ref.extend(bytes(max(0, offset - len(ref))))
            ref[offset:offset + len(data)] = data
        elif command == 'truncate':
            del ref[offset:]
            ref.extend(bytes(max(0, offset - len(ref))))
        elif command == 'punch':
            end = min(len(ref), offset + length)
            ref[offset:end] = bytes(max(0, end - offset))
        check(root, ref, 0, len(ref))
        call('read', root, len(ref), 1, reject=True)

    update('write', 17, data=bytes(range(256)) * 269)
    history.append((root, ref.copy()))
    update('write', PAGE - 7, data=b'\xff\x00\n' * 19)
    check(root, ref, PAGE - 13, PAGE + 29)
    update('punch', PAGE + 5, 2 * PAGE + 17)
    update('truncate', 4 * PAGE + 31)
    history.append((root, ref.copy()))
    update('truncate', 6 * PAGE + 9)  # Discarded bytes must not reappear.
    update('write', REGION - 11, data=b'boundary' * 23)
    check(root, ref, REGION - 19, 81)
    update('write', 3 * REGION + 23, data=b'sparse tail')
    check(root, ref, 2 * REGION + 3, PAGE + 1)
    history.append((root, ref.copy()))
    update('punch', len(ref) - 5, PAGE)
    update('punch', REGION - PAGE, 2 * PAGE)
    update('truncate', 0)
    update('truncate', PAGE + 3)
    update('write', 2 * PAGE, data=b'')
    check(root, ref, len(ref), 0)

    for snapshot, expected in history + [(root, ref)]:
        assert call('verify', snapshot) == b''
        check(snapshot, expected, 0, len(expected))

    call('verify', '-', reject=True)
    call('read', root, '-1', 1, reject=True)
    call('truncate', root, '12x', reject=True)
    call('punch', root, 0, 2**64, reject=True)


if __name__ == '__main__':
    if len(sys.argv) != 2 or not __debug__:
        sys.exit('usage: python3 test.py EXE (without -O)')
    with TemporaryDirectory() as directory:
        test(sys.argv[1], directory)
    print('scoped tests passed')
