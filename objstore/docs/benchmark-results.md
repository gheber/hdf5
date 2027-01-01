# Object store benchmark results

The January 1, 2027 S3 comparison supports reading across one missing page **only for scoped S3 writers**. In eight matched workloads this saved 329 requests during edit preparation and transferred 1,347,584 extra range bytes. Publication did not get faster in aggregate. Parent reuse is a separate experiment: it saved storage but increased historical read traffic for small edits.

These are historical Release measurements, not performance guarantees. The [versioned qualification plan](versioned-qualification.md) describes proposed coverage, not completed runs. Local file sizes, loopback HTTP counts and live S3 elapsed times answer different questions. Body bytes count request and response bodies, not protocol overhead or charges.

## Correction replay: how to reconstruct the comparison

### Generate the input before timing

The retained Shaw generator matches `objstore/bench/shaw/correct.py` at `f8c2b6d63a`. With that revision available, import `correct` from that directory and call `correct.write_trace(correct.make_trace(case, seed, steps), "trace.txt")` once per input. It returns the SHA-256 of the serialized trace. For `k10-recent-fixed`, seed 17, the 20-edit pilot trace hashes to `bb62a15acfada72443b4f450a1ef9aa9e84470988ce0e1aa09d8faa01afe217b`. Generate the requested length directly: truncating the local 100-edit file leaves the wrong header and probes.

To reconstruct the model without the script, use one NumPy generator per case. Keep the array order `x`, `y`, `value` for every set of draws. Each is a one-dimensional `float64` dataset with 5,000 initial elements, unlimited extent, chunks of 1,000 and fill value zero.

```text
rng = np.random.default_rng([seed, k, 1 if recent else 2, 1 if fixed else 2])
version 0: draw rng.random(5000) separately for each array
for v = 1 through steps:
    delta = 0 if fixed else [0, 10, -10][(v - 1) % 3]
    resize all arrays by delta; discard the tail on shrink
    on growth, append rng.random(10) to each old array, drawing separately
    n = new length
    if recent:
        w = 1.0 / (np.arange(n) + 1.0)
        ranks = rng.choice(n, k, replace=False, p=w / w.sum())
        positions = np.sort(n - 1 - ranks)
    else:
        positions = np.sort(rng.choice(n, k, replace=False))
    for each array: array[positions] = rng.random(k)
pins = [0, (steps + 1) // 2, steps, rng.integers(0, steps + 1)]
probe = rng.integers(0, 1 << 30)
```

Recent rank zero is the newest row. The cycle repeats lengths 5,000, 5,010, 5,000. All three arrays share the same distinct positions, which can include newly appended rows. The random pin can repeat another pin.

### Replay on loopback and S3

The external C++ pilot driver (`replay.cpp`) combined correction helpers from the adapted Shaw `append.cpp` with S3 writer and verification helpers from `objperf_write.cpp`. The generator alone does not provide this harness or a stock `objperf` replay command.

1. Use a fresh store per cell. With the native `open_writer_s3` harness, select `scoped-adaptive`, 4096-byte pages, no HDF5 page buffer and one-dimensional double data in chunks of 1000. Use the same seed-17 correction trace in each matched pair. Cross the four cases below with [parent reuse](experimental-parent-reuse.md) off and on. The number in each case is the number of selected positions per edit; recent and uniform describe placement, fixed and cycle distinguish extent schedules.
2. Publish the initial image and 20 corrections. Check all 21 slots. Reopen each version in both cached (`cached256`) and uncached modes and verify the data and shape. Also read four pinned versions (first, middle, latest and random). Count those probes in run totals but not in the 42 full reopen totals. Keep creation, edit preparation, publication and verification separate.
3. Compare the adjacent-only writer (Stage 1, prior to `b9a5b7540d`) with the bounded-gap change `b9a5b7540d` integrated at `6c43d141ec` (Stage 2). Merge only within one call and one pack, with a 64 KiB span cap. Stage 2 permits one 4096-byte gap; do not split a later contiguous run to fill it. Reuse is **not** the stage switch. Use the same serialized input for both stages.
4. Audit the loopback server log against client counts before comparing S3 results. For the live data, group the [sanitized rows](benchmark-results.csv) by stage and sum each column before rounding. Pair by case and reuse, never by time proximity. The CSV contains no store or run identifiers.

### Loopback: isolate request changes

Eight cases per row, summed. The original trace used `d394502868`; the contiguous experiment was based on `16ade2532e` and relinked the session implementation into the replay harness.

