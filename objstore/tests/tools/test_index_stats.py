"""Exercise the native adapter and benchmark JSON parser without a network service."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import benchmark_s3


def smoke(setting):
    env = dict(os.environ, OBJSTORE_TEST_MAP='hybrid', HDF5_OBJSTORE_INDEX_STATS=setting)
    with tempfile.TemporaryDirectory() as tmp:
        return subprocess.run([sys.argv[1]], cwd=tmp, env=env, check=True,
                              capture_output=True, text=True).stderr


assert not benchmark_s3.index_sessions(smoke('0'))
stderr = smoke('1')
rows = [json.loads(line) for line in stderr.splitlines() if line.startswith('{"native_serial"')]
assert len(rows) == len({row['native_serial'] for row in rows})
assert benchmark_s3.index_sessions('diagnostic\n{}\n' + stderr) == [row['index'] for row in rows]
updates = [r['index'] for r in rows if r['writer'] and r['published']]
readers = [r['index'] for r in rows if not r['writer']]
assert updates and readers
assert any(sum(s['rewritten_nodes']) and sum(s['serialized_bytes']) for s in updates)
assert any(sum(s['store_reads']) and sum(s['store_bytes']) for s in readers)
for s in readers:
    assert not sum(s['rewritten_nodes']) and not sum(s['serialized_bytes'])
    assert not sum(s['rebuild_reads'])
    assert sum(s['store_reads']) == sum(i * n for i, n in enumerate(s['fetch_depth']))
    assert len(s['mapped_pages']) == 257 and sum(s['mapped_pages']) == s['distinct_regions']
