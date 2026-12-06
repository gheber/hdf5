# Persistent heap and B-tree handles for native maps

## Outcome and recommendation

Retaining the native map's heap and B-tree wrappers reduces warm lookup work and
passes the targeted lifetime checks after two prototype repairs. At 100,000
entries with 64-byte values and a fully cached working set, median paired GET
time falls by 14.25% and EXISTS time by 15.35%. Warm conversion cases have paired
median reductions of 7.88% to 23.23%. Three sampled GET instruction profiles fall
by 11.65% to 21.42%, without removing the second heap read or any conversion.

There is a material trade-off. With the default adaptive metadata cache, the
first pass is 24.79% slower for GET and 16.23% slower for EXISTS. Both regressions
occur in all six paired trials. A separate diagnostic shows cache growth to
8 MiB near lookup 19,900 in the candidate, instead of 14,200 in the baseline.

**Recommendation: keep this as a promising warm-lookup prototype, not an
unconditional production improvement.** The default-cache regression, longer
metadata lifetimes, and file-context ownership need deliberate treatment before
adoption. The naive implementation is unsafe. The repaired implementation
passes the cases below, but this experiment is not a complete lifetime proof.

Production sources and permanent tests remain unchanged. The experiment does
not combine persistent handles with heap-read reuse or smaller heap blocks.
The report and reproduction tools archive the experiment and the full-suite
follow-up below; the production optimization has not been adopted.

## Controlled implementation

The recorded setup baseline on `default-map` is commit `486930d9225`. Its
production `H5Mnative.c` includes the single-path conversion refinement and still
performs the second GET heap read. The external baseline source copies match the
production source at final validation.

Only an external copy of `H5Mnative.c` changes. Each map owns one `H5HF_t` wrapper
and one `H5B2_t` wrapper. Their mutable headers are already shared by the HDF5
metadata cache. The prototype does not copy a tree root or cache a record count
in the map. Other handles therefore see mutations through those same headers.

Creation transfers storage wrappers only after map ownership bookkeeping
succeeds. Opening validates both storage headers and transfers wrappers only on
success. Existing failure paths close local wrappers that were not transferred.
PUT, GET, EXISTS, DELETE, and count queries use retained wrappers. Datatype
conversion and GET's second heap read remain unchanged. Iteration, object-size
queries, and object copy still use their temporary storage wrappers; their
callback lifetimes were not redesigned.

Map close releases storage before releasing its file location or closing the
object header. Keeping wrappers open pins their headers for the map's lifetime.
Free-space state and heap block iterators can also remain active longer. This is
not just the elimination of two allocator calls. Peak memory and large
populations of open maps were not benchmarked.

### Two failures that a simple implementation missed

1. **A retained inner huge-object tree used a closed file context.** The first
   prototype passed the existing optimized map, conversion, policy, and heap
   programs. It then crashed in the new lifetime test at the first huge-value
   case. Debug diagnosis stopped at `H5AC_protect` because `f->shared` was null,
   reached from `H5HF__huge_insert` through `H5B2_insert`. The shared heap's inner
   tracker still referred to a top-level file context that had closed, while a
   map opened through `H5Freopen` survived. This was an assertion abort, not a
   successful Memcheck run or a recorded invalid-read report.
2. **Deferred cleanup needed a metadata tag.** Repairing the inner tracker made
   the optimized lifetime test pass. The ordinary Debug map test then rejected
   deferred free-space metadata creation during map close because no metadata
   tag was set. Running `H5M_native_close` under its map's tag fixed that path.
   The optimized build had not exposed it.

The final candidate refreshes an existing inner tracker's file pointer with
`H5B2_patch_file` before storage use. It calls `H5HF__huge_term` before any map
wrapper releases its file context, then closes the outer tree and heap. This
conservative termination lets other handles reopen the inner tracker on demand.
Close runs under the map's metadata tag. The tracker's callback context stores
encoding widths rather than owning a file pointer.

Failed artifacts are preserved. Each repair recompiles only the changed map
object and relinks the candidate library; completed baseline builds, unchanged
objects, and existing benchmark binaries are retained. The final source
transformation is in `persistent_handles.py::variant_sources`. A fresh `build`
stage generates the repaired candidate directly.

