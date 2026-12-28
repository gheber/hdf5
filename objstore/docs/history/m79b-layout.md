# M7.9b.4: HDF5 dataset layouts

`--layout` adds a local experiment to the [offline report](m79a-report.md). It extends the
[M7.9b.1 modification sweep](m79b-modification.md), the [M7.9b.2 locality
experiment](m79b-locality.md) and the [M7.9b.3 scaling experiment](m79b-scaling.md): the legacy
commands, `--sweep`, `--locality`, `--scaling` and their output files are unchanged when `--layout`
is not passed, and `--layout` may be combined with them. Use an existing build with HDF5, test hooks
and slots enabled, live read and smoke OFF, and neither live executable present. No AWS credentials
or endpoint are needed. Discovery uses the loopback emulator; the layout cases use the local store.

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79b4-$(date -u +%Y%m%dT%H%M%SZ)" \
  --layout --measured 20 --warmup 1
```

The output must not exist. Trial bounds are the same as for the sweep and apply to **each** case.
The example adds 48 cases (two policies, six layouts, four workloads) times 21 child processes,
1,008 runs. For a quick check use `--measured 1 --warmup 0`. Only the final `manifest.json` marks a
complete report. With `--layout` the manifest milestone is `M7.9b.4` and records `layout`,
`layouts` and `layout_workloads`. With several flags, `--layout` takes the milestone name and every
parameter set is recorded. The native command can also be run directly:
`OBJSTORE_TEST_MAP=fixed|hybrid bench_native_traffic layout LAYOUT WORKLOAD` prints a header and
one row. An unknown layout or workload, a missing or extra argument, or an unknown map policy exits
with status 2 and prints nothing on standard output.

## Why scaleoffset

The pinned HDF5 build has no external `zlib` or `szip`, so deflate and szip are not available. The
built-in lossless integer `scaleoffset` filter (`H5Z_FILTER_SCALEOFFSET`) needs no dependency. It
gives chunks of variable, data-dependent size, so one fixture exercises deterministic shrinkage,
expansion and reallocation at the end of the file. The benchmark checks that the filter is
available and refuses to run otherwise. No claim is made about other filters.

## Layouts and workloads

Each invocation creates a fresh `1024 x 1024` dataset of four-byte integers (4 MiB) with
`H5Pset_obj_track_times(dcpl, false)`, so the stored bytes do not depend on the clock. It then runs
one update transaction with a single `H5Dwrite`.

| Layout | Filter | Chunk rows x columns | Chunk bytes |
| --- | --- | --- | --- |
| `contiguous` | none | not chunked | 0 |
| `chunk_1k` | none | 16 x 16 | 1,024 |
| `chunk_4k` | none | 32 x 32 | 4,096 |
| `chunk_64k` | none | 128 x 128 | 65,536 |
| `chunk_1m` | none | 512 x 512 | 1,048,576 |
| `scaleoffset_64k` | `scaleoffset` | 128 x 128 | 65,536 |

| Workload | Logical write | Meaning |
| --- | --- | --- |
| `tile_64k` | 64 KiB | a 128 x 128 tile at row 256, column 256; new values are wide (about 31-bit negative integers, like `band_64k`), unlike the narrow initial values in `[100, 163]`, so touched `scaleoffset` chunks expand |
| `band_64k` | 64 KiB | 16 whole rows from row 256; new values are wide, so filtered chunks expand |
| `full_expand` | 4 MiB | the whole dataset with wide values; filtered chunks expand |
| `full_compact` | 4 MiB | the whole dataset with small values; filtered chunks shrink |

The workloads are the same for every layout, so the rows are comparable across layouts. After
publication the benchmark compares every element of the child and of the unchanged parent, so a
wrong result fails the run. Then four sessions run in this order, each cold (a new session):

1. `tile`: open, `H5Dread` of the `128 x 128` tile at `(256, 256)` (64 KiB), element check, close.
2. `post`: open, `H5Dread` of the whole `1024 x 1024` dataset (4 MiB), element check, close. It does
   not call `H5Dget_storage_size`: on a chunked dataset that call walks the chunk index before the
   read, which would add traffic to the probe and warm the HDF5 metadata cache.
3. `storage`: open the child, take `child_storage_bytes` from `H5Dget_storage_size`, close. Its
   traffic belongs to no probe column.
4. `parent`: open the unchanged parent, check that its storage size equals `base_storage_bytes`,
   read the whole dataset, check every element, close.

## Columns

* `policy`, `layout`, `workload`, `filter`, `dataset_bytes`, `chunk_rows`, `chunk_cols`,
  `chunk_bytes`: the case. Contiguous has chunk columns 0.
* `logical_calls`, `logical_bytes`: actual `H5Dwrite` calls and bytes.
* `base_storage_bytes`, `child_storage_bytes`: bytes the dataset occupies in the parent and in the
  child, from the HDF5 storage size of the dataset.
* `parent_eof`, `commit_eof`: end of the HDF5 address space in the parent and in the child.
* `commit_height`, `tree_nodes`, `leaf_nodes`, `native_extents`: tree of the published child, read
  by inspecting the stored nodes. `native_extents` is counted, never assumed.
* `update_vfd_draw_read_bytes`, `update_vfd_meta_read_bytes`, `update_vfd_draw_write_bytes`,
  `update_vfd_meta_write_bytes`: bytes through the VFD callbacks from update begin through release,
  split into raw data (`DRAW`) and every other memory type.
* `update_get_*`, `update_put_*`, `update_stat_*`: store interface calls and bytes of the update.
  `pack_*`, `node_*`, `commit_*` and `ref_*` break the PUTs down. `created_immutable_bytes` counts
  only new immutable objects.
* `tile_*` and `post_*`: logical bytes, and store GET and STAT calls and bytes of the two probes.
* `transaction_ns`: the only timing field.

`native_layout_samples.csv` keeps every row with `stage` (`warmup` or `measured`) and a one-based
`trial` within the stage. `native_layout.csv` has 48 rows (`fixed` then `hybrid`; layouts in the
order above; workloads in the order above) and all columns except `transaction_ns`, plus:

| Column | Definition |
| --- | --- |
| `storage_ratio` | `child_storage_bytes / dataset_bytes` |
| `eof_delta_bytes` | `commit_eof - parent_eof`, signed |
| `non_dataset_eof_bytes` | `commit_eof - child_storage_bytes`: live HDF5 metadata, chunk indexes, alignment padding and any unreferenced free space, not only free space |
| `vfd_meta_write_share` | `update_vfd_meta_write_bytes / (update_vfd_draw_write_bytes + update_vfd_meta_write_bytes)` |
| `transfer_amplification` | `update_put_bytes / logical_bytes` |
| `immutable_storage_amplification` | `created_immutable_bytes / logical_bytes` |
| `update_get_amplification` | `update_get_bytes / logical_bytes` |
| `total_amplification` | `(update_put_bytes + update_get_bytes) / logical_bytes` |
| `tile_read_amplification` | `tile_get_bytes / tile_logical_bytes` |
| `post_read_amplification` | `post_get_bytes / post_logical_bytes` |
| `put_bytes_vs_contiguous` | `update_put_bytes` over `contiguous` for the same policy and workload |
| `tile_get_bytes_vs_contiguous` | `tile_get_bytes` over `contiguous` for the same policy and workload |
| `post_get_bytes_vs_contiguous` | `post_get_bytes` over `contiguous` for the same policy and workload |
| `put_bytes_vs_fixed` | `update_put_bytes` over `fixed` for the same layout and workload |
| `post_get_bytes_vs_fixed` | `post_get_bytes` over `fixed` for the same layout and workload |
| `samples`, `median_transaction_ns`, `p95_transaction_ns` | measured trials only; same statistics as the sweep |

## Validation

The runner refuses a row with a wrong policy, layout, workload or filter, a non-integer field,
chunk columns that differ from the table, or logical calls other than one. It also refuses:

* logical bytes that differ from the workload, a tile probe other than 65,536 bytes, or a post
  probe other than 4 MiB;
* without a filter: base or child storage other than 4 MiB, or raw VFD writes below the logical
  bytes;
* with `scaleoffset`: base storage that is zero or not below 4 MiB; for `full_compact` child
  storage that is not above zero and below base storage (zero is the error return of
  `H5Dget_storage_size`); for the other workloads child storage not above base storage, or
  `commit_eof` not above `parent_eof`;
* `parent_eof` not above base storage, `commit_eof` not above child storage, no VFD metadata reads
  or no raw VFD writes;
* a tree whose height is outside `1..8` or whose `leaf_nodes` are outside `1..tree_nodes`. With
  `mapped_pages` the `commit_eof` in 4 KiB pages rounded up, `regions = ceil(mapped_pages / 256)`
  (1 MiB each) and `whole_extents = floor(mapped_pages / 256)`:
  * height 1: exactly one node, one leaf, no native extents and `mapped_pages <= 256`;
  * height 2: `tree_nodes == 1 + leaf_nodes` and `leaf_nodes + native_extents <= regions`, since
    the root slots partition the regions into leaves and extents;
  * height 3 or more: `mapped_pages > 2^(8 * (height - 1))` and
    `tree_nodes >= (height - 1) + leaf_nodes`;
* native extents under `fixed`, or under `hybrid` more than `whole_extents`;
* a PUT breakdown that does not add up, missing pack or node PUTs, `node_bytes` that is not
  `12,320 * node_calls`, publication other than exactly one commit and one ref of 80 bytes, or
  created bytes outside `0 < created <= update_put_bytes - ref_bytes`;
* for the update, tile and post scopes: no GET calls or bytes, no STAT calls, or non-zero STAT
  bytes; a post read smaller than the child storage; and non-positive time.

Across runs it requires: every field except `transaction_ns` repeats exactly over all warmups and
measured trials of a case; for each policy and layout, `base_storage_bytes` and `parent_eof` are
the same in all four workloads, since the parent does not depend on the workload; and `fixed` and
`hybrid` agree on the filter, shape, logical bytes, storage sizes, both EOF values, the VFD bytes
and the tile and post logical bytes. `bench_native_traffic check` repeats the argument refusals and
part of the geometry.

## Reading the results

These are store interface counts, not wire traffic, disk usage or predictions of S3 latency. The
counts describe the local store interface: the session in `session_impl_t` has no clean-page
cache, so each cold read probe fetches from the store and a repeated read is not served from
memory. They describe one fixture per layout and one transaction. Storage is measured on this
integer pattern only; the compression ratio of `scaleoffset` depends on the data and is not a
general result. No timing threshold determines success. Timing is comparable only within one report
on one machine.
