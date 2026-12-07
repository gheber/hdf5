# Native map EXISTS parity: is the +13.4% slowdown real?

## Conclusion

The earlier claim, "the option library is 13.4% slower for EXISTS with a 64 MiB
cache", is **not reproduced and is not supported as a causal claim**.

In this controlled run, with 20 paired trials per cell at the 64 MiB cache,
every 95% bootstrap interval for the paired median difference in the four-pass
mean includes zero. The option-library estimates are no larger than the
variation seen in byte-identical controls. This is not an equivalence test.

This report does not show that the option has zero cost. For EXISTS at 64 MiB
the upper ends of the 95% intervals are +6.6% (`corrected64`) and +3.75%
(`measured64`). A steady +13.4% effect is outside these intervals under this
analysis, but these are not general bounds across hosts or run arrangements.
The analysis cannot exclude a cost of a few percent. It also does not explain the earlier
+13.4%. The cause of that number is **not attributed**. Plausible causes (code placement,
host noise during the eight-pair run, a one-time fluke) were not separated.

The unchanged-source control moved by as much as the option libraries did.
Section "What the controls show" gives the numbers.

## Scope and status

- Experiment driver: [`exists_parity.py`](exists_parity.py). Independent audit:
  [`exists_parity_review.py`](exists_parity_review.py).
- Output: `build/hdf5/release/exists-parity-20261207T030650Z` (outside the checkout).
- No production source changed. The heap cap remained 64 KiB in every trial;
  64 MiB below refers to the **metadata cache**, not the heap block size.
- The 64 MiB cache cells have **20 trials** each. The default cache (0) cells
  have **6 trials** each; they were not extended. Treat the default cache cells
  as low-power.
- The earlier `summary.json` and `audit-passed.json` (first 6 trials, 144
  processes) were kept as `summary-first6.json` and `audit-passed-first6.json`.
  The current `summary.json` and `audit-passed.json` cover all trials.

### How the run was reconciled

An extension process (`exists_parity.py timing --caches 64 --start 6 --trials 20`)
was found running when this work resumed. It was not duplicated or restarted.
Its log, `timing-extension-t6-t19.log`, reports trials 7 to 20 complete. After
it exited, I checked that no timing process remained, and then counted the
receipts:

| Trials | Files per trial | Reason |
|---|---|---|
| 0 to 5 | 24 timing logs (4 cells x 6 variants) | first run, both caches |
| 6 to 19 | 12 timing logs (2 ops x 6 variants) | extension, 64 MiB cache only |

Total 312 timing processes, each with a `.json` receipt. The `audit` stage
passed on all 312 and reported `receipts_verified: true`: 1,248 passes and
24,960,000 timed calls. For each process the audit checks the argument list,
exit code, log hash, executable hash, resolved library path and hash,
`LD_LIBRARY_PATH` and `MAP_HEAP_CAP_KIB=0`.

The audit stage verifies receipts and aggregates; it does not itself assert
statistical significance or completeness of the expected trial grid. Its variant
intersection can silently omit a missing variant. The independent review script
`exists_parity_review.py` checks the exact set of 312 logs and 312 receipts,
including trial indices and all six variants, and rejects missing or extra files.
It passed for this retained dataset: 1,248 passes and 24,960,000 timed calls.
It also checked current executable, fixture and library hashes against setup
and retained artifacts, and recomputed the summary values. The intervals below
come from that standalone script (see "Method").

## Setup and controls

One executable (`map_lookup_continuous`, sha256 `86c0232a…f008b`), one fixture
(`cap64-n100000-v64.h5`, 100,000 entries, 64 KiB heap blocks, sha256
`e6699de3…82dc0`), one pinned CPU (`taskset -c 0`), 20,000 random lookups per
pass, four passes per process, environment cleaned of driver and preload
variables. `MAP_HEAP_CAP_KIB=0` is set for every variant, so the option
property is never set; only the library differs. Order of variants rotates by
trial, reverses on alternate rotations, and also shifts per cell.

During setup, one `ldd` check and one separate `LD_DEBUG=libs` probe per variant
showed the expected library path; each loader probe initialised one `libhdf5`.
These were not traces of each timed process. Timing receipts bind the selected
library path and hash by filesystem inspection, not by observing the runtime
loader. They also omit `LD_PRELOAD`, `LD_DEBUG` and `MALLOC_PERTURB_`, although
the timing script clears those variables. The fixture hash matches setup and
the retained fixture manifest now; it was not recorded in each timing receipt.

