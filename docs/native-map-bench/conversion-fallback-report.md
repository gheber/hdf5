# Native map genuine-conversion measurements

**The landed no-op optimization has a measurable cost when conversion is real.** At
100,000 entries, median paired warm lookup time increased by 4.7% to 14.0% when both
the key and value require conversion. All five workloads increased their instruction
count, by 12.8% to 22.5% at 10,000 entries. The cause is duplicated conversion-table
search, not changed heap geometry or checksums.

The same-type control still improves by about 10% to 12% in median paired native time.
These results qualify the benefit in [the original experiment](conversion-fastpath-report.md):
it is a trade-off, not an unconditional lookup improvement. Only benchmarks, this report,
and a link in the earlier report were added or changed. No production library source or
test source was changed for this measurement.

**Recommendation:** test a refinement that resolves the conversion path once, then uses
that same path for either a no-op copy or real conversion. Preserve the datatype layer's
forced-conversion and registration policy. That refinement is not implemented or measured
in this experiment; do not replace the current policy with identifier equality. The
follow-up [single-path experiment](conversion-single-path-report.md) now tests it in an
isolated library copy, including the policy checks and the identical-type trade-off.

## Workloads

The harness is `map_convert_bench.c`. Each map uses one stored datatype for both keys and
values. For the `both` mode, memory keys use the different memory datatype, and values
are returned in that memory datatype. Thus the key is converted from memory to storage,
and the value is converted from storage to memory. Both calls in `H5M__convert` must take
the fallback, so an equal-key optimization cannot conceal its cost.

| Case | Stored key and value type | Memory key and returned value type |
|---|---|---|
| Integer byte order | Signed 32-bit big endian | Signed 32-bit little endian |
| Integer width | Signed 64-bit little endian | Signed 32-bit little endian |
| Float width | IEEE binary64 little endian | IEEE binary32 little endian |
| String padding | 32-byte ASCII, null padded | 32-byte ASCII, space padded |
| String width | 32-byte ASCII, null padded | 64-byte ASCII, null padded |
| Identical control | Signed 32-bit little endian | Signed 32-bit little endian |

A separate `value` mode passes keys in their stored datatype, while still converting values.
It measures the combined effect of one successful no-op optimization and one real fallback.
This mode was timed at 100,000 entries only. The identical control needs only one mode.

Keys are unique and generated from their entry index. The lookup sequence is deterministic
and random over the map. Integer values have both signs and remain in range. Floating values
are exactly representable multiples of one eighth, and floating keys are exact small integers.
For floats, the harness explicitly requires the host's float and double layouts to match the
chosen IEEE little-endian types; it refuses the case on an incompatible host. Strings have a
nonempty indexed prefix and explicit zero or space padding.

Integer and string expectations are constructed directly as bytes. Float expectations are
constructed independently using the checked native layouts and exact values. During file
creation, all expected key and value conversion representations are also compared with public
`H5Tconvert`. File creation is not a timed insertion experiment.

## Controls and validation

- The driver is `conversion_fallback.py`. It copies the frozen baseline and fast libraries
  from `build/hdf5/release/convert-fastpath-20261206T021512Z/`. Both library hashes and copied
  source hashes must match the original manifest. Their source texts must exactly match
  the old and landed variants reconstructed from the current `src/H5Mnative.c`. The hash
  of `src/H5T.c` is also unchanged. This is the same isolated library comparison as the
  earlier experiment, not a comparison between different HDF5 versions.
- The original manifest and build commands are retained with the new experiment. Both
  libraries use GCC 15.2.0 with `-O2 -g -DNDEBUG` and otherwise identical linked objects.
  The new harness builds with `-Wall -Wextra -Wconversion -Werror`. The loader is checked
  with `ldd` for each variant. A successful build precedes every test using that harness.
- There is one common, read-only baseline file for each datatype and entry count. The
  driver checks its hash before and after timing. All twelve file hashes remained unchanged.
  Source, library, benchmark binary, generated-header, and driver hashes are retained.
- Every process opens a file and map, verifies the stored datatypes and entry count, then
  reads and checks every entry before timing. The metadata cache is fixed at 64 MiB.
  All measured passes assert a metadata hit rate of exactly 1.0, not just a rounded display.
- Keys, expected values, and result buffers are prepared outside timing. Each measured
  pass contains 100,000 `H5Mget` calls. Every returned value and its guard bytes are checked
  after that pass, and input keys must remain unchanged. A missing-key check runs outside
  timing. Opening, the full warm scan, and verification do not contribute to lookup time.
- Each case has nine adjacent baseline/fast pairs. The order reverses on alternate pairs.
  Each process runs three fully warm passes and is pinned to logical processor 0, the first
  permitted processor. Native cases run sequentially, without builds or profilers from this
  experiment beside them. Processor pinning does not reserve the processor or isolate the
  shared host. Process CPU time is recorded alongside wall time.
- The current permanent `native_map_convert` program passes all eighteen check groups
  against each frozen library. Another 48 smoke processes cover both modes, both sizes,
  both libraries, and every datatype. This task did not rerun the full HDF5 test suite.