## Correctness and ownership checks

Both optimized and assertion-enabled configurations pass these programs against
both final library variants:

| Program | Groups per run | Main coverage |
| --- | ---: | --- |
| `native_map` | 23 | Tree growth, conversions, collisions, registration and link failures, rejected headers, iteration, copies, object accounting and close modes |
| `native_map_convert` | 18 | Exact bytes, real conversions, callbacks, exceptional values, guards and failure preservation |
| `native_map_policy` | 3 | Forced conversion, equal hard registration policy and absent conversion path |
| `map_get_reuse_check` | 14 | Collisions, guards, aliasing, other-handle updates and valid wrong-length pairs; no heap-read reuse is enabled here |
| `map_handle_check` | 24 | Explicit wrapper counts, visibility, tree growth and shrinkage, separate file contexts and storage lifetime |

The final handle test uses normal metadata tag verification. Private inspection
sets and restores the map's tag. The original probe disabled tag verification;
a code review identified that weakness and the probe was repaired before the
final runs. Second-generation binaries and source hashes are recorded separately
from the first-generation probe. The review also requested an empty huge-object
tracker case, which is included in the final 24 groups.

The lifetime cases verify:

- Three map handles, including one on `H5Freopen`, alternate inserts, replacements,
  reads, and deletion. Other handles check the current count and value bytes.
- Inserting 1,024 records grows the tree. Deleting all but one shrinks it again.
- Values of 1, 64, 4,088, 4,089, and 8,192 bytes cover tiny pairs, managed pairs,
  the exact 4,096-byte managed boundary, the first huge pair at 4,097 bytes, and
  larger huge objects. The eight-byte key is included in each pair size.
- Both file-context close orders are tested, with linked and unlinked maps. The
  survivor reads and updates after the other top-level file context closes.
- Strong close invalidates maps on the closed context while a map on another
  context survives. Anonymous storage and weak-close deferral are checked.
- A read-only map rejects writes without changing the existing value.
- Deleting the last huge pair and closing one map discards the empty tracker.
  A surviving handle inserts again; its value is checked after reopening.
- Private header reference counts show one retained heap/tree wrapper per map
  in the candidate and none in the baseline. Counts drop when handles close.

Both readers verify a candidate-written map. They also read identical
baseline-written fixtures throughout timing. Damaging all 745 managed direct
block checksums in a separate 100,000-entry fixture makes both readers reject
GET with the checksum error. Original fixtures are not modified. Heap inspection
through both variants confirms the unchanged 65,536-byte direct-block maximum,
4,096-byte managed-object limit, and enabled direct-block checksums.

### Memory checks and a separate test defect

The final Debug lifetime program runs under Memcheck against both variants with
zero errors and zero allocations remaining at exit.

An initial Memcheck run of the ordinary map test found an uninitialized filename
in `test/native_map.c::test_modes`, before its first file creation. This is in
unchanged test code, not the persistent-handle library change. The original
failure log is retained; it is not counted as a clean memory check.

For the memory check only, an external copy initializes that filename using
`h5_fixname` before the first create. Both baseline and candidate pass all 23
groups under Memcheck with that same copied test, zero errors, and no allocations
at exit. The exact one-line patch is retained in `native-map-test-filename.diff`.
Production tests were not edited to hide the finding. Ordinary unmodified test
runs also complete, but that does not establish absence of uninitialized data.

All final ordinary and focused run directories have no leftover `.h5` fixtures.
The subsequent full configured regression suite also passed, as recorded below.
Sanitizers were not run.

## Full regression suite follow-up

The repaired candidate passed all **2,640 enabled tests** in a fresh Debug build
with assertions enabled. All 37 configuration-disabled cases are accounted for
separately and are not counted as passes. There were no CTest runtime skips,
failed tests, duplicate results, missing enabled tests, or unexecuted enabled
tests. The three native-map test programs passed within the full suite. The
24-group lifetime probe was then freshly compiled and passed against that same
new library, with no remaining `.h5` fixtures in its run directory.

