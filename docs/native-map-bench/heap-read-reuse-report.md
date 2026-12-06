# Reusing the successful key comparison in native map GET

## Outcome

The isolated prototype removes the second heap read from `H5Mget` and passes
all targeted correctness checks. It reduces collected instructions by 2.82% for
an identical-type tiny pair and by 7.94% to 8.29% for two managed-pair conversion
cases. Hardware timing is mixed. Warm managed-value lookups generally improve
by a few percent, and the tested huge-value case improves by about 24%. However,
the first pass with the default adaptive metadata cache becomes 11.81% slower.
A separate diagnostic shows later automatic cache growth in the prototype.

**Recommendation: retain the experiment, but do not land it unchanged as an
unconditional lookup improvement.** The reduction in work is real, but so is a
cache-policy interaction in a normal configuration. The production library is
unchanged. No commit or push was made for this experiment.

## What was tested

The baseline is commit `a356478eae40c18dab5750671c3deca366ce5ed3` on `default-map`.
It already includes the refinement that resolves the datatype conversion path
once per conversion. Both variants use that same conversion implementation.

The prototype modifies only external copies of three source files:

- `H5Mnativeprivate.h` adds an optional value destination to lookup user data.
- `H5Mnative.c` sets that destination to the value part of the existing operation
  buffer for GET only. GET no longer calls `H5M__pair_read` after the search.
- `H5Mbtree.c` copies the value only after checking the object length and key
  bounds, and after comparing the complete key for equality.

This destination is not the caller's output. The conversion runs after
`H5B2_find` returns, outside protected tree nodes and heap blocks. The callback
retains no pointer to heap storage. Unequal keys, including hash collisions, do
not populate the destination. PUT, EXISTS, DELETE, and storage copy use a null
destination. Checksums, datatype policy, record encoding, and file layout stay
unchanged.

`H5B2_find` can compare several records, including cached extrema. Its search
paths stop on the first full match; no later comparison overwrites the value
after equality. Focused tests exercise both colliding extrema. Existing map
tests cover larger trees, copies, and other handle operations.

Each library pair recompiles `H5Mnative.c` and `H5Mbtree.c` with its adjacent
private header, then reuses the same 374 remaining link objects. The optimized
build uses `-O2 -g -DNDEBUG`. The second pair uses an assertion-enabled Debug
build. Standalone checks match the corresponding assertion setting and private
header. Changed library compilation units produce no warnings.

Both readers inspect every benchmark fixture after reopening it. The maximum
direct block remains 65,536 bytes, the managed object limit remains 4,096 bytes,
and direct-block checksums remain enabled. This does not combine the GET change
with the earlier smaller-block experiment.

## Warm conversion workloads

Times are microseconds per successful GET. Each process first reads and verifies
every entry, then measures three passes of 100,000 random GETs. Each table time
is the median of six process results; each process result is the median of its
three passes. Every measured pass has an exact metadata-cache hit rate of 1.0.

The paired change is the median of six prototype/baseline time ratios minus one.
It is not the ratio of the displayed medians. Negative values mean less time.
The range is the minimum and maximum paired change, not a confidence interval.

`both` converts the key and value. `value` keeps the key datatype identical and
converts only the value. `identical` is a control with no genuine conversion.

| Case | Mode | Entries | Baseline us | Reuse us | Paired change | Faster pairs | Paired range |
| --- | --- | ---: | ---: | ---: | ---: | ---: | --- |
| identical | both | 10,000 | 1.969 | 1.906 | -3.60% | 5/6 | -11.43% to +0.51% |
| identical | both | 100,000 | 2.589 | 2.548 | +0.75% | 3/6 | -7.62% to +8.09% |
| integer_endian | both | 10,000 | 2.283 | 2.200 | -4.60% | 5/6 | -9.52% to +0.06% |
| integer_endian | both | 100,000 | 2.924 | 2.983 | +1.48% | 3/6 | -2.58% to +7.90% |
| integer_width | both | 10,000 | 2.796 | 2.617 | -6.46% | 4/6 | -20.01% to +4.81% |
| integer_width | both | 100,000 | 3.318 | 3.198 | -3.58% | 5/6 | -8.05% to +1.14% |
| float_width | both | 10,000 | 2.533 | 2.368 | -3.72% | 4/6 | -18.23% to +3.99% |
| float_width | both | 100,000 | 3.568 | 3.259 | -10.79% | 5/6 | -19.59% to +2.23% |
| string_padding | both | 10,000 | 2.581 | 2.442 | -5.67% | 6/6 | -11.03% to -3.85% |
| string_padding | both | 100,000 | 3.585 | 3.244 | -6.61% | 5/6 | -21.78% to +1.83% |
| string_width | both | 10,000 | 2.598 | 2.404 | -6.12% | 5/6 | -14.67% to +9.13% |
| string_width | both | 100,000 | 3.727 | 3.476 | -9.81% | 4/6 | -15.09% to +2.21% |
| integer_endian | value | 100,000 | 2.710 | 2.801 | +0.72% | 3/6 | -6.61% to +8.36% |
| integer_width | value | 100,000 | 3.089 | 3.160 | -0.01% | 3/6 | -8.33% to +5.26% |
| float_width | value | 100,000 | 3.287 | 2.983 | -4.21% | 4/6 | -12.69% to +3.59% |
| string_padding | value | 100,000 | 3.078 | 2.990 | -1.28% | 3/6 | -10.41% to +6.00% |
| string_width | value | 100,000 | 3.263 | 3.123 | -3.95% | 5/6 | -13.23% to +9.48% |