| Writer | HTTP requests | Pack range GETs | Range bytes | Body bytes |
|---|---:|---:|---:|---:|
| Before coalescing | 30,471 | 18,327 | 100,605,952 | 135,684,304 |
| Stage 1 | 27,652 | 15,508 | 100,605,952 | 135,684,304 |
| Stage 2 | 27,323 | 15,179 | 101,953,536 | 137,031,888 |

Contiguous reads removed 2,819 GETs without extra bytes. An independent range audit found 329 additional two-to-one merges, all in preparation. Each added 4096 bytes; the largest new span was 12,288 bytes. Phase totals alone cannot prove two reads belong to the same call. Nor are most HEADs redundant: of 4,802 traced HEADs, 4,654 were strict freshness checks, 106 were first write checks and only 14 were sizing checks; the other 28 bracketed ledger reads.

**Separate EC2 loopback replay:** all 16 range counts and byte totals matched the reference. Raw Stage 1 and 2 totals were 27,660 and 27,335 requests, with 135,692,632 and 137,044,380 body bytes. The recent-cycle case with reuse off hit two and three duplicate single-page PUTs respectively. Each 412 response added three HEADs and a 4164-byte full GET relative to creation. Subtracting four calls and 4164 bytes per duplicate recovers the reference totals. The reason for the different pack identities was not established. Do not normalize the live data this way.

### Live S3 from EC2: January 1

All 16 runs passed reference checks, one run per cell, no reruns. Each column sums eight runs, not a median or a parallel wall time.

| Metric | Stage 1 | Stage 2 |
|---|---:|---:|
| HTTP requests | 27,652 | 27,323 |
| Range GETs | 15,508 | 15,179 |
| Preparation GETs | 5,861 | 5,532 |
| Body bytes | 135,803,670 | 137,151,534 |
| Preparation (s) | 207.6359 | 199.3754 |
| Publication (s) | 75.0583 | 75.1834 |
| Whole run (s) | 592.5727 | 584.7040 |

Run this Python 3 example beside `benchmark-results.csv` to reproduce the January totals and count pairs where Stage 2 took less time. It matches rows regardless of file order.

```python
import csv
from decimal import Decimal

with open("benchmark-results.csv", newline="") as f:
    rows = list(csv.DictReader(f))
by_stage = {"stage1": {}, "stage2": {}}
for row in rows:
    stage = by_stage[row["stage"]]
    key = row["case"], row["parent_reuse"]
    assert key not in stage and row["slots"] == "21"
    stage[key] = row
first, second = by_stage["stage1"], by_stage["stage2"]
assert first.keys() == second.keys() and len(first) == 8
for col in ("requests", "range_gets", "preparation_gets", "body_bytes",
            "preparation_s", "publication_s", "elapsed_s"):
    a, b = zip(*((Decimal(first[k][col]), Decimal(second[k][col])) for k in first))
    if col.endswith("_s"):
        print(col, f"{sum(a):.4f}", f"{sum(b):.4f}", "faster:", sum(y < x for x, y in zip(a, b)))
    else:
        print(col, sum(a), sum(b))
```

Preparation and total time fell in all eight pairs. The live body increase was 1,347,864 bytes, 280 more than the range-only change. One seed and one time window cannot separate run order or service variation from latency savings. The offline result alone did not justify extra transfer. After the live comparison, `5246d77cac` gated both gap reads and adjacent partial-write batching to scoped S3 writers; `694d9d9c9d` adopted that restriction. Keep Stage 1 elsewhere. These measurements are not a live retest of the final gate.

The integration checkpoint passed 234 offline tests. The gated S3 build covered 296 offline tests across runs: 201 before interruption, 94 remaining and one budget test. `native_s3_slots_budget` initially failed at `stalled_put_s` and then passed three isolated runs. This was not one uninterrupted green suite.

## Parent reuse: space versus history reads

**Local files.** The controls used Python 3.14.4, NumPy 2.6.0, h5py 3.16.0 linked to HDF5 2.0.0, and versioned-hdf5 2.6.0. They used the in-memory model. The local native driver replayed the serialized trace with HDF5 2.4.0 on POSIX, S3 disabled. These versions describe the local runs, not the EC2 environment.

The native Release builds used matching product sources (`e53a9658b0` and `6c02d12325`), with `OBJSTORE_EXPERIMENTAL_PARENT_REUSE` defined only for the on build and its driver. The external adaptation of Shaw `append.cpp` measured file lengths once at the end. For each of the 12 pairs, the trace SHA-256 matched the control trace, and all 101 model hashes, lengths, touched chunk counts and pins agreed.