This build uses a tracked source snapshot from commit `96e9f7ad4c2`. The only
change among its 5,093 regular tracked files is the exact repaired
`src/H5Mnative.c` generated by the experiment. The candidate's digest matches the
one used for the earlier lifetime checks. Production source in the worktree is
not replaced. Production tests, including `test/native_map.c`, are unchanged;
the external filename repair used for Memcheck is not applied in this suite.

Configuration and compilation both completed successfully before CTest ran.
Library resolution checks confirm that `native_map`, `h5dump`, and `h5diff` use
the newly built candidate library. The suite was run without a test-selection
filter, with six parallel test processes. It completed in approximately 281
seconds. The command's tool wait expired, but the original runner continued;
it was not restarted. The completed exit receipt and result files establish
success, not the timeout itself.

Coverage is the configured shared serial C library and tools, including serial,
shell, API, and SWMR test programs. C++, Fortran, Java, the high-level library,
examples, static and parallel builds, plugin-enabled builds, and zlib/SZIP
configurations are not covered. SWMR tests for the rest of HDF5 do not imply
that native maps support SWMR. The existing performance regressions and other
lifetime limits in this report still apply.

Artifacts are under
`build/hdf5/debug/persistent-handles-full-20261206T191346Z/`. This directory
contains the archived snapshot and its source manifest, exact configure and
build commands, build-success receipts, test inventory, CTest log, JUnit
results, focused-probe compilation and run receipts, and verification scripts.
`audit_results.py` reconciles the actual JUnit status and test names against the
enabled inventory, rather than inferring pass counts from inventory alone.
`verified-results.json` records that reconciliation. The review of the suite
procedure requested this additional check; it does not launch or rerun tests.

## Warm conversion workloads

Each process first reads and verifies every entry, then measures three passes of
100,000 random successful GETs. Every measured pass requires a metadata-cache hit
rate of exactly 1.0. Expected values, lookup keys, buffers, and guard bytes are
prepared before timing; results are checked afterward. `both` converts key and
value; `value` keeps the key datatype identical and converts only the value.
The identical-type case is a control without genuine conversion.

Times are microseconds per GET. Each displayed time is the median of six process
results; each process result is the median of its three passes. The paired
change is the median of six candidate/baseline time ratios minus one, not the
ratio of the displayed medians. Negative values mean less time. Ranges are the
minimum and maximum paired changes, not confidence intervals.

| Case | Mode | Entries | Baseline us | Persistent us | Paired change | Paired range | Faster pairs |
| --- | --- | ---: | ---: | ---: | ---: | --- | ---: |
| identical | both | 10,000 | 1.692 | 1.319 | -22.19% | -30.99% to -13.40% | 6/6 |
| identical | both | 100,000 | 2.142 | 1.802 | -17.72% | -19.09% to -13.27% | 6/6 |
| integer_endian | both | 10,000 | 2.524 | 1.787 | -23.23% | -34.65% to -17.47% | 6/6 |
| integer_endian | both | 100,000 | 2.635 | 2.282 | -15.43% | -17.61% to -10.04% | 6/6 |
| integer_width | both | 10,000 | 2.610 | 2.222 | -15.52% | -17.63% to -8.12% | 6/6 |
| integer_width | both | 100,000 | 3.484 | 3.206 | -10.97% | -14.86% to -2.95% | 6/6 |
| float_width | both | 10,000 | 2.751 | 2.390 | -10.37% | -21.34% to -0.32% | 6/6 |
| float_width | both | 100,000 | 3.774 | 3.343 | -13.26% | -20.48% to +3.30% | 5/6 |
| string_padding | both | 10,000 | 2.846 | 2.486 | -11.21% | -14.80% to +3.75% | 5/6 |
| string_padding | both | 100,000 | 3.733 | 3.215 | -12.92% | -23.90% to -6.91% | 6/6 |
| string_width | both | 10,000 | 3.031 | 2.482 | -18.01% | -20.31% to -7.49% | 6/6 |
| string_width | both | 100,000 | 4.056 | 3.517 | -12.62% | -20.70% to +6.77% | 5/6 |
| integer_endian | value | 100,000 | 2.646 | 2.129 | -20.47% | -25.53% to -7.84% | 6/6 |
| integer_width | value | 100,000 | 3.710 | 3.140 | -16.11% | -21.01% to -0.76% | 6/6 |
| float_width | value | 100,000 | 3.393 | 2.943 | -13.15% | -21.65% to -0.05% | 6/6 |
| string_padding | value | 100,000 | 3.681 | 3.441 | -10.15% | -22.19% to -2.36% | 6/6 |
| string_width | value | 100,000 | 3.645 | 3.272 | -7.88% | -20.56% to +1.17% | 5/6 |

