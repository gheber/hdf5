# M7.9c: history scaling

M7.9c measures how cost grows with history length. It has two parts: append-only slot publication
on the loopback S3 emulator, and native commit chains on the local store. `--history` adds both
parts to the [offline report](m79a-report.md). The report also accepts `--m79b`
([workloads](m79b-workloads.md)) and the other flags in the same run. Use an existing build with
HDF5, test hooks and slots enabled, live read and smoke OFF, and neither live executable present.
No AWS credentials or endpoint are needed.

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79c-$(date -u +%Y%m%dT%H%M%SZ)" \
  --history --measured 3 --warmup 1
```

The manifest milestone is `M7.9c` when `--history` is present, also when it is combined with
`--m79b`. `parameters.history` is true, and the depth lists are recorded as `history_depths`,
`history_workloads`, `slot_step_depths` and `slot_chain_depths`.

## Cost

With `--history` alone, the report starts `7 + 25 * (measured + warmup)` child runs. The 7 are the
discovery run and the baseline native CSVs, amplification and trials of both policies. Each trial
adds 1 `bench_s3_discovery slots` run and 24 `bench_native_traffic history` runs: 2 policies, 4
depths and 3 workloads. That is 107 runs at `--measured 3 --warmup 1`. With other flags the counts
add up. The smoke report used `--measured 1 --warmup 0` and started 32 runs.

## Direct commands

```sh
B=build/hdf5/release/m79b
$B/bench_s3_discovery slots
OBJSTORE_TEST_MAP=fixed  $B/bench_native_traffic history 16 rolling_4k
OBJSTORE_TEST_MAP=hybrid $B/bench_native_traffic history 16 cross_extent_4k
```

`DEPTH` is 1, 4, 16 or 64. `WORKLOAD` is `hot_4k`, `rolling_4k` or `cross_extent_4k`.

## Loopback slot scaling

Files: `slot_history.csv` (one row per case) and `slot_history_samples.csv` (one row per trial and
case, with `stage`, `trial` and `elapsed_ns`). The store is an append-only slot sequence. A reader
or writer must probe slots from the start, so each operation issues GETs in proportion to the
number of slots already published.

- `step` cases, depth `N` in {0, 1, 4, 16, 64, 100}: `get_ref` and `put_ref` run against `N`
  pre-seeded slots. `get_ref` and `put_ref` issue `N + 1` GETs (`get_ref` on `N = 0` is
  `not_found`). `put_ref` publishes slot `N + 1`. `stale_put_ref` then contends against the `N + 1`
  occupied slots with the stale depth-`N` condition: it issues `N + 2` GETs and 1 PUT that returns
  `412`, and it has outcome `lost`. `put_ref` and `stale_put_ref` send one 80-byte PUT.
- `chain` cases, `M` in {1, 4, 8, 16}: `publish_chain` publishes `M` sequential ref-head slots
  (`1..M`), not commit objects. It issues `M` PUTs and `M(M+1)/2` cumulative GETs in total.

Columns: `kind`, `depth`, `operation`, `outcome`, `selected_slot`, `get`, `head`, `put`,
`request_body_bytes`, `response_body_bytes`, then the derived `total_http_requests`
(`get + head + put`), `gets_per_publication` (`get / put`, 0 when `put` is 0), `samples`,
`median_elapsed_ns` and `p95_elapsed_ns`. The validator checks every non-timing field against the
formulas above, requires the same non-timing values in every trial, and requires positive
elapsed times.

## Native commit-chain scaling

Files: `native_history.csv` (one row per policy, depth and workload: 24 rows) and
`native_history_samples.csv` (one row per case and trial: `24 * (warmup + measured)` rows). Policies are `fixed` and `hybrid`. Depth `D` is
in {1, 4, 16, 64}. Workloads are `hot_4k` (the same 4 KiB page edited `D` times), `rolling_4k` (`D`
different pages in one extent) and `cross_extent_4k` (`D` different pages spread over up to 3
extents).

The dataset is a 4 MiB contiguous `int32` dataset. An untraced native full-rewrite commit `C_0`
(`origin`) writes it. For `C_0`, `fault_t::ref_unknown` applies the ref update on `"main"` but
returns an uncertain outcome. That leaves the origin transaction, not the ref, in `OS_UNRESOLVED`
for the later traced `os_reconcile`.
Then `D` traced updates of 4 KiB each follow, one commit per update.

Measured per case:

- Update traffic: step 1 reports `first_get_bytes` and `first_put_bytes`. Step `D` reports
  `last_get_calls`, `last_get_bytes`, `last_put_calls`, `last_put_bytes`, `last_node_bytes` and
  `last_created_immutable_bytes`. The cumulative columns are `total_get_calls`, `total_get_bytes`,
  `total_put_calls`, `total_put_bytes` and `total_created_immutable_bytes`.
- Stored lineage on disk, as unique objects: `stored_packs`, `stored_nodes`, `stored_commits` (always
  `D + 2`), the byte counts of each and `stored_immutable_bytes`.
- Four cold full-dataset reads: `branch` (ref plus tip), `tip`, `mid` (the commit at `floor(D/2)`)
  and `origin`. `tip` and `origin` report GET calls, GET bytes and `*_node_get_calls`
  (`tip_node_get_calls`, `origin_node_get_calls`). `branch` and `mid` report GET calls and GET
  bytes only.
- Ancestry reconciliation: `os_reconcile(t_origin, D + 1)` issues 1 `get_ref` and `D + 2`
  `get_immutable_commit` calls, which is `D + 3` GETs (`reconcile_commit_get_calls`,
  `reconcile_get_calls`, `reconcile_get_bytes`).

Derived columns: `last_transfer_amplification`, `cumulative_transfer_amplification`,
`lineage_storage_per_dataset`, `branch_vs_tip_get_overhead_bytes`, `tip_read_amplification`,
`mid_read_amplification`, `origin_read_amplification`, `tip_vs_origin_get_ratio`,
`stored_bytes_vs_fixed`, `origin_get_bytes_vs_fixed`, `tip_get_bytes_vs_fixed`, `samples`, and the
median and p95 of each timer (`first`, `last`, `chain`, `branch`, `tip`, `mid`, `origin`,
`reconcile`).

### Validation

Single row: dataset is 4 MiB; step is 4096 bytes; total logical bytes are `4096 * D`; unique pages
and touched extents match the workload; both tree heights are 2; tip tree nodes are `1 + leaves`;
`fixed` has no native extents; `hybrid` origin native extents match the offset-derived count, and
the tip count is that minus the demoted extents; leaf and node counts stay within the radix bound;
update traffic is positive; at `D = 1` the first, last and total traffic are equal; for `D > 1`,
`total_get_bytes >= first_get_bytes + last_get_bytes` and
`total_put_bytes >= first_put_bytes + last_put_bytes`, and the call totals have the lower bounds
`total_get_calls >= last_get_calls + (D - 1)` and `total_put_calls >= last_put_calls + 4 * (D - 1)`; `stored_commits == D + 2`; stored node bytes are
nodes times the node size; stored immutable bytes equal the sum of pack, node and commit bytes;
`branch` is exactly `tip` plus one GET and one ref; at `D = 1` `mid` equals `origin`;
`reconcile_commit_get_calls == D + 2`, `reconcile_get_calls == D + 3`; all timers are positive.

Across rows: the origin tree and the origin read are identical for every depth and workload of a
policy; `stored_commits`, `stored_immutable_bytes`, `total_put_bytes`, `reconcile_get_calls` and
`reconcile_get_bytes` strictly increase with depth; at `D = 1` all three workloads are the same
edit and must agree; logical fields agree between policies; and non-timing fields do not change
between trials.

## Findings

These counts come from deterministic Release runs of the M7.9c report. Timings are not used here.

- **Update traffic is $O(1)$ per step.** (This is about GET and PUT traffic, not execution time.)
  Every case has `last_put_bytes` of 33,247 and `last_get_bytes`
  of 123,567 at `D` from 1 to 64 for `fixed`. Cumulative PUT bytes are exactly `D` times the step
  (2,127,808 at `D = 64`). `hybrid` reads 111,311 GET bytes on the first step, while it still
  holds promoted extents, and 123,567 on the last step for `D > 1`, once the edit has demoted the
  extent. It is not growing with `D`.
- **Storage grows linearly.** `stored_packs` is `D + 2` (3, 6, 18 and 66 for `D` of 1, 4, 16 and 64). `fixed` `stored_immutable_bytes` go from 4,310,049 at `D = 1` to 6,137,238 at `D = 64`.
- **Pack-header fragmentation costs 64 bytes per distinct commit pack on `tip` reads.**
  - `hot_4k` under `fixed`: `tip_get_bytes` adds a constant 64 bytes over `origin` (4,293,211
    against 4,293,147), and 2,068 against 2,067 GET calls, across all `D`.
  - `hot_4k` under `hybrid`: the edit demotes one of the three promoted extents of `origin`, so
    `tip_get_bytes` adds 12,384 bytes (4,268,571 against 4,256,187) across all `D`. That is one
    12,320-byte leaf node plus one 64-byte pack header.
  - `rolling_4k` and `cross_extent_4k` under `fixed`: `tip` GET calls rise from 2,067 at `origin`
    (2,068 at `D = 1`) to 2,131 at `D = 64`. That is 64 more pack-header GETs, or 4,096 bytes.
- **Historical `origin` reads are $O(1)$.** `origin` GET bytes and calls do not change with `D`:
  4,293,147 bytes in 2,067 calls for `fixed`, and 4,256,187 bytes in 2,064 calls for `hybrid`.
  `hybrid` keeps its 3 promoted extents at `origin`, even where `cross_extent_4k` demotes all 3
  at `tip` (`tip_native_extents` is 0 for `cross_extent_4k` at `D` of 4, 16 and 64). Then `hybrid`
  `tip` reads cost more than `origin` (4,297,243 against 4,256,187 at `D = 64`).
- **Reconciliation is linear.** `reconcile_get_calls` is `D + 3` (4, 7, 19, 67) with 677, 1,274,
  3,662 and 13,214 GET bytes.
- **Slot publication is linear per advance and quadratic per chain.** A single `get_ref` or
  `put_ref` costs `N + 1` GETs (101 at `N = 100`) and `stale_put_ref` costs `N + 2` (102). A chain
  of `M` publications costs `M(M+1)/2` GETs: 1, 10, 36 and 136 for `M` of 1, 4, 8 and 16, which is
  2.5, 4.5 and 8.5 GETs per publication for `M` of 4, 8 and 16.

## Scope limits

- The native cases use the local store interface. No request crosses a network.
- The slot cases use an IPv4 loopback emulator. They count requests and bytes. They are not S3
  latency or cost, and the loopback elapsed time does not predict AWS.
- The chain has one writer. Concurrent writers, retries and faults are not measured.
- There is no garbage collection or pack compaction. All lineage objects stay stored.
- No live AWS latency or cost is measured. Live read and smoke switches are OFF.