Most paired medians favor reuse, but most ranges cross zero. The value-only
integer cases show no useful improvement. The measurements do not establish a
universal speedup or statistical significance. Wall and process CPU time are
both retained in `timings.json`.

## Original byte workload and constrained caches

This workload has eight-byte keys and 64-byte fixed-string values unless noted.
Each process reopens the file and map and measures four passes of 20,000 random
operations. The later result is the median of passes two through four. The
4,096-byte-value case uses 1,000 entries and 5,000 GETs per pass. Its 4,104-byte
pairs are huge heap objects, not managed objects.

Cache sizes are MiB. `default` keeps the library's adaptive cache. Times and
paired changes have the same definitions as above.

| Entries | Value bytes | Cache | Operation | First baseline us | First reuse us | First change | Later baseline us | Later reuse us | Later change | Later faster pairs |
| ---: | ---: | --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 10,000 | 64 | 64 | GET | 2.498 | 2.261 | -17.74% | 2.332 | 2.149 | -9.52% | 6/6 |
| 100,000 | 64 | 64 | GET | 4.492 | 4.263 | -8.00% | 3.017 | 2.784 | -3.66% | 4/6 |
| 100,000 | 64 | default | GET | 19.018 | 21.599 | +11.81% | 5.158 | 4.646 | -9.18% | 5/6 |
| 100,000 | 64 | 1 | GET | 32.093 | 33.978 | +5.00% | 32.070 | 33.044 | +1.81% | 1/6 |
| 100,000 | 64 | 64 | EXISTS | 4.537 | 5.309 | +13.22% | 2.915 | 3.084 | +4.87% | 2/6 |
| 1,000 | 4,096 | 64 | GET | 11.407 | 8.743 | -23.41% | 7.931 | 5.986 | -24.08% | 6/6 |

Important qualifications:

- The default-cache first pass is slower in all six pairs. Its paired range is
  +9.26% to +24.79%. This must not be hidden by the faster later passes.
- With a fixed 1 MiB cache, later passes are slower in five of six pairs. Their
  paired range is -0.75% to +8.77%. This experiment does not isolate that cause.
- The 4,096-byte-value later-pass gain appears in all six pairs, with a range of
  -31.09% to -17.85%. Full metadata-cache hits do not mean that huge-object value
  bytes are in that cache. The operating system can cache their file reads.
- EXISTS is a control: it had no second value read to remove. Its later paired
  range is -65.88% to +43.23%, so these short timing samples show substantial
  noise. The control does not support a precise EXISTS regression claim.
- Fixed 64 MiB later GET passes have full metadata-cache hits. Default-cache and
  fixed 1 MiB later passes do not necessarily have full hits.
- A first pass after opening is not a cold-storage test. The operating system
  file cache was not cleared.

## Confirmed mechanism from instruction profiles

Callgrind collects one warmed `measured_batch` of 2,000 GETs at 10,000 entries.
Warmup, open/close, expected-value generation and verification are outside the
collection. Inclusive annotation attributes the collected total to that batch.
These are instruction counts, not processor cycle or wall-time measurements.

| Case | Pair class | Baseline instructions/GET | Reuse instructions/GET | Change |
| --- | --- | ---: | ---: | ---: |
| Identical 32-bit integer types | Tiny, 8 bytes | 6,388.17 | 6,208.17 | -2.82% |
| Integer width conversion | Managed, 16 bytes | 10,424.27 | 9,596.16 | -7.94% |
| String padding conversion | Managed, 64 bytes | 10,352.91 | 9,494.84 | -8.29% |