All paired medians favor the candidate. Several ranges cross zero; no statistical
significance or universal speedup is claimed. These are measurements on one
shared host. They must not be compared directly with earlier experiments'
absolute times to rank the optimizations; each experiment has its own baseline.
Wall time and process CPU time are retained in `timings.json`.

## Byte workload, EXISTS, and constrained caches

This workload uses eight-byte keys and 64-byte fixed-string values except where
noted. Each process opens the file and map and measures four passes of 20,000
random operations. Later results are the median of passes two through four. The
4,096-byte-value case uses 1,000 entries and 5,000 GETs per pass; its 4,104-byte
pairs are huge objects. Opening time is recorded separately, outside lookup.

GET checks its saved output buffers after each measured pass, without extra
lookups. EXISTS instead checks each timed call's status, overwrites one Boolean,
then makes another untimed pass over all 20,000 keys and checks the new Boolean
results. Those validation calls warm the cache before the next measured pass.
EXISTS cache statistics are collected after both loops and include both timed
and untimed calls. Thus later EXISTS timings describe this interleaved workload,
not four consecutive measured passes without intervening calls. Individual timed
Boolean outputs are not retained for verification. The first measured pass
still precedes the validation calls. No measurement loop was changed or rerun
when this limitation was identified.

Cache values are MiB. `default` retains automatic resizing. Times and paired
changes have the same definitions as in the warm table.

| Entries | Value bytes | Cache | Operation | First baseline us | First persistent us | First change | Later baseline us | Later persistent us | Later change | Later faster pairs |
| ---: | ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 64 | 64 | GET | 2.578 | 2.151 | -19.49% | 2.103 | 2.031 | -13.97% | 4/6 |
| 100,000 | 64 | 64 | GET | 5.069 | 4.515 | -11.57% | 3.593 | 3.129 | -14.25% | 6/6 |
| 100,000 | 64 | default | GET | 21.938 | 27.128 | +24.79% | 5.678 | 5.351 | -4.45% | 5/6 |
| 100,000 | 64 | 1 | GET | 36.088 | 34.783 | -2.40% | 35.617 | 34.208 | -2.06% | 4/6 |
| 100,000 | 64 | 64 | EXISTS | 4.317 | 3.726 | -14.53% | 2.763 | 2.339 | -15.35% | 6/6 |
| 100,000 | 64 | default | EXISTS | 21.453 | 25.524 | +16.23% | 4.676 | 4.210 | -9.41% | 5/6 |
| 100,000 | 64 | 1 | EXISTS | 35.058 | 34.991 | -2.47% | 35.206 | 34.881 | +1.26% | 2/6 |
| 1,000 | 4,096 | 64 | GET | 8.858 | 9.180 | +4.65% | 7.264 | 6.359 | -13.53% | 5/6 |

Important qualifications:

- Fully cached 100,000-entry GET later-pass changes range from -20.36% to -9.15%.
  EXISTS changes range from -28.27% to -6.86%. Both improve in all six pairs.
- Default-cache GET first-pass changes range from +15.30% to +32.39%. EXISTS
  changes range from +5.24% to +27.00%. Neither is an outlier from a single pair.
- Default-cache later-pass ranges cross zero: -12.39% to +4.70% for GET and
  -27.88% to +4.92% for EXISTS. Both end with an 8 MiB cache maximum.
- With a fixed 1 MiB cache, later GET changes range from -18.50% to +10.63%, and
  EXISTS from -10.82% to +12.25%. There is no robust constrained-cache win here.
- The 10,000-entry byte workload's later range is -19.54% to +13.23%; its paired
  median should not be interpreted as a precise 14% improvement.