For each ten-position workload, sum apparent bytes across seeds 17, 23 and 41 after creation and 100 edits. Native counts include the base and metadata but not journals. Whole copies exclude the working file. In-place writes retain no history. Different HDF5 versions and shared disks preclude a timing ranking.

| Case | Native off | Native on | Versioned HDF5 | Whole copies |
|---|---:|---:|---:|---:|
| Recent fixed | 24,815,208 | 17,746,360 | 23,065,729 | 38,854,296 |
| Recent cycle | 28,315,560 | 20,854,012 | 25,994,049 | 41,230,296 |
| Uniform fixed | 37,571,944 | 30,493,780 | 37,324,040 | 38,854,296 |
| Uniform cycle | 39,906,100 | 33,601,940 | 40,065,823 | 41,230,296 |

Reuse saved 28,086,276 pack bytes but added 173,556 index bytes. Net savings were 27,912,720 of 130,608,812 bytes (21.37%). This does not measure requests, heavy corrections or 5,000 versions.

**December 31 live S3 pilot.** The earlier harness used `6fb5b09bf8` with a raised request ceiling of 50,000. All eight loopback audits and eight concurrent S3 cases passed. Each entry is **off / on** for the 20-edit protocol above. Upload includes every edit request body, not just packs. Do not compare concurrent times or pool these runs with January.

| Case | Edit upload bytes | Edit requests | Full reopen requests | All requests |
|---|---:|---:|---:|---:|
| 10 recent fixed | 1,626,544 / 1,217,376 | 3267 / 3179 | 4086 / 4458 | 7795 / 8079 |
| 10 uniform fixed | 2,447,540 / 1,982,208 | 4484 / 4478 | 3483 / 4119 | 8400 / 9027 |
| 10 recent cycle | 2,035,700 / 1,484,904 | 3513 / 3503 | 4236 / 4761 | 8233 / 8751 |
| 1000 uniform fixed | 2,634,800 / 2,634,800 | 4820 / 4820 | 3150 / 3150 | 8367 / 8367 |

For all three small edits, extra reopen requests exceeded the edit savings. The heavy case showed no benefit on these metrics. Keep reuse experimental.

## Earlier writer and map experiments

For the December 29–30 publication tests, use a 4 MiB input and a 4 KiB change. Start an anonymous S3 fixture on loopback first. For example, with `NEW_STORE` set to an unused local directory:

```sh
objperf --mode=update --store="$NEW_STORE" --format=jsonl \
  --s3-bucket=test-bucket --s3-region=us-east-1 --s3-loopback-port=9000 \
  --elements=1048576 --updates=1 --update-elements=1024
```

Use [objperf](objperf.md) for mode-specific flags, map settings and fixture requirements. Repeat with fresh stores for write, update and commit. Triples below follow that order. Publication excludes setup, preparation and verification. Compare only within a campaign.

- **Concurrency was inconclusive.** Three serial/concurrent/concurrent/serial write blocks each used 9 HEAD, 12 GET and 9 PUT per publication. Compute second minus first and third minus fourth, correcting the original reversed second contrast. Concurrent won 4/6 pairs but only 1/3 block means; paired differences ranged from −434.5 to +369.6 ms. Keep serial by default.
- **Bounded reads and verified creation.** Loopback publication requests fell from 30/27/27 to 29/23/23 with bounded reads and to 21/19/19 with immediate verified creation. Whole runs fell from 118/220/220 to 94/177/177. The initial prototype confused unsupported transport with failed dispatch; preserve full readback and duplicate checks. Live S3 compared `7524d9e556` with `c463a0e472` in baseline, optimized, optimized, baseline order per mode. Median publication seconds fell from 1.303/1.116/1.094 to 1.011/0.944/0.873. All six neighboring pairs improved; 20 snapshots verified, two samples per build and mode.
- **Earlier staged writer test.** At `2c1ec0798f` versus `35160e6049`, flush a 1 MiB image, overwrite and flush pages 100–103 separately, then publish. Three alternating S3 pairs per layout gave median times excluding setup of 1335.01 versus 1305.36 ms for ATL03 and 1392.07 versus 1211.84 ms for the 8 MiB paged layout. Only 3/6 pairs improved. All 12 tips verified independently, but a baseline smoke readback stalled or failed. These were not whole HDF5 writes.

### Geometry trades requests for write amplification