| Variant | Library | sha256 prefix | Purpose |
|---|---|---|---|
| `orig` | baseline library from the retained heap-option build | `7db2b8e9` | reference |
| `orig_copy` | byte copy of `orig` at another path | `7db2b8e9` | path and file-identity control |
| `relink_only` | original objects, relinked with the baseline link command | `7db2b8e9` | link procedure control |
| `nochange` | the three changed source files recompiled **unmodified**, then relinked | `7db2b8e9` | recompile control |
| `corrected64` | retained cleanup-validation option library | `37240807` | option library, corrected |
| `measured64` | retained original option library (the one measured earlier) | `8a0b05d7` | option library, as first measured |

Evidence for the controls (`setup.json`):

- `orig`, `orig_copy`, `relink_only` and `nochange` have **identical bytes**
  (21,208,576 bytes). The recompiled objects for `H5Mnative.c`, `H5Pmcpl.c`
  and `H5HF.c` are byte-identical to the original objects. So these four are
  the same machine code, and any difference between them is measurement noise
  plus any effect of path or load order. They give a noise floor, not a code
  difference.
- `corrected64` is 21,222,464 bytes and `measured64` is 21,221,896 bytes, both
  about 13.7 KiB larger than `orig`.

### Compiler and link differences

- Compiler for the recompiled objects: `/usr/bin/cc`, which resolves to
  `x86_64-linux-gnu-gcc-15`, GCC 15.2.0 (Ubuntu 15.2.0-16ubuntu1). Flags are
  taken from the baseline build's command line: `-O2 -g -DNDEBUG -std=gnu11
  -fPIC` plus the warning flags. Linker: GNU ld 2.46.
- Byte-identical `nochange` objects establish identical object bytes, not the
  historical compiler or flags that produced them.
- The review compared all three compile receipts and the link receipt for
  each of `measured64`, `corrected64` and `nochange` with the retained baseline
  Ninja commands, using `ninja -t commands` only. All matched after the expected
  substitutions: source and object paths, removal of dependency-output options,
  the added option include directory, link output path and replacement objects.
  Compiler paths, optimization flags, definitions, baseline includes, warning
  flags and remaining link arguments match. Receipt log hashes and exit codes
  passed, as did the retained prototype source and library hashes. No build ran.
  This closes the command-line gap, not historical compiler binary identity:
  the receipts do not bind a compiler binary hash or compile/link output hashes.
- The option libraries differ from `orig` by source changes in three files:
  they add `H5HF_map_max_direct_size`, `H5Pset_map_heap_block_size` and
  `H5Pget_map_heap_block_size`, and grow `H5M__native_create`,
  `H5M_native_storage_copy`, `H5VL__native_map_optional` and `H5P__mcrt_reg_prop`.
- Host: AMD EPYC (virtual machine, 12 CPUs), kernel 7.0.0-44-generic. No
  `cpufreq` governor interface is exposed, so frequency scaling could not be
  checked or pinned. The load average rose from about 0.2 to about 1.0 during
  the extension. The serial benchmark itself contributes to load average, so
  this does not establish that another workload ran. The CPU was pinned, but
  other CPUs, hyperthread siblings and the hypervisor were not controlled.

## Method

- Metric: mean per-operation time (µs) over all four passes of one process.
  Pass 1 includes cold cache fill and is much slower (about 4.2 µs against
  2.8 µs at 64 MiB for EXISTS), so the second reported statistic uses the
  arithmetic mean of passes 2 to 4 within each process. This reproduces the
  later-pass percentages below. It is not `summary.json`'s `later_us_median`,
  which uses the median of those three passes. The review JSON includes both
  definitions explicitly; the report uses the mean definition throughout.
- Paired difference: for each trial, `100 × (variant / orig − 1)`, using the
  same trial's `orig` process. Reported: median over trials.
- Interval: 5,000 bootstrap resamples of the per-trial paired differences,
  taking the median of each resample. The standalone review uses Python stdlib
  `random.Random(20261207)`, reset for each distribution, and `randrange(n)`
  for each of the n draws. Endpoints use linear interpolation at `(5000-1)*p`,
  for p = 0.025 and 0.975 (Hyndman-Fan type 7). This is a new reproducible
  calculation, not exact reproduction of the unavailable `/tmp/an.py`.
  At 64 MiB, the displayed intervals agree to two decimals except GET
  `measured64`: its four-pass upper endpoint is now +5.22% rather than +5.21%,
  and its later-mean upper endpoint is +4.47% rather than +4.23%.
  These changes do not change the conclusions. With 20 trials and heavy-tailed
  outliers, the intervals are approximate; with 6 trials they are very rough.
  Resampling assumes exchangeable trials and does not account for host or
  order effects or the decision to extend the initial six trials.
- "Slower" counts trials where the paired difference is above zero.

## Results at 64 MiB cache (20 trials)

Mean per-operation time, all four passes.

### EXISTS

| Variant | Median µs | Paired median vs `orig` | 95% interval | Slower trials |
|---|---:|---:|---:|---:|
| `orig` | 3.236 | reference | | |
| `orig_copy` | 3.213 | +0.25% | -3.30% to +4.98% | 10/20 |
| `relink_only` | 3.277 | +3.34% | -1.33% to +9.84% | 13/20 |
| `nochange` | 3.328 | +5.69% | -2.40% to +8.91% | 13/20 |
| `corrected64` | 3.138 | -0.14% | -3.75% to +6.60% | 9/20 |
| `measured64` | 3.284 | +0.36% | -4.49% to +3.75% | 12/20 |

Passes 2 to 4 only (paired median, 95% interval, slower trials):
`orig_copy` +0.79% (-3.90 to +3.20, 11/20); `relink_only` +2.16%
(-1.17 to +6.73, 13/20); `nochange` +5.05% (-4.16 to +8.49, 12/20);
`corrected64` -0.86% (-3.60 to +4.00, 9/20); `measured64` -0.74%
(-6.09 to +2.32, 9/20).

### GET

| Variant | Median µs | Paired median vs `orig` | 95% interval | Slower trials |
|---|---:|---:|---:|---:|
| `orig` | 3.800 | reference | | |
| `orig_copy` | 3.802 | +0.69% | -5.07% to +3.72% | 12/20 |
| `relink_only` | 3.984 | +2.64% | -2.90% to +8.10% | 11/20 |
| `nochange` | 4.018 | +7.59% | -1.05% to +13.20% | 14/20 |
| `corrected64` | 3.845 | +3.00% | -2.02% to +4.87% | 13/20 |
| `measured64` | 3.788 | -4.88% | -8.07% to +5.22% | 8/20 |

Passes 2 to 4 only: `orig_copy` +0.82%; `relink_only` +2.20%; `nochange`
+6.12% (-3.78 to +13.13); `corrected64` +0.03%; `measured64` -5.64%
(-9.41 to +4.47). All intervals include zero.

### Comparison with the first six trials

The first six trials for EXISTS at 64 MiB gave `corrected64` -3.74%,
`measured64` +3.49%, `nochange` +6.24% against `orig`. After 20 trials the
same statistic is `corrected64` -0.14%, `measured64` +0.36%, `nochange` +5.69%.
So the first two moved toward zero as data accumulated. That is consistent
with noise, and it shows that six trials were not enough. The `nochange` figure stayed near +6% but its interval still includes
zero, and `nochange` is byte-identical code to `orig`.

## Results at the default cache (6 trials only)

Paired median vs `orig`, mean over four passes. Intervals include zero in every
row and are wide (roughly ±10% or more). These cells are reported for
completeness only.

| Op | `orig_copy` | `relink_only` | `nochange` | `corrected64` | `measured64` |
|---|---:|---:|---:|---:|---:|
| EXISTS | +2.36% | +2.36% | +6.22% | -2.44% | -1.13% |
| GET | +6.52% | +6.94% | +7.94% | +1.86% | +5.79% |

Pass 1 at the default cache costs about 20 µs per operation and dominates the
four-pass mean. Passes 2 to 4 are near 4.5 to 5.3 µs.

## What the controls show

1. The three variants with identical code to `orig` (`orig_copy`,
   `relink_only`, `nochange`) have paired medians from +0.25% to +7.59% in the
   64 MiB cells. `nochange` is the largest in both EXISTS (+5.69%) and GET
   (+7.59%), even though its bytes equal `orig`.
2. The largest deviation among the option libraries at 64 MiB is -4.88%
   (`measured64`, GET) and +3.00% (`corrected64`, GET). Those are no larger
   than the deviations of the identical-code variants.
3. A +13.4% effect was reported earlier. No variant here, identical code or
   option code, shows it. The maximum paired median is +7.59%, on code that is
   byte-identical to the reference.
4. Identical bytes gave paired medians of +3% to +8% for `relink_only` and
   `nochange` in this setup, although their intervals include zero. I did not
   prove that this is a systematic effect rather than noise. If it is
   systematic, plausible reasons are file identity (page cache placement,
   mapping address) or run order; neither was tested, and I cannot say which
   applies. Either way, a single paired comparison of two different library
   files, as in the earlier eight-pair test, should not be read as a precise
   measure of a few-percent code effect.

## Instruction counts and layout (separate from timing)

These analyses were run only after all timing processes had finished. No timing
ran during them.

Callgrind instruction counts, 64 MiB cache, EXISTS, 5,000 lookups, 2 passes,
one process per variant (one run each, so no variance estimate):

| Variant | Total instructions |
|---|---:|
| `orig` | 137,068,697 |
| `orig_copy` | 137,068,936 |
| `relink_only` | 137,068,920 |
| `nochange` | 137,068,873 |
| `corrected64` | 137,069,160 |
| `measured64` | 137,069,304 |

The option libraries execute 463 (`corrected64`) and 607 (`measured64`) more
instructions than `orig` over about 137 million, a difference of about
0.0003% to 0.0004%. The identical-code variants differ from `orig` by 176 to
239 instructions. With one run per variant, the share due to run-to-run
variation cannot be estimated; these controls do not establish that most of
463 or 607 instructions are noise. The total instruction counts are nearly
equal, but instruction count alone does not measure time per instruction,
cache effects or branch effects and cannot settle the timing cause.

Where the instructions go in `orig` (callgrind): about 38% in
`H5_checksum_lookup3`, 5.5% in `H5C_protect`, 4.2% in `memcpy`, 3.0% each in
`H5C_unprotect` and `H5B2__locate_record`. `H5Mexists` and the map native
operate path are small shares (for example `H5M__operate` about 1%). I did not
produce per-variant function tables; only totals were compared.

Layout (`nm`, `readelf`, `objdump`):

- `H5Mexists` is 0x312 bytes in all six libraries and its instruction
  sequence is identical in `orig`, `corrected64` and `measured64` once
  addresses are masked (same hash of normalised disassembly, 169 instructions).
- The four identical-code libraries have the same symbol addresses.
- In the option libraries, `H5Mexists` moved from 0x1efe20 to 0x1efe60
  (+64 bytes). 1,721 symbols moved by 2,304 bytes in `corrected64` (2,112 in
  `measured64`), and others by 832, 4,128 or other offsets. 2,297 symbols did
  not move. `.text` grew from 0x3c3112 to 0x3c3a12 (`corrected64`) and 0x3c3952
  (`measured64`).
- `H5M__operate` is 16 modulo 64 in `orig` and 0 modulo 64 in `corrected64`.
  `H5Mget`, `H5M__bt2_compare`, `H5C_protect`, `H5B2_find` and
  `H5_checksum_lookup3` keep the same alignment modulo 64 in both.
  `H5Mexists` is 32 modulo 64 in both libraries, because both addresses
  (0x1efe20 and 0x1efe60) end in 0x20 modulo 0x40.

So the option libraries have matching normalised `H5Mexists` instructions
but a different layout for part of the library. This does not establish
identical machine code throughout the lookup path. It is consistent with a
code-placement explanation for a few-percent effect, but I have **not shown
it**. The layout difference is an observation, not a cause that I tested.
The review checked the retained symbol and section listings against the
current libraries and independently matched 169 normalised `H5Mexists`
instructions in `orig`, `corrected64` and `measured64`. Normalisation masks
RIP-relative displacements and branch addresses. Callgrind totals match the
hashed logs, but the `.out` files have no contemporaneous digest in receipts.

## What this does and does not establish

Established, with the observed evidence:

- The 20-trial EXISTS measurement at 64 MiB does not show the option library
  slower than the unchanged one: paired medians -0.14% (`corrected64`) and
  +0.36% (`measured64`), both with 95% intervals that include zero.
- Byte-identical libraries showed paired medians up to +5.7% (EXISTS) and
  +7.6% (GET) in the same setup, with intervals that include zero. A
  difference of that size is therefore within what this method can produce
  without any code change.
- Instruction counts for EXISTS differ by under 0.001% between the option and
  unchanged libraries.
- The source of the lookup path is unchanged, and the `H5Mexists` machine code
  is identical after address masking.

Not established:

- That the option has no cost. For EXISTS at 64 MiB the four-pass intervals
  are -3.75% to +6.60% and -4.49% to +3.75%, so they do not exclude a real
  effect of a few percent.
- Why the earlier eight-pair test gave +13.4% (slower in 8 of 8 pairs). It
  could have been chance, a file-identity effect of the kind the controls
  suggest, host load at that time, or code placement. I did not reproduce the
  earlier procedure, and the data cannot separate these causes. I cannot
  attribute causality.
- That layout is the cause of any difference. No placement-randomising
  experiment (for example, padding or reordering functions) was run, and no
  hardware counters were collected.
- Anything about the default cache, where only six trials exist.
- Anything about other CPUs, compilers, data sizes or access patterns.

## Risks and remaining gaps

- The load average rose during the extension (0.18 to 1.04). This does not
  separate benchmark load from other host activity. Host interference remains
  possible, and its timing effect was not measured.
- Pass 1 (cold) and the outlier trials inflate means; medians are used. A few
  outliers are large (`nochange` EXISTS has one pair at +278.9%).
- Retained compile and link commands match the baseline after the expected
  substitutions, but historical compiler binary identity remains unverified
  (see "Compiler and link differences").
- Loader evidence is per setup variant, not per timing process. Timing receipts
  do not bind a fixture digest or all loader-related environment variables.
- The original audit does not enforce the expected trial grid. The standalone
  review establishes completeness for this dataset without changing that audit.
- Callgrind was run once per variant. Hardware counters (`perf stat`) were not
  collected, so cache and branch effects are unmeasured.
- The bootstrap intervals are approximate and no multiple-comparison
  correction is applied across the 20 variant and cell comparisons (5 variants,
  4 cells).

## Recommendation

Do not repeat the 13.4% figure as a finding of slowdown. Use this conclusion:

> No EXISTS slowdown was detected at 64 MiB in these 20 paired trials.
> The paired medians were -0.14% for `corrected64` and +0.36% for `measured64`.
> The regenerated 95% bootstrap intervals were -3.75% to +6.60% and -4.49%
> to +3.75%, respectively. These are conditional estimates, not proof of
> equivalence or general performance bounds. The earlier +13.4% remains unexplained.

If a firmer bound is needed, a future experiment would need more trials and
more than one process-order and file-placement arrangement, with hardware
counters before any conclusion about layout. This review ran no new measurements.

## Artifacts

All under `build/hdf5/release/exists-parity-20261207T030650Z/`:

- `setup.json`, `lib/<variant>/` (libraries, `ldd.txt`, `loader-trace.txt`)
- `timings/` (312 logs with 312 `.json` receipts)
- `timing-extension-t6-t19.log`
- `audit-passed.json`, `summary.json` (20-trial at 64 MiB, 6-trial at default)
- `audit-passed-first6.json`, `summary-first6.json` (first six trials)
- `layout/` (`nm` and section listings, `layout.json`)
- `callgrind/` (six `.out` files and logs)
- `review_analysis.py`, `review-analysis.json` (independent strict review,
  fixed-seed intervals, command comparisons and input hashes)

Replay the independent audit from the workspace root on the host with the
retained artifacts. The receipts contain absolute paths. The script checks the
recorded layout; a source checkout alone is not the measured dataset.

```sh
BENCH=worktrees/hdf5/default-map/docs/native-map-bench
OUT=build/hdf5/release/exists-parity-20261207T030650Z
python3 "$BENCH/exists_parity_review.py" --artifacts "$OUT"
```

This prints JSON without writing. The original review used
`--result review-analysis.json`; the script refuses to overwrite an existing
result. It uses only Python's standard library and read-only inspection commands
(`ninja -t commands`, `nm`, `readelf`, `objdump`). All original artifacts remain
unchanged. The final grid coordinate checked is cache 64 MiB, EXISTS, trial 19,
`measured64`, pass 4.