- The huge-value case's later range is -28.09% to +5.04%. Full metadata-cache hits
  do not mean that huge-object payloads reside in that cache. The operating
  system can cache their file reads.
- Opening medians range from about 622 to 879 microseconds across these cases.
  They are not included in lookup times. No consistent open-time improvement is
  claimed, and this is not an end-to-end benchmark for short-lived maps.
- A fresh-open first pass is not cold-storage timing. The operating system file
  cache was not cleared. Later default-cache and fixed 1 MiB passes are not
  necessarily fully warm.

At 100,000 entries with 64 MiB configured, both readers report 9,490,911 resident
metadata bytes after the byte workload. Equal resident metadata in that case is
not a measurement of total process memory or the cost of many open maps.

## Instruction profiles confirm the work removed

Callgrind collects one warmed `measured_batch` of 2,000 GETs at 10,000 entries.
Warmup, opening, closing, expected-value generation, and verification are outside
collection. An inclusive annotation attributes the collected total to that batch.
These are instructions, not processor cycle measurements or native timings.

| Case | Baseline instructions/GET | Persistent instructions/GET | Change |
| --- | ---: | ---: | ---: |
| Identical 32-bit integer types | 6,388.16 | 5,020.12 | -21.42% |
| Integer width conversion | 10,424.25 | 9,210.27 | -11.65% |
| String padding conversion | 10,352.91 | 9,138.91 | -11.73% |

Every baseline batch calls `H5HF_open`, `H5B2_open_checked`, `H5HF_close`, and
`H5B2_close` 2,000 times each. The candidate batch calls all four zero times.
Both variants still call `H5Mget`, `H5HF_op`, `H5HF_get_obj_len`, and `H5HF_read`
2,000 times each. Both real-conversion workloads call `H5T_convert` 4,000 times
per batch in each variant; the identical-type case calls it zero times. The
candidate's savings do not come from skipped conversion, length validation, or
heap-read reuse. The initial map open and final close still perform storage
setup and cleanup outside the collection.

## Adaptive cache diagnostic

A separate diagnostic checks all results for the same 20,000 GET sequence on the
same 100,000-entry byte fixture, sampling cache size every 100 lookups. It enables
the cache resize report. These queries are not part of any reported hardware
timing result.

| Event | Baseline first observed lookup | Persistent first observed lookup |
| --- | ---: | ---: |
| Initial maximum is 2 MiB | 0 | 0 |
| Maximum reaches 4 MiB | 7,100 | 9,900 |
| Maximum reaches 8 MiB | 14,200 | 19,900 |

The indices have 100-lookup sampling resolution. At lookup 20,000 the baseline
holds 8,386,608 metadata bytes in 916 entries; the candidate holds 5,961,776 bytes
in 530 entries. Both have an 8 MiB maximum, but the candidate has only just
reached it and has had less time to fill the larger cache.

HDF5's resize epochs count metadata cache accesses, not map calls. Removing
header open/protect operations takes more map lookups to reach the next epoch.
This trace confirms delayed growth and is consistent with the first-pass
regression. It does not prove that delayed growth accounts for every part of the
regression. No cache resize-policy remedy was tested.

Removing accesses also changes the hit-rate denominator. For example, fixed
1 MiB later GET hit rates are about 0.7325 for baseline and 0.6302 for persistent,
but that alone is not a count of physical reads. Header pinning and replacement
ordering can also matter; their individual effects were not isolated.

## Method, audit, and limitations

Both libraries in each pair reuse the same 374 unchanged link objects. The
optimized build uses GCC 15.2.0 with `-O2 -g -DNDEBUG`. The other library build
keeps assertions enabled. Helper compile settings match each build's `NDEBUG`
setting, including private structure layout. Exact commands, platform, sources,
libraries, binaries, and generated headers have recorded hashes.

Six paired trials alternate library order. Native timing processes are pinned
to CPU 0, the first allowed CPU. Builds, tests, Memcheck, timing, and profiling
are sequenced so none launched by this experiment overlaps native timing. This
does not establish that the shared host was otherwise idle.

Final validation checks the source transformations against the actual copied
sources, all library and helper hashes, all 15 fixture digests, final probe
source/binary receipts, and all four final Memcheck logs. It recomputes all 25
timing cases from individual process logs. The three instruction profiles have
nonzero totals and checked function-call counts. Completed native measurements
were retained rather than rerun after a reporting interruption.

