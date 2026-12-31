# Shaw workloads on local storage

## One-command suite (opt-in)

Configure once with `-DOBJSTORE_BUILD_SHAW_BENCH=ON` (needs shared HDF5, Python 3 with h5py and numpy; default
OFF, no new dependency, no CTest entry). Then:

```sh
cmake -S objstore -B "$b" -DOBJSTORE_BUILD_SHAW_BENCH=ON   # existing Release build directory
cmake --build "$b" -j4 --target shaw_bench
```

`shaw_bench` builds `shaw_append` and runs `bench/shaw/run.py`: the native cases `both` (append and resize),
`recent10`, `recent1000`, `sparse30`, `full`, `regrow` and `reuse`, then `controls.py` for workloads 1-6.
Each run writes to a new `run.XXXXXX` directory under `$b/shaw-runs/` (stores, reports and `summary` files are
never reused). A failing step does not stop the others, but the target exits nonzero if any step exits nonzero,
produces no report, or the controls leave no `summary.txt`. Run `run.py --only native|controls` directly for one side.
Disk: workloads 3 and `full` need several GiB; check free space first.

## Native adaptive snapshots

Run from the worktree root with `WORKSPACE` set to the absolute workspace root.
Use the existing Release configuration with S3 and test hooks off. Set `H5` to the
matching HDF5 prefix if it is not `$HOME/.local`.

```sh
b="$WORKSPACE/build/objstore/release/shaw-002846"
cmake --build "$b" -j4 && ctest --test-dir "$b" -j4 -E live --output-on-failure
LIBS="$b" OUT="$b/native" sh objstore/bench/shaw/append_build.sh
"$b/native/append" --out="$(mktemp -d "$b/native/run.XXXXXX")" --case=both --keep
```

The standalone program runs append before resize. It leaves the stores, JSON Lines
reports and text summaries on disk even without `--keep`. Use a fresh directory.

### One local run (HDF5 2.4.0, 12 hardware threads)

All 65 offline tests passed. Both cases used uncompressed little-endian float64,
unlimited dimensions and adaptive 4 KiB pages. Version 0 creates the dataset.
Both parent chains and final `main` tips passed. Each version reopened twice,
first with a 256-page cache and then without that cache. All 204 checks passed,
including layout, fill, full contents, last value and applicable slice probes.

| Case | Versions | Exact reopens | Publish median / p95 (ms) | Retained bytes |
|---|---:|---:|---:|---:|
| Append | 100 | 200 | 61.309 / 147.239 | 23,078,132 |
| Resize | 2 | 4 | 51.263 (one edit) | 74,421,440 |

Append used the shape and chunks of control 1 below. The 99 updates assigned
160 bytes each. Summing open, write, close, decide and publish per update gave
90.115 ms median and 197.507 ms p95. Initial publication took 38.963 ms and is
excluded from update timings. Versions 0–51 used dense roots; 52–99 used scoped
trees. The first tree had height 2 and file size 10,195,295 bytes.

| Append versions | Mean publication (ms) | Mean added bytes |
|---|---:|---:|
| 1–51 | 51.943 | 216,826 |
| 52 | 140.942 | 333,904 |
| 53–99 | 88.879 | 244,251 |

Resize grew `(2,15220,2)` to `(3,15222,2)` with chunks `(300,100,2)`.
The original zeros survived and new cells read as -7.5 without assignments.
Both versions used scoped trees. Creation publication took 506.809 ms; growth
added 20,148 bytes. Retained sizes sum regular file lengths under `store`,
including setup and history, not journal files or filesystem allocation.

These are smoke results, not a backend comparison. The operating system cache was
not cleared. These first two cases did not include forced holes or overflow, request
counts, other map policies, network tests or Python control reruns were included.

### Native controls 2–4

```sh
out=$(mktemp -d "$b/native/run.XXXXXX")
for c in recent10 recent1000 sparse30 full append; do
    "$b/native/append" --case="$c" --out="$out" || exit 1
done
```

Seed 17 uses C++ `mt19937_64`, not NumPy's generator. The distributions and
shapes match, not the exact random traces. The runner prepares edits and flat
reference snapshots before timing. It checks exact commits after publication,
including metadata and every value, and reports chunks touched per dataset.

| Case | Edits | Assigned bytes/edit | Publish median (ms) | Retained bytes |
|---|---:|---:|---:|---:|
| recent10 | 100 | 240 | 65.625 | 8,640,032 |
| recent1000 | 100 | 24,000 | 53.561 | 13,727,456 |
| sparse30 | 3 | 480 | 301.145 | 151,612,048 |
| full | 3 | 243,520 | 2249.544 | 593,673,548 |

These local smoke results use the harness's nearest-rank median without creation.
Both correction histories stayed dense. Each edit assigns the same distinct rows
in `x`, `y` and `value` (5000 float64 entries each, chunks of 1000). Sampling
weights are `1/(rank+1)` from the newest end, without replacement. All 101
snapshots per case passed in both reader modes.

The column cases start from identical float32 data, shape `(2,15220,2)`, chunks
`(600,2,4)`. Each sparse edit writes 30 sorted distinct columns separately;
full writes the entire dataset once. Both used scoped trees from creation. All
four snapshots per case passed with the 256-page reader. Because padded chunks
occupy about 146 MB per image, runs with `--steps` above three check only the
unique first, middle, latest and seeded random snapshots. Three edits do not
support tail latency conclusions.

