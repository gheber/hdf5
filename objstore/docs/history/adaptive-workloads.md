# M8.9f: adaptive radix nodes in offline HDF5 imports

All 52 offline exports matched their inputs byte for byte (`cmp`). The 50
smaller files accounted for 605,056 of the 621,584 node bytes saved.

| Input | Source bytes | Nodes | Actual bytes | Dense bytes | Bytes saved | Reduction |
|---|---:|---:|---:|---:|---:|---:|
| ATL03 original | 2,466,099,584 | 148 | 1,818,096 | 1,823,360 | 5,264 | 0.29% |
| ATL03 PAGE8MiB | 2,474,639,360 | 149 | 1,824,416 | 1,835,680 | 11,264 | 0.61% |
| 50 UConn assets | 1,127,821,336 | 117 | 836,384 | 1,441,440 | 605,056 | 41.98% |
| All 52 | 6,068,560,280 | 414 | 4,478,896 | 5,100,480 | 621,584 | 12.19% |

Actual bytes sum file lengths in `nodes/`, once per object per store. Dense
prices the same tree at 12,320 bytes per node. Percentages use summed dense
bytes, not an average of file percentages. These savings exclude packs,
commits, journals and filesystem allocation overhead.

## Independent dense inventories

Use these local sources under `build/hdf5/debug/` before discarding each store:

- Original: `loop-171954/plain-store/` (file names and lengths).
- PAGE8MiB: `m78a-read-default/real-20261224T004919Z/aws-inventory.json`
  (`objects` pairs of key and length).
- Assets: `m88-172712/listing.json` (`Key` and `Size`, grouped by the input
  stem immediately before `nodes/` or `packs/`). All 50 source sizes and
  SHA-256 digests matched `m88-172712/inventory.json`.

For each input, the dense node count matched and every old node was 12,320
bytes. The sets of `(pack filename, length)` matched exactly (294, 295 and
161 packs respectively). Intersecting the corresponding node sets showed
146 of 148 original nodes and 147 of 149 PAGE8MiB nodes were unchanged,
versus only 50 of 117 asset nodes. No remote calls were needed.

## Reproduce

Run from the workspace root with HDF5 2.4.0 installed under `$HOME/.local`.
The filesystem had 245 GiB available before the run. Use a fresh store per
input. The loop below discards each store after measurement to limit disk use.

```bash
set -eu
b=build/hdf5/release/m89-175442
a=build/hdf5/debug/m88-172712/assets
f=ATL03_20190928165055_00270510_004_01.h5
df -h "$b" "$HOME"
cmake -S worktrees/hdf5/test/m89-175442/objstore -B "$b" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$HOME/.local" \
  -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_WITH_S3=OFF
cmake --build "$b" --target h5objstore -j4
python3 - "$b" "$a" "$f" <<'PY'
from pathlib import Path
from subprocess import check_call, check_output
from sys import argv
from tempfile import TemporaryDirectory

build, assets, name = argv[1:]
exe = Path(build) / 'h5objstore'
files = sorted(Path(assets).glob('*.h5'))
assert len(files) == 50
print('input source_bytes nodes actual dense saved')
for src in [Path.home() / name, Path.home() / ('PAGE8MiB_' + name), *files]:
    with TemporaryDirectory(dir=build) as tmp:
        store, out = Path(tmp) / 'store', Path(tmp) / 'export.h5'
        cid = check_output([exe, 'import', src, store], text=True).strip()
        check_call([exe, 'export', store, cid, out])
        check_call(['cmp', src, out])
        sizes = [p.stat().st_size for p in (store / 'nodes').iterdir() if p.is_file()]
        actual, dense = sum(sizes), 12320 * len(sizes)
        print(src.name, src.stat().st_size, len(sizes), actual, dense, dense - actual)
PY
```
