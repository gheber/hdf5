# M7.9b.6: consolidated workload characterization

`--m79b` runs the five M7.9b workload suites in one report and adds a cross-suite summary. It is
a shortcut for `--sweep --locality --scaling --layout --reads` plus `m79b_summary.csv`. Without
`--m79b` the earlier flags, files and manifests are unchanged. The suites are the
[modification sweep](m79b-modification.md) (M7.9b.1), [locality](m79b-locality.md) (M7.9b.2),
[scaling](m79b-scaling.md) (M7.9b.3), [layout](m79b-layout.md) (M7.9b.4) and
[reads](m79b-reads.md) (M7.9b.5), run through the [offline report](m79a-report.md). Use an
existing build with HDF5, test hooks and slots enabled, live read and smoke OFF, and neither live
executable present. No AWS credentials or endpoint are needed.

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79b6-$(date -u +%Y%m%dT%H%M%SZ)" \
  --m79b --measured 20 --warmup 1
```

## Cost

The report starts `7 + 194 * (measured + warmup)` child runs: 7 for discovery and the baseline
csv, amplification and trials of both policies, and one per case and trial. That is 783 runs at
`--measured 3 --warmup 1` and 4,081 at `--measured 20 --warmup 1`. Cases per policy: 24 sweep, 7
locality, 18 scaling, 24 layout and 24 reads, 97 in total, 194 for both policies.

## Output

The directory holds 18 CSV files and `manifest.json`: `discovery.csv`, six baseline native CSVs
(traffic, amplification and trials for each policy), the summary and samples CSV of each of the five
suites, and `m79b_summary.csv`. Only the final `manifest.json` marks a complete report. The
manifest milestone is `M7.9b.6` and `parameters.m79b` is true; every suite parameter block is
recorded. The validation text claims repeat stability only when `measured + warmup >= 2`.

`m79b_summary.csv` has ten rows: the five suites in milestone order for `fixed`, then for
`hybrid`. Columns: `suite`, `milestone`, `policy`, `direction`, `cases`, `samples`,
`promoted_cases` (cases with `native_extents > 0`), `total_native_extents`, `primary_metric`,
`min_primary_amplification`, `max_primary_amplification`, `secondary_metric`,
`min_secondary_amplification`, `max_secondary_amplification`, `total_primary_bytes`,
`primary_bytes_vs_fixed`, `min_median_ns`, `max_median_ns`.

| Suites | Direction | Primary | Secondary | Total bytes | Median |
| --- | --- | --- | --- | --- | --- |
| sweep, locality, scaling, layout | write | `transfer_amplification` = PUT bytes / logical bytes | `total_amplification` = (PUT + GET bytes) / logical bytes | sum of `update_put_bytes` | `median_transaction_ns` |
| reads | read | `cold_read_amplification` = cold GET bytes / logical bytes | `warm_read_amplification` | sum of `cold_get_bytes` | `median_cold_ns` |

`primary_bytes_vs_fixed` is the suite's total divided by the `fixed` total of the same suite.

## Cross-suite validation

`summarize_m79b` refuses the report, with a message naming the rule, when any of these fails:

1. All five summaries exist with unique non-empty header columns and uniform row widths, match the
   exact ordered case lists of the five workload matrices (24, 7, 18, 24 and 24 rows per policy),
   carry zero `native_extents` on every `fixed` row, have `samples == measured`, and have positive
   `logical_bytes`, positive `fixed` primary byte totals and positive median times.
2. For all 67 fresh-parent pairs (24 sweep, 7 locality, 12 scaling cases other than `demote_4k`,
   24 layout), `fixed - hybrid` equals `hybrid native_extents * 12,320` for `update_put_bytes`,
   `node_bytes` and `post_get_bytes`.
3. For the 6 `demote_4k` pairs, `update_put_bytes` is equal and `post_get_bytes` differs by
   `hybrid native_extents * 12,320`.
4. For the 24 reads pairs, the cold GET byte saving equals the cold node GET byte saving, the
   avoided cold node GET calls are between 0 and `hybrid native_extents`, the cold node GET byte
   saving equals `avoided_calls * 12,320`, and `warm_get_bytes` is equal.
5. Overlapping points agree. Per policy, sweep `aligned` 65,536 and locality `single_64k` agree in
   offset, address, pages, native extents, update GET and PUT counts and bytes, created immutable
   bytes, and post-read GET counts and bytes. Per policy, layout `full_expand` of `contiguous` and
   `chunk_64k` agrees with every reads row of that layout in storage, EOF, tree height, nodes,
   leaves and native extents. `scaleoffset_64k` is not tied this way: the reads fixture is a
   different compressed file.

## Characterization (Release run, store interface counts)

1. **Transaction floor and alignment (M7.9b.1).** In the 6 MiB modification sweep, single-page
   updates hit a floor of 45,567 PUT bytes. Hybrid transfer amplification falls from 11,391.75x at
   4 B to 1.008x at 4 MiB aligned (1.012x shifted). Each uncached partial boundary page adds a
   4,096 B store GET.
2. **Locality and partial-page read-modify-write (M7.9b.2).** Writing 64 KiB as scattered full
   pages inside one 1 MiB region costs the same PUT and GET bytes as one contiguous write. Each
   extra touched 1 MiB region adds 12,320 B (one leaf node). `adjacent_256b_x256` adds 65,536 B of
   RMW GETs without increasing PUT bytes. `page_strided_256b_x256` reaches 16.65x (fixed) and
   16.46x (hybrid) write amplification and 32.73x / 32.54x total amplification; hybrid still
   promotes the region to one native extent because all 256 reconstructed pages are replaced.
3. **Scaling, promotion and demotion from 256 KiB to 32 MiB (M7.9b.3).** At 4 MiB and above,
   `tail_4k` PUTs 61,987 B and `demote_4k` PUTs 33,247 B regardless of dataset size. Every promoted
   native extent saves exactly 12,320 B of node traffic; on `full_rewrite` at 32 MiB, hybrid cuts
   node PUT bytes by 85.3% (29 native extents). Boundary regions stay as leaves when page 0 shares
   HDF5 metadata flushed in a separate pack or when the 4,091-page (16 MiB) pack target splits a
   1 MiB region across packs. Demoting an inherited extent adds zero PUT bytes, saves 12,256 B of
   update GET traffic, and preserves 12,320 B of full post-read GET savings per remaining extent.
4. **Layouts and `scaleoffset` compression (M7.9b.4).** `contiguous` and `chunk_64k` invert 64 KiB
   2D-tile and row-band costs (`tile_64k`: 8.64x vs 1.70x write; `band_64k`: 1.70x vs 8.70x write).
   Sub-page `chunk_1k` amplifies cold full-dataset reads to 5.14x (5.145x fixed, 5.139x hybrid) and
   unaligned `chunk_4k` to 2.05x fixed / 2.04x hybrid. On `chunk_1m`, chunk RMW drives `tile_64k`
   to 16.71x write (32.96x total) and `band_64k` to 32.91x fixed / 32.73x hybrid write (65.23x /
   65.04x total). Under `scaleoffset_64k`, expanding chunks reallocate at EOF (+63,510 B on
   `tile_64k`, +432,282 B on `band_64k`, +3,175,500 B on `full_expand`), whereas `full_compact`
   truncates EOF by -524,288 B with 0.100x write amplification and 0.165x cold full-read
   amplification.
5. **Read patterns and caches (M7.9b.5).** `objstore_vfd` reports `*flags = 0`, so HDF5 does not
   sieve `contiguous` reads (`default` equals `raw_off`). HDF5's 8 MiB default chunk cache (`rdcc`)
   eliminates all warm store GETs on `chunk_64k` and `scaleoffset_64k` and cuts cold `hot_tile`
   amplification to 0.44x (hybrid `chunk_64k`) and 0.19x (`scaleoffset_64k`). Disabling `rdcc`
   (`raw_off`) increases cold GET bytes by up to 39.1x relative to `default` (`chunk_64k`
   `hot_tile` hybrid, reaching 17.19x of logical bytes), while cold read amplification reaches
   129.0x of logical bytes (`chunk_64k` `raw_off` `strided_col` fixed). Per-session radix node and
   pack-header caches remove all warm node GETs, whereas `os_store_t` caches nothing across
   sessions (`reopen` repeats `cold` byte-for-byte).

## Candidate optimizations (not implemented)

The baseline motivates, without proving: a clean-page or coalesced extent read path in the engine;
cross-session node and pack-header caching; deferred partial-page RMW materialization; an
extent-aligned pack capacity target; and chunk-geometry guidance matched to application slice shape.
Each needs its own measurement against this baseline.

## Scope

These are local store interface counts and IPv4 loopback discovery timings of single-writer
transactions, with the built-in `scaleoffset` filter only. They are not S3 wire bytes, disk usage,
or live AWS latency or pricing. No external network or live AWS endpoint is contacted.