`append` and `recent10` also emit `history` records. Each selected commit
(first, middle, latest and seeded random) gets a fresh cached transaction.
For each dataset, the runner times and checks a random point, a slice across
the first chunk boundary, then the whole array. Append retains the native
float64 type rather than the Python control's int64.

### Native cases 5 and 6

```sh
out=$(mktemp -d "$b/native/run.XXXXXX")
"$b/native/append" --case=regrow --out="$out" &&
    "$b/native/append" --case=reuse --out="$out"
```

These traces have fixed lengths. Both use `(300,100,2)` chunks and unlimited
dimensions. Match `stage` and `commit` records by version in each JSON Lines
report. `delta_total` measures the change in regular file lengths under `store`.
The following results are from one local HDF5 2.4.0 run, not timing estimates.

**5. Resize without writes.** `regrow` runs twice, with fill 0 (`regrow0`) and
-7 (`regrow`). The initial int32 values are 1 through 60,880 in row-major order.
Only the first row's first 15,000 columns survive shrink. On regrowth every
other cell must read as fill, including discarded cells in retained chunks.
Both runs gave the same storage changes:

| Stage | Shape | Added bytes |
|---|---|---:|
| Initial | `(2,15220,2)` | 37,210,904 |
| Grow | `(3,15222,2)` | 18,468 |
| Shrink | `(1,15000,2)` | 36,476,676 |
| Regrow | `(3,15222,2)` | 18,420 |

Each store retained 73,729,256 bytes. All 16 pinned reads passed after regrowth.

**6. Unchanged, restore and fork.** `reuse` starts with float32 A of shape
`(2,15220,2)`. B and each branch edit assign 30 distinct columns (480 bytes)
using the seeded column generator. The unchanged update makes no dataset writes.
Restore rewrites all 243,520 logical bytes of A on `main`; it does not reset the
ref or test file byte equality. Each `OS_FORK` publishes a new ref to the original
A before a separate `OS_UPDATE`. Fork records measure the ref separately.

| Operation | Added bytes |
|---|---:|
| Create A | 37,210,904 |
| Edit B | 6,607,588 |
| Publish unchanged B | 192 |
| Restore A | 37,202,640 |
| Fork `x` | 140 |
| Edit `x` | 7,390,765 |
| Fork `y` | 140 |
| Edit `y` | 7,353,869 |

Unchanged B created a commit without adding packs or nodes. Neither fork added
immutable data. The store retained 95,771,026 bytes. Both branch edits had A as
parent. After all edits, all 12 pinned reads passed, including A and B, and the
reopened refs matched the restored `main` and the two independent branch tips.
Both cases checked every version with the 256-page reader and again without it.

## Local controls (h5py only)

`controls.py` runs the six workloads of `objstore/docs/versioned-qualification.md` against two
control backends, with a numpy model as the independent oracle:

- **in place**: ordinary HDF5 file edited in place (no history);
- **whole-file copies**: the file is copied and fsynced after every durable close.

`versioned_hdf5` is not used. No C++ and no network. Seed 17. Edit traces are generated before any
timing; each report records a SHA-256 of its trace (identical on re-run: checked for workload 2).

    python3 objstore/bench/shaw/controls.py            # all six, in priority order
    python3 objstore/bench/shaw/controls.py --only 3   # one workload
    flags: --out DIR --versions2 N (100) --versions3 N (3) --extras --keep

Default output: `<workspace>/build/objstore/release/shaw-002846-controls/`
(`report-wlN.json`, `summary.txt`). Per-version snapshots are deleted after each workload unless
`--keep`. Workload 3 refuses to start without 10 GiB spare plus the copies it needs.

## Coverage (smoke, not benchmark)

| # | Covered | Not covered |
|---|---|---|
| 1 | 99 reopen+append steps, (1,10,2) to (1,1000,2), chunks (600,2,4); check after every reopen, all 100 snapshots re-read | the (2,15220,2) to (3,15222,2) growth is in 5 |
| 2 | 3 float64 arrays x 5000, chunks (1000,), 10 vs 1000 recent-biased (1/(rank+1)) corrections, fixed size, 100 versions; chunks touched per version | `--extras` adds uniform and variable-size runs (not run by default); 5000 versions; 1000-row append variant; pages/packs |
| 3 | shape (2,15220,2) float32, chunks (600,2,4), 30 sorted distinct columns vs all columns, 3 edit versions each | 200 versions (about 29 GB of copies per mode); fallback point (not applicable to plain files); initial creation upstream timing |
| 4 | first/middle/latest/seeded random version of the workload 1 and workload 2 (10) traces; one value, one boundary-crossing slice, full array, checked vs model | cold cache; reads of other traces |
| 5 | int32 (2,15220,2) chunks (300,100,2): grow to (3,15222,2), shrink to (1,15000,2), regrow; fill 0 and -7; no resurrected data | holes and size-overflow forcing |
| 6 | unchanged reopen, restore A (byte-equal to A), independent forks X and Y from A; A and B unchanged after forks | page-level sharing (copies have none) |

Not measured: memory per operation beyond process peak RSS, request counts, publication
alone, p95 over meaningful sample sizes in 3 and 5, other seeds (23, 41), compression.
Timings are warm page cache, fsync on close; do not rank them against network timings.