- Heap inspection with both libraries confirms that all twelve files retain enabled
  checksum settings, a 64 KiB direct-block cap, and the 4,096-byte managed-object threshold.
  The identical and byte-order cases have 8-byte key/value pairs stored as tiny heap
  objects, with no managed objects. The other cases have one managed object per entry.
  Compare baseline and fast within a row, not absolute times between different datatypes.

There are seventeen native timing cases, 306 processes, and **91,800,000 checked timed
lookups**. All pass. Warm scans and smoke checks are additional, untimed operations.

## Native timing results

For each process, its statistic is the median of its three measured passes. Each displayed
time is the median of those nine process statistics. The paired percentage is the median
of the nine fast/baseline ratios minus one. It is not the ratio of the two displayed
medians. Positive means slower with the landed optimization. Ranges below are the observed
minimum and maximum paired changes, not confidence intervals.

### Both key and value require conversion

| Case | Entries | Baseline microseconds | Landed microseconds | Median paired change | Slower pairs |
|---|---:|---:|---:|---:|---:|
| Integer byte order | 10,000 | 2.125 | 2.413 | +11.3% | 9/9 |
| Integer byte order | 100,000 | 2.672 | 3.024 | +9.8% | 9/9 |
| Integer width | 10,000 | 2.616 | 2.933 | +13.8% | 8/9 |
| Integer width | 100,000 | 3.262 | 3.476 | +6.6% | 9/9 |
| Float width | 10,000 | 2.488 | 2.824 | +14.4% | 9/9 |
| Float width | 100,000 | 3.594 | 4.161 | +14.0% | 8/9 |
| String padding | 10,000 | 2.833 | 2.918 | +4.4% | 8/9 |
| String padding | 100,000 | 3.355 | 3.605 | +4.7% | 8/9 |
| String width | 10,000 | 2.654 | 2.851 | +9.1% | 8/9 |
| String width | 100,000 | 3.497 | 3.803 | +9.9% | 9/9 |

At 100,000 entries, the paired-change ranges are +3.7% to +26.4% for byte order,
+3.2% to +9.3% for integer width, -11.0% to +43.0% for float width, -0.2% to +20.4%
for string padding, and +5.8% to +25.8% for string width. There is host noise, but the
positive direction is also present in instruction counts and the ten overall paired medians.
Process CPU-time paired medians closely match the wall-time results; their largest difference
in this table is less than 0.1 percentage point. This does not eliminate frequency or shared
host effects, and these percentages are not predictions for another machine.

### Only the value requires conversion

All of these cases have 100,000 entries and an equal stored key datatype.

| Case | Baseline microseconds | Landed microseconds | Median paired change | Paired-change range | Slower pairs |
|---|---:|---:|---:|---:|---:|
| Integer byte order | 2.630 | 2.539 | -0.3% | -10.8% to +4.5% | 2/9 |
| Integer width | 3.143 | 3.414 | +5.3% | -4.9% to +18.1% | 7/9 |
| Float width | 3.127 | 3.136 | +1.9% | -9.9% to +12.8% | 5/9 |
| String padding | 3.266 | 3.461 | +2.8% | -4.5% to +17.5% | 6/9 |
| String width | 3.433 | 3.416 | +2.6% | -6.3% to +9.4% | 6/9 |

The saved key work largely offsets the fallback overhead here. These small native changes
have overlapping paired ranges and must not be sold as precise speedups or regressions.
In particular, the string-width ratio of the two overall medians is slightly favorable while
its median paired change is unfavorable; the aggregation methods answer different questions.
Instruction counts below still show additional work in every mixed case.

### Identical-type control

| Entries | Baseline microseconds | Landed microseconds | Median paired change | Faster pairs |
|---|---:|---:|---:|---:|
| 10,000 | 1.831 | 1.617 | -10.1% | 9/9 |
| 100,000 | 2.540 | 2.266 | -12.1% | 9/9 |

The control retains the expected gain. Its smaller stored pair and full warm scan differ
from the earlier 8-byte-key, 64-byte-value benchmark, so its absolute times are not directly
comparable with that report.

## Instruction profiles and cause

Callgrind runs separately from native timing at 10,000 entries. After the full warm scan,
a client request enables instrumentation. Collection toggles only inside the named
`measured_batch` function. Each run collects 2,000 checked lookups in a single pass.
Opening, warming, verification, and closing are excluded. The small loop and function-entry
cost are included identically in both variants. Profiler wall times are not performance data.

| Both types differ | Baseline instructions/lookup | Landed instructions/lookup | Extra instructions/lookup | Change |
|---|---:|---:|---:|---:|
| Integer byte order | 8,970.55 | 10,910.55 | 1,940 | +21.6% |
| Integer width | 10,299.25 | 12,414.25 | 2,115 | +20.5% |
| Float width | 10,560.71 | 12,937.71 | 2,377 | +22.5% |
| String padding | 10,320.91 | 11,802.91 | 1,482 | +14.4% |
| String width | 10,531.91 | 11,875.91 | 1,344 | +12.8% |