In every profile, both variants call `H5Mget` and `H5HF_op` exactly 2,000 times.
The baseline calls `H5M__pair_read`, `H5HF_get_obj_len`, and `H5HF_read` 2,000
times each. The prototype calls all three zero times. Both genuine conversion
cases still call `H5T_convert` exactly 4,000 times in each variant; the identical
case calls it zero times. The reduction is not a skipped datatype conversion.

The old estimate that a second read accounted for about 10% of instructions was
not reused as a result. These profiles use the current refined baseline.

## Adaptive cache diagnostic

A separate diagnostic repeats the same first 20,000 byte-workload GETs, checks
every returned value, and samples the metadata-cache size every 100 lookups.
It uses the same library binaries and fixture as the timing run. It enables the
cache's resize report function. Its queries and reporting make it unsuitable
for hardware timing; no diagnostic execution time is reported as a benchmark.

| Event | Baseline first observed lookup | Reuse first observed lookup |
| --- | ---: | ---: |
| Initial 2 MiB maximum | 0 | 0 |
| Maximum reaches 4 MiB | 7,100 | 8,300 |
| Maximum reaches 8 MiB | 14,200 | 16,600 |

These indices have 100-lookup sampling resolution. At lookup 20,000, both have
an 8 MiB maximum, 8,386,608 bytes of resident metadata, and 916 entries. The
prototype demonstrably reaches the larger cache later.

The source explains why removing work can change this policy:

- `H5C__UPDATE_CACHE_HIT_RATE_STATS` increments `cache_accesses` for each protect.
- `H5C_protect` triggers `H5C__auto_adjust_cache_size` after the configured number
  of cache accesses, not after a number of map operations.
- `H5C__DEF_AR_EPOCH_LENGTH` is 50,000 accesses in this source.
- The removed managed-object read traverses the direct-block protect path again.
  Reuse therefore takes more map lookups to reach a resize epoch.
- `H5C__UPDATE_RP_FOR_UNPROTECT` puts an unpinned entry at the head of the least
  recently used list. Removing a later protect/unprotect can also change cache
  ordering relative to tree-node accesses.

The delayed growth is runtime evidence and is consistent with the default-cache
first-pass regression. This is not a controlled proof that it accounts for the
entire slowdown. No resize-policy change was tested as a remedy, and no least
recently used trace was collected to explain the fixed 1 MiB result. In addition,
removing accesses changes the hit-rate denominator; differences in hit-rate
percentages alone are not differences in the number of physical reads.

## Correctness validation

Both baseline and prototype pass all four programs in both optimized and
assertion-enabled builds:

| Program | Groups per run | Main coverage |
| --- | ---: | --- |
| `native_map` | 23 | Tree growth, copies, conversions, handle lifetime, replacement, deletion, collisions, iteration and rejected storage headers |
| `native_map_convert` | 18 | Exact bytes, real conversions, callbacks, exceptional values, input/output guards and failure preservation |
| `native_map_policy` | 3 | Forced conversion, equal hard registration policy, absent conversion path |
| `map_get_reuse_check` | 14 | Eight collision/size cases and six valid wrong-length heap objects |

Every focused collision case uses two distinct eight-byte keys with the same
lookup3 hash at seed zero. Each verifies distinct value bytes, repeated
alternating reads, key preservation, unaligned output guards, updates through
another handle, deletion of one collider, unchanged output on a missing-key
error, count preservation, and read-only reopen. Key/output aliasing is checked
where the value is at least eight bytes. Private queries verify the actual heap
ID class, rather than inferring it only from the requested size:

| Value bytes | Pair bytes | Observed heap class |
| ---: | ---: | --- |
| 1 | 9 | Tiny |
| 7 | 15 | Tiny |
| 8 | 16 | Managed |
| 64 | 72 | Managed |
| 4,088 | 4,096 | Managed |
| 4,089 | 4,097 | Huge |
| 8,192 | 8,200 | Huge |
| 1,048,568 | 1,048,576 | Huge |

The six malformed cases replace a one-record map's heap ID with a valid heap
object containing the same key but one byte fewer or more than the expected
pair. Expected pair sizes are 9, 72 and 8,200 bytes. Both implementations reject
GET before modifying the caller's output. The probe restores the original
record, removes the temporary heap object, and verifies the original value. It
does not forge invalid heap IDs or rewrite raw format offsets.

Additional retained checks:

- The assertion-enabled prototype completes all focused checks under Memcheck
  with zero errors and zero allocations left at exit.
- Both libraries read and verify a prototype-written map. Both also read the
  same baseline-written benchmark files throughout timing.
- Deliberately damaging all 745 managed direct-block checksum fields in a copied
  100,000-entry byte fixture makes both libraries reject GET with the checksum
  error. The original fixture is unchanged.
