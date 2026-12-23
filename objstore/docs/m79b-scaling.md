# M7.9b.3: dataset size and mapping policy

`--scaling` adds a local experiment to the [offline report](m79a-report.md). It extends the
[M7.9b.1 modification sweep](m79b-modification.md) and the [M7.9b.2 locality
experiment](m79b-locality.md): the legacy commands, `--sweep`, `--locality` and their output files
are unchanged when `--scaling` is not passed, and `--scaling` may be combined with `--sweep` and/or
`--locality`. Use an existing build with HDF5, test hooks and slots enabled, live read and smoke
OFF, and neither live executable present. No AWS credentials or endpoint are needed. Discovery uses
the loopback emulator; scaling uses the local store.

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79b3-$(date -u +%Y%m%dT%H%M%SZ)" \
  --scaling --measured 20 --warmup 1
```

The output must not exist. Trial bounds are the same as for the sweep and apply to **each** case.
The example adds 36 cases (two policies, six sizes, three workloads) times 21 child processes,
756 runs. For a quick check use `--measured 1 --warmup 0`. Only the final `manifest.json` marks a
complete report. With `--scaling` the manifest milestone is `M7.9b.3` and records `scaling`,
`scaling_sizes` and `scaling_workloads`. With several flags, `--scaling` takes the milestone name
and every parameter set is recorded. The native command can also be run directly:
`OBJSTORE_TEST_MAP=fixed|hybrid bench_native_traffic scaling DATASET_BYTES WORKLOAD` prints a
header and one row. An unsupported size, an unknown workload, extra arguments or an unknown map
policy exit with status 2.

## Workload

Each invocation creates a fresh contiguous dataset of four-byte integers of one of six sizes and
finds its file offset with `H5Dget_offset`: 256 KiB, 512 KiB, 1 MiB, 4 MiB, 16 MiB and 32 MiB
(262,144 to 33,554,432 bytes). One update transaction then writes with a single `H5Dwrite`:

| Workload | Logical write | File address |
| --- | --- | --- |
| `tail_4k` | 4 KiB | the last 4 KiB of the dataset (`offset + size - 4096`) |
| `full_rewrite` | the whole dataset | the dataset offset |
| `demote_4k` | 4 KiB | first 1 MiB boundary at or after the offset when the size is at least 4 MiB, otherwise the first 4 KiB boundary |

`demote_4k` first writes the whole dataset in an untraced setup transaction (the cold
`full_rewrite` parent, which under `hybrid` may create native extents) and publishes it. Only the
following 4 KiB page-aligned update is traced and timed. Its `parent_*` columns describe the
parent tree and its commit columns the new tree, so the table shows how a small edit changes a
tree that holds whole extents. The benchmark reads the whole child back and compares every
element, and also reads and compares the unchanged parent.

## Columns

Geometry is computed from the real file address, not from traffic.

* `policy`, `dataset_bytes`, `workload`, `dataset_offset`, `start_element`, `file_address`:
  the case and where the write landed.
* `logical_calls`, `logical_bytes`: actual `H5Dwrite` calls and bytes.
* `first_page`, `last_page`, `pages`: 4 KiB pages touched by the write.
* `parent_height`, `parent_tree_nodes`, `parent_native_extents`: tree of the parent. All 0 for
  `tail_4k` and `full_rewrite`, which start from a fresh dataset.
* `commit_height`, `tree_nodes`, `leaf_nodes`, `native_extents`: tree of the published child,
  read by inspecting the stored nodes at any height. `native_extents` is counted, never assumed.
* `update_get_*`, `update_put_*`, `update_stat_*`: store interface calls and bytes from update
  begin through release. `pack_*`, `node_*`, `commit_*` and `ref_*` break the PUTs down.
  `created_immutable_bytes` counts only new immutable objects.
* `post_*`: the full read of the child after publication.
* `transaction_ns`: the only timing field.

`native_scaling_samples.csv` keeps every row with `stage` (`warmup` or `measured`) and a one-based
`trial` within the stage. `native_scaling.csv` has 36 rows (`fixed` then `hybrid`; sizes ascending;
workloads in the order above) and all columns except `transaction_ns`, plus:

| Column | Definition |
| --- | --- |
| `write_fraction` | `logical_bytes / dataset_bytes` |
| `transfer_amplification` | `update_put_bytes / logical_bytes` |
| `immutable_storage_amplification` | `created_immutable_bytes / logical_bytes` |
| `update_get_amplification` | `update_get_bytes / logical_bytes` |
| `total_amplification` | `(update_put_bytes + update_get_bytes) / logical_bytes` |
| `node_put_share` | `node_bytes / update_put_bytes` |
| `post_read_amplification` | `post_get_bytes / post_logical_bytes` |
| `put_bytes_vs_fixed` | `update_put_bytes` over `fixed` for the same size and workload |
| `node_bytes_vs_fixed` | `node_bytes` over `fixed` for the same size and workload |
| `post_get_bytes_vs_fixed` | `post_get_bytes` over `fixed` for the same size and workload |
| `samples`, `median_transaction_ns`, `p95_transaction_ns` | measured trials only; same statistics as the sweep |

## Validation

The runner recomputes the address, element, pages and write size from the row's own
`dataset_offset`, size and workload, and refuses a row that disagrees. It also refuses:

* a wrong policy, size or workload, a non-integer field, or an offset that is zero or not a
  multiple of four;
* `fixed` rows with native extents, parent columns on `tail_4k` or `full_rewrite`, or a
  `demote_4k` row without a parent tree;
* a tree that is inconsistent: `leaf_nodes` outside `1..tree_nodes`; at height 1 anything but one
  node, no native extents and a last page below 256; at height 2 or more fewer than
  `1 + leaf_nodes` nodes or more native extents than whole extents in the dataset span;
* a PUT breakdown that does not add up, missing pack or node PUTs, `node_bytes` that is not
  `12,320 * node_calls`, publication other than exactly one commit and one ref, created bytes
  outside bounds, a post read smaller than the dataset, and non-positive time.

Across runs it requires: every field except `transaction_ns` repeats exactly over all warmups
and measured trials of a case; for each policy and size, the `demote_4k` parent columns equal the
`full_rewrite` result (`commit_height`, `tree_nodes`, `native_extents`); for `hybrid` at 4 MiB or
more, `full_rewrite` has native extents, and `demote_4k` has exactly one native extent fewer than
its parent and one more leaf node than the `full_rewrite` child; and `fixed` and `hybrid` agree on
the logical fields (offset, start element, address, calls, bytes, pages and post read size).
`bench_native_traffic check` repeats the argument refusals and the geometry.

## Reading the results

These are store interface counts, not wire traffic, disk usage or predictions of S3 latency. They
describe one fixture per size and one transaction. At 16 MiB and above the pack target interacts
with the dataset size, so pack counts and bytes can change in steps and should not be read as a
smooth trend. No timing threshold determines success. Timing is comparable only within one report
on one machine.