The instruction count increase in the value-only mode is smaller: 198.02 instructions
(+2.5%) for byte order, 655 (+6.8%) for integer width, 422 (+4.5%) for float width,
160 (+1.7%) for string padding, and 114 (+1.2%) for string width. The identical control
saves 1,162.93 instructions per lookup (-16.2%).

The raw call graphs establish the duplication directly. For each 2,000-lookup run where
both types differ:

| Function | Baseline calls | Landed calls |
|---|---:|---:|
| `H5Mget` | 2,000 | 2,000 |
| `H5T_noop_conv` | 0 | 4,000 |
| `H5T_path_find` | 4,000 | 4,000 |
| `H5T_convert` | 4,000 | 4,000 |
| `H5T__path_table_search` | 4,000 | 8,000 |

In `src/H5T.c`, `H5T_noop_conv` does not stop after discovering unequal datatypes.
It calls `H5T__path_table_search` and checks the matched path with `H5T_path_noop`.
When the answer is false, `H5M__convert` retains its original allocation and calls
`H5T_path_find`. That path lookup compares the types and searches the same table again.
The real conversion still runs the same number of times. For the byte-order workload,
`H5T_cmp` inclusive instruction cost doubles, from 2,730,000 to 5,460,000 per profile.

For value-only profiles, the baseline has 2,000 table searches and the landed library has
4,000. The landed equal-key copy removes 2,000 `H5T_path_find` and `H5T_convert` calls,
which explains why the net mixed cost is small rather than the full two-fallback penalty.

## Measurement repairs and review

The first profile parser read Callgrind's `summary: 0` header and failed during division.
The profiles were not empty: they retained nonzero `totals:` fields, matching collected
counts in the run logs, and 100% attribution to `measured_batch`. The parser now checks
single-part instruction totals, collected counts, and that attribution before calculating
ratios. The completed raw profiles were reused, not rerun. `profile-parser-repair.json`
records the initial and repaired driver hashes. Neither library nor the benchmark changed.

An independent read-only review identified this parser error and found no additional
blocker in the byte expectations, native timing boundary, pairing, or library isolation.
Its scope was code and retained evidence, not an independently executed benchmark.
One long native timing tool call timed out while its child continued. The existing child
was awaited rather than restarted; its completion records and all trial logs were then
validated. No completed trial was rerun or silently replaced.

No production fix follows from this measurement automatically. Rounding, overflow, NaNs,
registered application converters, large conversion tables, writes, cold caches, smaller
heap blocks, and another host are not performance workloads in this matrix. The ordinary
conversion regression program covers some of their correctness, not their performance.

## Artifacts and reproduction

All binaries, copied library source and commands, input maps, raw passes, profiles, and
validation receipts live outside the repository in:

`build/hdf5/release/convert-fallback-20261206T135949Z/`

`manifest.json` identifies the frozen libraries and benchmark. `data.json` records file
hashes and sizes. Each `timings_*` directory has its exact case specification, all eighteen
process logs, and a completion record. `summary.json` contains every process median,
wall-time and CPU-time paired ratio, and observed range. `native-validation.json` records
the complete native count and unchanged input hashes. `heap-validation.json` records the
header checks. Each `profile_*` directory retains raw Callgrind output, annotation, and
its totals. `instruction-summary.json` aggregates those retained totals and audited call
counts; the profile stage itself emits the per-case results. `smoke-passed.json` records
the initial matrix checks, and `baseline/regression` and `fast/regression` retain the
permanent regression output.

From the workspace root, use a fresh timestamped output directory. The frozen libraries
must still be present; otherwise first reproduce the old/landed pair using the procedure
in `conversion-fastpath-report.md` and supply its directory as `LIBS`.

```sh
DRIVER=worktrees/hdf5/default-map/docs/native-map-bench/conversion_fallback.py
BASE=build/hdf5/profile/rwdi
LIBS=build/hdf5/release/convert-fastpath-20261206T021512Z
OUT=build/hdf5/release/convert-fallback-YYYYMMDDTHHMMSSZ
experiment() { python3 "$DRIVER" "$@" --output "$OUT"; }
experiment prepare --base-build "$BASE" --libraries "$LIBS" || exit
experiment generate || exit
for kind in identical integer_endian integer_width float_width string_padding string_width; do
    for n in 10000 100000; do
        experiment timings --case "$kind" --mode both --entries "$n" || exit
    done
done
for kind in integer_endian integer_width float_width string_padding string_width; do
    experiment timings --case "$kind" --mode value --entries 100000 || exit
done
experiment summary || exit
# Do not overlap these profiles with native timing.
experiment profile --case identical --mode both || exit
for kind in integer_endian integer_width float_width string_padding string_width; do
    experiment profile --case "$kind" --mode both || exit
    experiment profile --case "$kind" --mode value || exit
done
```

The timing defaults are nine pairs, 100,000 lookups, and three fully warm passes. A timing
case refuses to replace an existing directory. The profile stage can finish processing
existing raw output after a parser failure but refuses a completed profile. The harness
requires installed Valgrind development headers for its client requests, and the retained
library procedure assumes the Linux shared-library layout used in this workspace.