A final independent read-only review found no concrete lifetime or correctness
blocker in the repaired implementation. It identified the extra EXISTS validation
pass described above; this report and the retained methodology notes were
corrected. The reviewer inspected source and saved logs but did not execute
tests. Its findings are retained in `review-final.md`.

An earlier tool timeout during the first Debug build was not treated as proof
of build failure or success. The completed compilation logs, sealed manifest,
and hashes were checked before the artifacts were used. Failed prototype and
memory-check logs remain alongside the later repairs and final results.

This is a serial native-map experiment, not a concurrency or single writer,
multiple reader test. The full-suite follow-up covers the configured shared
serial C build described above, not every optional HDF5 configuration.
Sanitizers, arbitrary allocation and I/O-failure injection, many simultaneous
maps, other hosts, and combinations with other optimizations were not tested.
Existing tests cover registration and link failure cleanup and rejected storage
headers, not all new close failures. Peak memory, open/close throughput, and
long-lived write-heavy workloads were not benchmarked.

The repaired implementation passes the tested lifetime sequences. This is not a
general guarantee for every file-context or reentrant callback sequence.
Wrong-length probes use bounded valid objects, not arbitrary corrupted IDs.
Checksums remain enabled, but huge-object payloads do not gain checksum
protection from this change.

## Files and reproduction

The repository additions are `persistent_handles.py`, `map_handle_check.c`, and
this report in `docs/native-map-bench/`. No production code is replaced.

All build output, data, and logs are outside the checkout. The initial and
intermediate artifacts are under:

- `build/hdf5/release/persistent-handles-20261206T181716Z/`
- `build/hdf5/debug/persistent-handles-20261206T181716Z/`

The final results in each directory are under `validated/`. That name identifies
the repaired artifact set, not full HDF5 certification. Initial and `repaired/`
copies preserve both prototype failures. Final receipts include
`checks-passed.json`, `focused-v2-passed.json`, `memcheck-final-passed.json` in the
Debug directory, and `integrity-passed.json` in the optimized directory.
`timings.json` contains all 25 cases. `profiles.json` contains the three sampled
profiles. `cache-trace.json` and `cache_trace_run.py` retain the diagnostic and
its commands. Failed `worker-exit.json` and `focused-exit.json` are superseded for
the repaired steps by the successful `resume-exit.json`; their old logs are not
deleted or mislabeled as passing.

For a fresh optimized run, use a new external output directory. The configured
build and retained fixtures named here must exist. Run stages sequentially,
without another build, test, or profiler beside native timings.

```sh
SCRIPT=worktrees/hdf5/default-map/docs/native-map-bench/persistent_handles.py
OUT=build/hdf5/release/persistent-handles-<new-timestamp>
python3 "$SCRIPT" build --base-build build/hdf5/profile/rwdi --output "$OUT"
python3 "$SCRIPT" check --output "$OUT"
python3 "$SCRIPT" data --output "$OUT" \
  --previous build/hdf5/release/get-reuse-20261206T153444Z
python3 "$SCRIPT" timings --output "$OUT" --trials 6 --lookups 100000
python3 "$SCRIPT" profile --output "$OUT"
```

For Debug checks, use another new external directory and
`--base-build build/hdf5/debug/convert-land-20261206T130610Z`, then run `check`.
A fresh build compiles the current 24-group probe directly. Historical logs use
`map_handle_check_v2` to distinguish the strengthened probe from the original.
The driver refuses existing build artifacts; its `repair` stage exists to keep
completed work when only the candidate object and link need correction.

Extra integrity commands are retained in `validated/extra_checks.py`. Exact
Memcheck commands and the external ordinary-test filename repair are retained
in `validated/run_focused.py` and `validated/run_resume.py`. These helper scripts
use the historical artifact paths and are not commands to rerun into populated
directories. The cache diagnostic also uses retained inputs; its copied C source
is stored in the final optimized directory. The main experiment requires the
configured Ninja shared-library build, Linux tools, and Valgrind headers for the
conversion harness.
