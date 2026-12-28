# M7.9b.5: read patterns and cache modes

`--reads` adds a local experiment to the [offline report](m79a-report.md). It extends the
[M7.9b.1 modification sweep](m79b-modification.md), the [M7.9b.2 locality
experiment](m79b-locality.md), the [M7.9b.3 scaling experiment](m79b-scaling.md) and the [M7.9b.4
layout experiment](m79b-layout.md): the legacy commands, `--sweep`, `--locality`, `--scaling`,
`--layout` and their output files are unchanged when `--reads` is not passed, and `--reads` may be
combined with them. Use an existing build with HDF5, test hooks and slots enabled, live read and
smoke OFF, and neither live executable present. No AWS credentials or endpoint are needed. Discovery
uses the loopback emulator; the read cases use the local store.

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79b5-$(date -u +%Y%m%dT%H%M%SZ)" \
  --reads --measured 20 --warmup 1
```

The output must not exist. Trial bounds are the same as for the sweep and apply to **each** case.
The example adds 48 cases (two policies, three layouts, two cache modes, four patterns) times 21
child processes, 1,008 runs. For a quick check use `--measured 1 --warmup 0`. Only the final
`manifest.json` marks a complete report. With `--reads` the manifest milestone is `M7.9b.5` and
records `reads`, `read_layouts`, `read_caches` and `read_patterns`. With several flags, `--reads`
takes the milestone name and every parameter set is recorded. The native command can also be run
directly: `OBJSTORE_TEST_MAP=fixed|hybrid bench_native_traffic reads LAYOUT default|raw_off PATTERN`
prints a header and one row. An unknown layout, cache mode or pattern, a missing or extra argument,
or an unknown map policy exits with status 2 and prints nothing on standard output.

## Fixture

Each invocation creates a fresh `1024 x 1024` dataset of four-byte integers (4 MiB) with
`H5Pset_obj_track_times(dcpl, false)`, so the stored bytes do not depend on the clock. Setup is not
traced:

1. `base.h5` is written with the `layout_compact` values.
2. One native `OS_UPDATE` transaction writes the whole dataset once with the `layout_original`
   values, which lie in `[100, 163]`, and publishes it. Afterwards every chunk or page of the
   dataset is in an immutable native pack, under `fixed` or `hybrid` mapping, and the read probes
   never touch the external base file.
3. An `OS_COMMIT` session on the published child asks `H5Dget_storage_size` once. That value is
   `storage_bytes`. The metadata walk of that call therefore belongs to no traced scope.
4. `commit_eof`, `commit_height`, `tree_nodes`, `leaf_nodes` and `native_extents` are read by
   inspecting the stored commit and its nodes, never assumed.

## Layouts, cache modes and patterns

| Layout | Filter | Chunk rows x columns | Chunk bytes |
| --- | --- | --- | --- |
| `contiguous` | none | not chunked | 0 |
| `chunk_64k` | none | 128 x 128 | 65,536 |
| `scaleoffset_64k` | `scaleoffset` | 128 x 128 | 65,536 |

The pinned HDF5 build has no external `zlib` or `szip`, so the built-in lossless integer
`scaleoffset` filter is used, as in M7.9b.4. The benchmark refuses to run without it.

| Cache mode | HDF5 settings |
| --- | --- |
| `default` | HDF5's default FAPL and DAPL settings; nothing is changed |
| `raw_off` | `H5Pset_sieve_buf_size(fapl, 0)` and `H5Pset_chunk_cache(dapl, 0, 0, 0.0)`; both are read back and checked |

`raw_off` verifies after setting that `sieve_buf_size == 0` and that all three outputs of
`H5Pget_chunk_cache` are zero (`slots == 0`, `nbytes == 0`, `w0 == 0.0`). It leaves the driver, the
metadata cache and the engine alone.

`objstore_vfd` reports `*flags = 0`: `H5FD_FEAT_DATA_SIEVE` is not advertised. HDF5 therefore does
not activate contiguous raw-data sieving in either mode, and `H5Pset_sieve_buf_size(fapl, 0)` does
not change `contiguous` traffic. `contiguous` with `default` against `raw_off` is a control. Only
`chunk_64k` and `scaleoffset_64k` isolate the effect of HDF5's 8 MiB default `rdcc` chunk cache,
which `H5Pset_chunk_cache(dapl, 0, 0, 0.0)` disables.

| Pattern | `H5Dread` calls | Each call | Logical bytes | Meaning |
| --- | --- | --- | --- | --- |
| `seq_full` | 16 | 64 x 1024, rows `64k .. 64k+63` | 4,194,304 | the whole dataset in row bands |
| `hot_tile` | 16 | 64 x 64 | 262,144 | four 64 x 64 sub-tiles of one 128 x 128 tile at `(256, 256)`, each read four times |
| `strided_col` | 16 | 128 x 8 | 65,536 | rows 256 to 383, columns `64k .. 64k+7`, one narrow slab per 64 columns |
| `random_4k` | 32 | 32 x 32 | 131,072 | 4 KiB reads, one in each of 32 pseudo-random chunk cells (`c_idx = (k*19+7) mod 64`, `sub = (3k) mod 16`) |

The plan is a fixed table, so the same calls are read for every layout and policy. Every element
read is compared with `layout_original`.

## Sessions and passes

Two traced sessions run on one `os_store_t`, in this order:

1. Session one (cold): `cold_open` opens the commit and the dataset, then `cold_read` runs the
   plan. After it, `warm_read` runs the same plan again **in the same session**. Then the session
   closes.
2. Session two (reopen): `reopen_open` and `reopen_read` run in a fresh session on the same
   `os_store_t`, then it closes.

Before every pass the destination buffers are set to zero (a sentinel). Element verification runs
in a separate `verify` phase after the pass, so it is outside `cold_ns`, `warm_ns` and
`reopen_ns` and adds no traffic. The benchmark requires the `verify` phase to have no store or VFD
calls. It requires the close phases (`cold_close`, `reopen_close`) to have zero VFD `read_*` and
`write_*` bytes and calls and zero store `get_*`, `put_*` and `stat_*` calls. The VFD `close`
callback itself still runs in those phases.

| Scope | Phases | Timer |
| --- | --- | --- |
| `cold` | `cold_open` and `cold_read` | `cold_ns`: from before `begin` through the last read of the plan |
| `warm` | `warm_read` | `warm_ns`: the plan only |
| `reopen` | `reopen_open` and `reopen_read` | `reopen_ns`: from before `begin` through the last read |

## Columns

The raw row has 46 columns:

* `policy`, `layout`, `cache`, `pattern`, `filter`, `dataset_bytes`, `chunk_rows`, `chunk_cols`,
  `chunk_bytes`: the case. Contiguous has chunk columns 0.
* `storage_bytes`, `commit_eof`: dataset storage and end of the HDF5 address space of the published
  child. `commit_height`, `tree_nodes`, `leaf_nodes`, `native_extents`: tree of the child.
* `logical_calls`, `logical_bytes`: actual `H5Dread` calls and bytes of one pass.
* `cold_open_get_calls`, `cold_open_get_bytes`: store GETs of `cold_open` alone.
* For each scope `cold_`, `warm_` and `reopen_`: `vfd_draw_read_bytes` and `vfd_meta_read_bytes`
  (bytes through the VFD read callbacks, raw data and every other memory type), `get_calls`,
  `get_bytes`, `node_get_calls`, `node_get_bytes` (the GETs of immutable tree nodes, a subset of
  all GETs), `stat_calls` and `stat_bytes`. That is 24 columns.
* `cold_ns`, `warm_ns`, `reopen_ns`: the only timing fields.

`native_reads_samples.csv` keeps every row with `stage` (`warmup` or `measured`) and a one-based
`trial` within the stage. `native_reads.csv` has 48 rows (`fixed` then `hybrid`; layouts, cache
modes and patterns in the order above) and all columns except the three timers, plus:

| Column | Definition |
| --- | --- |
| `storage_ratio` | `storage_bytes / dataset_bytes` |
| `cold_read_amplification` | `cold_get_bytes / logical_bytes` |
| `cold_data_read_amplification` | `(cold_get_bytes - cold_open_get_bytes) / logical_bytes` |
| `warm_read_amplification` | `warm_get_bytes / logical_bytes` |
| `reopen_read_amplification` | `reopen_get_bytes / logical_bytes` |
| `cold_node_get_share` | `cold_node_get_bytes / cold_get_bytes` |
| `warm_vs_cold_get_ratio` | `warm_get_bytes / cold_get_bytes` |
| `warm_vs_cold_data_get_ratio` | `warm_get_bytes / (cold_get_bytes - cold_open_get_bytes)` |
| `reopen_vs_cold_get_ratio` | `reopen_get_bytes / cold_get_bytes` |
| `cold_get_bytes_vs_default` | `cold_get_bytes` over the `default` row of the same policy, layout and pattern |
| `cold_get_bytes_vs_contiguous` | `cold_get_bytes` over `contiguous` for the same policy, cache mode and pattern |
| `cold_get_bytes_vs_fixed` | `cold_get_bytes` over `fixed` for the same layout, cache mode and pattern |
| `samples` | measured trials |
| `median_cold_ns`, `p95_cold_ns`, `median_warm_ns`, `p95_warm_ns`, `median_reopen_ns`, `p95_reopen_ns` | measured trials only; same statistics as the sweep |

## Validation

The runner refuses a row with a wrong policy, layout, cache mode, pattern or filter, a non-integer
field, a dataset or chunk shape that differs from the tables, or logical calls and bytes that
differ from the pattern. It also refuses:

* without a filter, `storage_bytes` other than 4 MiB; with `scaleoffset`, `storage_bytes` that is
  zero or not below 4 MiB; and `commit_eof` not above `storage_bytes`;
* a tree whose height is outside `1..8` or whose `leaf_nodes` are outside `1..tree_nodes`. With
  `mapped_pages` the `commit_eof` in 4 KiB pages rounded up, `regions = ceil(mapped_pages / 256)`
  and `whole_extents = floor(mapped_pages / 256)`:
  * height 1: exactly one node, one leaf, no native extents and `mapped_pages <= 256`;
  * height 2: `tree_nodes == 1 + leaf_nodes`, `leaf_nodes + native_extents <= regions` and
    `mapped_pages <= 65,536` (the addressing limit of height 2);
  * height 3 or more: `2^(8 * (height - 1)) < mapped_pages <= 2^(8 * height)`,
    `leaf_nodes + native_extents <= regions`, `tree_nodes >= (height - 1) + leaf_nodes`, and
    `tree_nodes <= leaf_nodes + max_interior`, where `max_interior` is the sum over interior levels
    `lv = 1 .. height - 1` of `ceil(mapped_pages / 2^(8 * (lv + 1)))`;
* native extents under `fixed`, or under `hybrid` more than `whole_extents`;
* cold pass: no open GET; no raw or metadata VFD reads; read GETs not above the open GETs;
  `cold_node_get_calls` outside `1..tree_nodes` or above `cold_get_calls`; `cold_node_get_bytes` that is not
  `12,320 * cold_node_get_calls` or not below `cold_get_bytes`; for `seq_full`, `cold_get_bytes`
  below `storage_bytes`; no STAT calls or non-zero STAT bytes;
* warm pass: any node GET; non-zero STAT bytes; GET calls and GET bytes (and STAT calls) not all
  zero together or all non-zero together; positive warm raw-data (`read_DRAW`) VFD bytes with no
  warm store GET (on this native-pack fixture raw data can only come from the store); `warm_get_*`
  above `cold_get_* - cold_open_get_*`; `warm_vfd_*` above the whole `cold_vfd_*` (the cold scope
  includes the open phase, which also reads through the VFD); for chunked
  layouts, `default` cache and `hot_tile`, any VFD read, GET or STAT (the chunk cache must serve
  the repeat); for `raw_off`, and for `contiguous` with `seq_full`, no raw VFD reads, GETs or STATs
  (the repeat must reach the store);
* reopen pass: any field of the eight per-scope fields that differs from the cold value, since a
  new session starts with no cached nodes or pack headers;
* a zero timer.

Across runs it requires: every field except the three timers repeats exactly over all warmups and
measured trials of a case; for each policy and layout, the commit fields (`storage_bytes`,
`commit_eof`, `commit_height`, `tree_nodes`, `leaf_nodes`, `native_extents`) are the same in all
eight cache and pattern cases; and `fixed` and `hybrid` agree on filter, shape, storage, EOF,
logical calls and bytes, and the raw and metadata VFD read bytes of all three scopes.
`bench_native_traffic check` repeats the argument refusals and the plan geometry. The benchmark
itself also checks that reads never write: no PUT and no VFD write in any phase.

## Reading the results

These are local store interface counts, not wire traffic, disk usage or predictions of S3 latency.
Each session keeps its own radix node cache and pack-header cache; the engine has no clean-page
cache, so a repeated read in the same session is served from memory only by the HDF5 caches
(chunk cache and metadata cache; this driver does not advertise data sieving), not by the engine. `os_store_t` holds no
cross-session cache, so the reopen pass repeats the cold pass exactly. The numbers describe one
fixture per layout and three passes. Storage is measured on this integer pattern only; the
`scaleoffset` ratio depends on the data. No timing threshold determines success. Timing is
comparable only within one report on one machine.
