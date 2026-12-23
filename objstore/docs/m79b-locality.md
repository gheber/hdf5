# M7.9b.2: write locality

`--locality` adds a local experiment to the [offline report](m79a-report.md). It extends the
[M7.9b.1 modification sweep](m79b-modification.md): the legacy commands, `--sweep` and their
output files are unchanged, and `--locality` may be combined with `--sweep`. Use an existing
build with HDF5, test hooks and slots enabled, live read and smoke OFF, and neither live
executable present. No AWS credentials or endpoint are needed. Discovery uses the loopback
emulator; locality uses the local store.

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79b2-$(date -u +%Y%m%dT%H%M%SZ)" \
  --locality --measured 20 --warmup 1
```

The output must not exist. Trial bounds are the same as for the sweep and apply to **each** case.
The example adds 14 cases times 21 child processes (294 runs). For a quick check use
`--measured 1 --warmup 0`. Only the final `manifest.json` marks a complete report. With
`--locality` the manifest milestone is `M7.9b.2` and records the case list with every write
offset and length. With both flags, `--locality` takes the milestone name and both parameter sets
are recorded. The native command can also be run directly:
`OBJSTORE_TEST_MAP=fixed|hybrid bench_native_traffic locality CASE` prints a header and one row.

## Workload

Each invocation creates a fresh 6 MiB contiguous dataset of four-byte integers and finds its file
offset with `H5Dget_offset`. All writes go through one update transaction. Every offset below is
counted from the first 1 MiB file boundary at or after the dataset offset (the *base*). Every case
writes 64 KiB of logical data (65,536 bytes) in total, so the `fixed` map and the `hybrid` map
receive the same logical writes. The first six cases stay inside the first 1 MiB extent; the
seventh (`spread_4k_x16`) strides 256 KiB across four 1 MiB regions (four writes per extent,
16 unique pages over a 961-page span).

| Case | H5Dwrite calls | Unique / span pages | Touched extents | Placement |
| --- | --- | --- | --- | --- |
| `single_64k` | 1 × 64 KiB | 16 / 16 | 1 | one write at the base |
| `adjacent_4k_x16` | 16 × 4 KiB | 16 / 16 | 1 | back to back |
| `strided_4k_x16` | 16 × 4 KiB | 16 / 61 | 1 | 16 KiB stride, all in one extent |
| `regions_4k_x16` | 16 × 4 KiB | 16 / 196 | 1 | four regions 256 KiB apart, four adjacent writes in each |
| `adjacent_256b_x256` | 256 × 256 B | 16 / 16 | 1 | back to back |
| `page_strided_256b_x256` | 256 × 256 B | 256 / 256 | 1 | one write at the start of each 4 KiB page |
| `spread_4k_x16` | 16 × 4 KiB | 16 / 961 | 4 | 256 KiB stride across four 1 MiB regions |

Each run counts `H5Dwrite` calls and bytes itself, around the call, and the benchmark refuses a
run whose actual calls or bytes differ from the plan. The write plan is checked to be ascending,
disjoint and made of whole elements.

The native benchmark reads the **entire** child back and compares every element: written
elements must have the new value and every hole between the writes must still hold the original
value. It also reads the entire unchanged parent and compares it.

## Columns

Geometry is computed from the real file address and the plan, not from traffic:

* `logical_calls`, `logical_bytes`: actual `H5Dwrite` calls and bytes.
* `span_bytes`: first written byte to last written byte, inclusive.
* `first_page`, `last_page`, `span_pages`: 4 KiB pages from the first to the last written byte.
* `unique_pages`: distinct 4 KiB pages that hold at least one written byte. At most `span_pages`.
* `touched_extents`: distinct 1 MiB extents that hold written bytes.
* `native_extents`: native extent slots actually found in the published root node. Always 0 for
  `fixed`; at most `touched_extents` for `hybrid` (never assumed to be promoted).
* `update_get_*`, `update_put_*`, `update_stat_*`: store interface calls and bytes from update begin
  through release. `pack_*`, `node_*`, `commit_*` and `ref_*` break the PUTs down; their sums
  must equal the PUT totals. `created_immutable_bytes` counts only new immutable objects.
* `post_*`: the full read of the child after publication.
* `transaction_ns`: update begin through release, as in M7.9b.1. It is the only timing field.

`native_locality_samples.csv` keeps every row with `stage` (`warmup` or `measured`) and a one-based
`trial` within the stage. `native_locality.csv` has 14 rows (two policies, seven cases in the order
above) and adds these ratios and timing fields:

| Column | Definition |
| --- | --- |
| `span_amplification` | `span_bytes / 65536` |
| `page_density` | `unique_pages / span_pages` |
| `transfer_amplification` | `update_put_bytes / 65536` |
| `immutable_storage_amplification` | `created_immutable_bytes / 65536` |
| `update_get_amplification` | `update_get_bytes / 65536` |
| `total_amplification` | `(update_put_bytes + update_get_bytes) / 65536` |
| `post_read_amplification` | `post_get_bytes / post_logical_bytes` |
| `put_bytes_vs_single` | `update_put_bytes` over `single_64k` of the same policy |
| `created_bytes_vs_single` | `created_immutable_bytes` over `single_64k` of the same policy |
| `samples`, `median_transaction_ns`, `p95_transaction_ns` | measured trials only; same statistics as the sweep |

## Validation

The runner independently re-derives the plan, span, pages and extents for each case from a
second copy of the table, and refuses a row that disagrees. It also refuses wrong policy or
case, non-integer fields, a PUT breakdown that does not add up, publication other than exactly one
commit and one ref, created bytes outside bounds, missing read traffic, and non-positive
time. Every field except `transaction_ns` must repeat exactly across all warmups and measured
trials of a case (the non-time repeat check). The logical fields must agree between `fixed` and
`hybrid`. `bench_native_traffic check` repeats the geometry table, the argument refusals and a
two-run non-time comparison across single-extent spread, dense and multi-extent spread cases.

## Reading the results

These are store interface counts, not wire traffic, disk usage or predictions of S3 latency. They
describe one small fixture and one transaction. A strided case spreads 16 pages over a longer
span (`page_density` below 1) so the table shows how much of the span the application actually
wrote; it does not show how many bytes a real backend would move. No timing threshold determines
success. Timing is comparable only within one report on one machine.
