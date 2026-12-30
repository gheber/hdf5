# Shaw workload local controls (h5py only)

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