The loopback geometry comparison (`5a3df96767`) counts one full readback per node PUT. Live medians are from a separate 18-run S3 comparison, two runs per cell, 30 snapshots verified without retries.

| Map | Loopback node PUT/readback pairs | Publication requests | Update pack upload bytes | Live publication seconds |
|---|---|---|---:|---|
| Fixed 4 KiB | 6/2/2 | 21/19/19 | 12,428 | 1.0372/0.9737/0.8509 |
| Hybrid 4 KiB | 3/2/2 | 15/19/19 | 12,428 | 0.6253/1.0625/0.8547 |
| Fixed 32 KiB | 1/1/1 | 11/16/16 | 65,672 | 0.5190/0.6650/0.6368 |

Hybrid helped initial writes, not edits. Earlier hybrid labels at larger page sizes actually measured fixed geometry. The larger page reduced requests but uploaded more than five times the pack bytes per update.

The loopback bundle prototype `87a7f9a820` used 11/12/12 publication requests. Corrupt readback blocked publication, but ordinary restart and recovery were unsupported. A separate fresh-reader S3 test at `533115df1d` passed 27 runs (three per cell), 45 snapshots and zero retries. Median publication milliseconds were 912/876/1081 for fixed 4 KiB, 476/707/703 for 32 KiB and 648/552/710 for bundles. Edit uploads including preparation and publication were 19,320, 67,612 and 21,132 bytes respectively, not pack-only bytes. Do not infer general format support from the benchmark. A local codec probe (`7162a0b979`) with 4 MiB packs fit a 4 MiB region in 7068 bytes dense and 10,608 after 64 replacements, but an 8 MiB region exceeded the cap after one edit.

## Earlier reads: layout and verification matter

Use the same ATL03 content in original and 8 MiB paged layouts. Compare normalized tool output with ROS3 or local `sec2` before interpreting timing. `first100` reads the benchmark selections, not a full stream.

- **Compact leaves, December 27.** Offline navigation at `2c1ec0798f` found two-level paths and only one fetch per distinct leaf (58 original, 61 paged). A deeper path cache would not remove those GETs. With fresh native compact imports at `0954593edd`, run hot `first100`, no index, concurrency two, three serial S3 runs per arm. Original median fell from 52.149 to 42.365 s (856 to 704 GETs); paged from 35.334 to 28.907 s (541 to 413). All 12 outputs matched ROS3 with 1007 populated blocks each. Imports overlapped; this is not writer throughput. Embedded metadata can hide same-size damage to physical headers or trailers.
- **Early scoped prototype, December 30.** At `e9d4f8c6fc`, run each tool once with default settings and a 240 s limit. The first traffic guard counted acknowledgments; retain only the matched original `h5ls` from that attempt. The table gives live seconds. Both timeouts are failures, not 240 s observations. Completed comparisons matched.

| Tool | Original ROS3 | Original scoped | Paged ROS3 | Paged scoped |
|---|---:|---:|---:|---:|
| `h5ls` | 26.489 | 39.339 | 0.924 | 54.878 |
| `h5stat` | 84.634 | timeout | 1.292 | 158.299 |
| `h5dump -pBH` | 96.486 | timeout | 1.173 | 177.630 |
| `first100` | 64.798 | 144.515 | 17.431 | 157.969 |

A local sweep held page and metadata caches at 4 MiB and 256 KiB. For windows of 0, 16, 64, 256, 1024 and 4096 KiB, range GETs summed over four tools were 8792/6970/6086/5164/4542/4609 original and 6463/2391/1175/619/558/502 paged. All 48 outputs matched. Large unconditional reads amplified transfer on the original layout. The adaptive large-cache prototype later matched all eight live outputs with 9796 GETs, no pack HEADs and 233,541,080 response bytes. Missing-plugin controls had crashed after reporting an unavailable driver; `a2943af8f5` changed the tools to exit 1.

**Production reader, separate comparison.** Use adaptive reads, 64 MiB cache, 8 MiB prefetch and validation `reuse`, not strict. Against `b106be8cc9`, verified leaf caching at `95dbe3561a` reduced loopback GETs from 26,242 to 11,594 without changing the 8365 ranged GETs. All eight live cached comparisons matched `sec2` and loopback counters: 11,594 GETs, zero HEADs, 241,065,792 body bytes. The baseline mixed serial and concurrent runs after an interrupted dump; the cached run was concurrent. This supports fewer metadata reads, not an isolated latency gain or full-stream qualification.