- Ordinary test runs leave no `.h5` fixtures in their working directories.
- An earlier read-only review found no correctness blocker in the copied source
  changes. It distinguished code inspection from the parent's runtime results.

The first standalone probe compilation exposed a missing public declaration for
`H5Pset_fapl_sec2`. Including `hdf5.h` fixed that step. Successful library builds
were retained and only the failed probe compile was retried. Failure logs and
successful second-attempt logs remain outside the repository. There was no
runtime correctness failure.

## Measurement limits and provenance

This is one Linux x86-64 host with GCC 15.2.0 and glibc 2.43. Native timing child
processes are pinned to CPU 0, the first allowed CPU. Six paired trials alternate
library order. No build, test, or profiler launched by this experiment runs
beside the native timing worker. This does not establish that the entire shared
host was idle. No confidence interval or statistical significance is claimed.

The conversion harness prepares lookup keys, expected bytes, buffers, and guards
before timing. It verifies every stored entry before measurement, and verifies
every measured result and guard after its pass. Fixture generation also checks
independent byte expectations against `H5Tconvert`. Input hashes match before
and after timing. The byte harness likewise prepares keys before each measured
loop and checks returned values afterward.

The final driver refuses pre-existing build artifacts and requires a new output
directory. This avoids treating a stale binary as a successful build. The sealed
manifest retains the driver digest from the initial build. Subsequent driver
changes tighten build admission and repair only the profiler environment and
checks; they do not rebuild the measured libraries or alter timing loops.
Each completed profile records its actual driver and fixture digests.

Profiling initially failed before startup because the inherited temporary
directory had expired. The failed log is preserved under
`profile_identical-failed-20261206T160505Z/`. The repaired profiler gives child
processes a persistent temporary directory under the external output folder.
The profiling stage alone was rerun successfully; the completed builds, checks,
fixtures, and all native timings were retained. The old `experiment-exit.json`
records the original failure, not the later profiler outcome. `profiles.json`
and the three profile completion records contain the successful results.

The full HDF5 suite, sanitizers, allocation-failure injection, concurrent access,
other hosts, and combinations with the smaller direct-block cap were not tested
for this prototype. Native maps remain serial and do not support single writer,
multiple reader access. Wrong-length probes are bounded valid-object cases, not
a general heap corruption audit. They do not change or certify existing huge
object allocation before a callback or the treatment of forged tiny IDs.

## Files and reproduction

The repository additions are this report, `heap_read_reuse.py`, and
`map_get_reuse_check.c` in `docs/native-map-bench/`. Production source and
permanent tests are unchanged.

Optimized artifacts and raw measurements are in
`build/hdf5/release/get-reuse-20261206T153444Z/`. Assertion-enabled artifacts and
Memcheck output are in `build/hdf5/debug/get-reuse-20261206T153444Z/`. Both retain
copied sources, exact diffs, compiler/link commands, hashes, and test logs. The
optimized directory also contains `timings.json`, `profiles.json`,
`cache-trace.json`, the diagnostic C source and runner, integrity checks, and
review notes. Raw measurement files are not added to the repository.

Conversion fixtures come from
`build/hdf5/release/convert-single-path-20261206T142353Z/`. They are linked into
the experiment only after their recorded digests match, and are opened read-only
for measurement. Both variants read the same bytes.

Use a new external directory to reproduce the main experiment. These commands
assume the configured builds and retained conversion fixtures already exist.
Run timing stages sequentially, without another build, test or profiler beside
them. Do not reuse a completed output directory for a new measurement set.

```sh
SCRIPT=worktrees/hdf5/default-map/docs/native-map-bench/heap_read_reuse.py
OUT=build/hdf5/release/get-reuse-<new-timestamp>
python3 "$SCRIPT" build --base-build build/hdf5/profile/rwdi --output "$OUT"
python3 "$SCRIPT" check --output "$OUT"
python3 "$SCRIPT" data --output "$OUT" \
  --previous build/hdf5/release/convert-single-path-20261206T142353Z
python3 "$SCRIPT" timings --output "$OUT" --trials 6 --lookups 100000
python3 "$SCRIPT" profile --output "$OUT"
```

For assertion-enabled checks, build into another new external directory using
`--base-build build/hdf5/debug/convert-land-20261206T130610Z`, then run `check`.
Run Memcheck and extra integrity checks separately from timing. Exact commands
for this run are retained in the optimized directory's `extra_checks.py`.
The cache diagnostic runner is `cache_trace_run.py` in the same directory. It is
specific to these retained paths and refuses existing output artifacts.
