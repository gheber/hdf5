# Native map conversion with one resolved path

**The refinement removes the duplicate conversion-table search and passes the policy
checks.** When both key and value require conversion, warm lookup at 100,000 entries
is 4.2% to 13.5% faster than the landed separate no-op check in median paired time.
Instruction counts are within 0.3% to 1.2% of the original implementation, rather
than paying for two searches per real conversion.

There is a trade-off. The identical-type control is 1.9% slower than the landed
shortcut at 100,000 entries, but remains 9.3% faster than the original implementation.
Its instruction count increases by 6.1% relative to the shortcut. This is not a
universal speedup, nor proof of equal wall time to the original for real conversions.

**Recommendation:** prefer this refinement to the separate no-op precheck when both
identical types and genuine conversions matter. It retains the allocation-free copy
for no-op paths and removes the duplicated search for real conversions. The measurements
below were made with an isolated prototype. The same refinement is now adopted in
production `H5M__convert`, and `test/native_map_policy.c` makes the policy probes part
of the normal map-enabled CTest suite. The benchmark drivers reconstruct the original,
separate-check, and refined variants from the adopted source for reproduction.

This follows the [genuine-conversion measurements](conversion-fallback-report.md).
The driver is `conversion_single_path.py`. The private policy probes are in
`map_convert_policy.c`. Both live beside this report. The existing
`map_convert_bench.c` supplies the unchanged measurement and byte checks.

## The prototype

The experiment compares three libraries built from the same source and common objects:

| Name in evidence | Implementation |
|---|---|
| `baseline` | Original helper: allocate scratch buffers, find a path, then convert |
| `fast` | Landed helper: test `H5T_noop_conv`, then find a path again for real conversion |
| `single` | Refinement: find the path once, test `H5T_path_noop`, then reuse the path |

Only the generated copy of `H5M__convert` changes. Relative to the landed helper,
its first decision becomes:

```c
if (NULL == (path = H5T_path_find(src, dst)))
    HGOTO_ERROR(H5E_MAP, H5E_CANTCONVERT, FAIL, "can't find map conversion path");
if (H5T_path_noop(path)) {
    H5MM_memcpy(out, in, H5T_get_size(src));
    HGOTO_DONE(SUCCEED);
}
```

The fallback retains its aligned, zeroed scratch and background buffers. It calls
`H5T_convert` with that same path, rather than calling `H5T_path_find` again. Input
validation remains before path selection. The caller's output is updated only after
a successful conversion. The path is local to one helper invocation; no path or
conversion result is cached across map operations.

## Datatype policy and correctness

The deciding code is in `src/H5T.c`, not a comparison of datatype identifiers:

- `H5T__path_find_real` selects the special no-op path only when both force flags
  are false and `H5T_cmp(src, dst, true)` reports equality. This is the same initial
  condition used by `H5T_noop_conv`.
- For other pairs, the path finder selects or creates the registered conversion
  path. The prototype uses `H5T_path_noop` on that selected path. This preserves
  the datatype layer's special no-op and equal-hard-path rules; it does not assume
  that equal identifiers, equal sizes, or equal-looking values permit a copy.
- If no converter exists, path selection fails. The prototype does not copy bytes
  as a substitute for conversion.
- Between path selection and `H5T_convert`, the fallback only inspects the path,
  allocates buffers, and copies input bytes. It does not modify the path database.
  The datatype layer documents path pointers as valid until that database changes.

Every variant passes the existing `native_map` program, all eighteen groups in
`native_map_convert`, and the focused `map_convert_check` program. Their coverage
includes exact signed-zero and NaN payload bytes, string trailing bytes, copied and
committed equivalent types, genuine conversions, registered converters, exception
callbacks, invalid datatypes, and null buffers.

The additional private program checks three groups:

1. An admitted atomic type is given a synthetic `force_conv` flag while it still
   compares equal to the plain type. A registered soft converter changes the value
   on both put and get. The callback must run, input guards must survive, and plain
   equal types must still copy. The first forced map operation selects the path
   before the probe compares the private predicates.
2. Equal hard registration remains ignored. The probe compares `H5T_noop_conv`
   and `H5T_path_noop(H5T_path_find(...))` for the forced pair and verifies that the
   forbidden hard callback does not execute. It does not infer which converter
   was selected merely from unchanged output bytes.
3. An absent integer-to-string conversion path fails without changing the output
   buffer, map count, or previously stored value.

All three variants pass all three groups. The forced flag is a deliberate private
probe, not a newly supported public map datatype. Native maps ordinarily reject
the composite types that need forced conversion.

The refinement does change ordering: path lookup now precedes scratch allocation,
and ordinary no-op operations also enter the path finder. The finder can initialize
the path table and consult the current conversion context. Thus policy preservation
does not mean identical initialization side effects, allocation-failure ordering,
or error-stack text. Those failure-order differences are not performance workloads
in this experiment.

## Measurement controls

- All three copies use GCC 15.2.0 with `-O2 -g -DNDEBUG`. The build replaces only
  the `H5Mnative.c` object when linking each library. The manifest retains hashes
  of the 375 reused objects, copied source, libraries, tools, and supporting source.
  The output directory's `release` parent does not imply `-O3`; the recorded flags
  come from the shared RelWithDebInfo build in `build/hdf5/profile/rwdi`.
- Files and datatype cases are identical to the preceding fallback experiment.
  The twelve input files are shared by hard link and always opened read-only.
  File hashes match before and after timing. No source or on-disk geometry was
  changed to manufacture a conversion benefit.
- Each process opens and checks the map, reads and verifies every entry to warm
  the working set, then performs three timed passes of 100,000 random lookups.
  Keys, expected bytes, and output buffers are prepared outside timing. Every
  result and output guard is checked after each pass; input keys must not change.
- The metadata cache is fixed at 64 MiB. Every timed pass asserts a hit rate of
  exactly 1.0. Opening, warming, verification, and closing are excluded from timing.
- Each case uses six adjacent triples, one process per library in each triple.
  The six triples use all six permutations of the libraries, balancing each
  library's position and each pair's relative order. All processes are pinned
  to logical processor 0. Cases run sequentially, with profilers and builds from
  this experiment outside the native timing stage. The processor is not reserved
  against unrelated activity on this shared host.
- Each process contributes the median of its three passes. Displayed times are
  medians of the six process statistics. Each percentage is the median of the
  six paired candidate/reference ratios minus one, not the ratio of the displayed
  medians. Negative means less time or fewer instructions. Observed ranges are
  not confidence intervals. Process CPU-time paired changes differ from wall-time
  changes by less than 0.1 percentage point in these comparisons.
- There are seventeen native cases, 306 processes, 918 passes, and **91,800,000
  checked timed lookups**. Another 72 smoke processes check both key modes, both
  sizes, every datatype, and all libraries. All checks pass. This is not a run
  of the full HDF5 test suite.
- All 36 heap inspections retain enabled checksums, a 64 KiB direct-block cap,
  and a 4,096-byte managed-object threshold. Identical and byte-order pairs use
  tiny heap objects; the other cases use managed objects. Absolute times between
  different datatype cases are not directly comparable.

The numeric byte representations and workload limits are unchanged from the
[fallback report](conversion-fallback-report.md#workloads). In particular, integer
values are in range, floats are exactly representable, and strings use explicit
padding. These timings are not measurements of overflow, rounding, NaNs, application
converters, insertion, cold path creation, or large conversion tables.

## Native timing results

### Both key and value require conversion

Times are microseconds per lookup. All three implementations were remeasured in
this experiment; do not substitute absolute times from the preceding experiment.

| Case | Entries | Original | Landed | Refined | Refined vs landed | Refined vs original |
|---|---:|---:|---:|---:|---:|---:|
| Integer byte order | 10,000 | 2.123 | 2.484 | 2.225 | -11.0% | +3.8% |
| Integer byte order | 100,000 | 2.849 | 3.103 | 2.743 | -10.3% | -1.5% |
| Integer width | 10,000 | 2.665 | 2.937 | 2.818 | -4.1% | +5.7% |
| Integer width | 100,000 | 3.232 | 3.618 | 3.335 | -7.8% | +4.1% |
| Float width | 10,000 | 2.584 | 3.067 | 2.560 | -17.1% | -3.9% |
| Float width | 100,000 | 3.435 | 3.967 | 3.397 | -13.5% | -1.8% |
| String padding | 10,000 | 2.741 | 3.179 | 2.863 | -6.9% | +3.7% |
| String padding | 100,000 | 3.399 | 3.506 | 3.344 | -5.2% | -3.1% |
| String width | 10,000 | 2.892 | 3.392 | 2.869 | -9.3% | -2.1% |
| String width | 100,000 | 3.711 | 4.093 | 3.936 | -4.2% | +6.7% |

At 100,000 entries, refined-versus-landed observed paired ranges are -17.1% to -1.5%
for byte order, -14.2% to -1.2% for integer width, -24.9% to -2.9% for float width,
-12.5% to +2.4% for string padding, and -14.8% to +8.3% for string width. The refined
library is faster in all six triples for the three numeric cases, four for string
padding, and five for string width.

All ten overall paired medians favor the refinement over the landed check. They do
not establish equivalence with the original: at 100,000 entries, refined-versus-original
paired medians range from -3.1% to +6.7%. The instruction profiles give cleaner evidence
for removal of the duplicate work than small shared-host wall-time differences.

### Only the value requires conversion

These cases use equal stored-type keys and 100,000 entries.

| Case | Original | Landed | Refined | Refined vs landed | Refined vs original |
|---|---:|---:|---:|---:|---:|
| Integer byte order | 2.596 | 2.495 | 2.440 | -3.0% | -5.8% |
| Integer width | 3.267 | 3.327 | 3.256 | -1.3% | -0.5% |
| Float width | 2.961 | 3.071 | 3.043 | -1.6% | +0.9% |
| String padding | 3.383 | 3.476 | 3.473 | -0.9% | -0.3% |
| String width | 3.384 | 3.426 | 3.361 | -2.4% | -4.4% |

All refined-versus-landed paired ranges cross zero. These small native gains are not
precise speedup claims. Instruction counts do decrease in every case.

### Identical-type control

| Entries | Original | Landed | Refined | Refined vs landed | Refined vs original |
|---|---:|---:|---:|---:|---:|
| 10,000 | 2.029 | 1.683 | 1.850 | +5.5% | -11.0% |
| 100,000 | 2.440 | 2.190 | 2.237 | +1.9% | -9.3% |

The shortcut is faster than the refinement in five of six triples at each size.
The observed refined-versus-landed ranges are -9.3% to +19.1% at 10,000 and -0.6%
to +8.7% at 100,000. Instruction counts confirm extra work even though the native
ranges include zero. The refinement still saves both scratch allocations and the
no-op conversion call relative to the original.

## Instruction profiles

Callgrind runs separately at 10,000 entries. Each profile collects only the named
`measured_batch` loop, comprising 2,000 successful lookups. A full warm scan precedes
collection; checking follows it. All 33 profiles have one instruction-count event,
positive single-part totals, matching collected counts, and full measured-loop
attribution. Their lookup results and exact call counts are audited from raw output.
These are instruction counts, not profiler wall times or hardware counter measurements.

### Both types differ

| Case | Original instructions/lookup | Landed | Refined | Refined vs landed | Refined vs original |
|---|---:|---:|---:|---:|---:|
| Integer byte order | 8,970.55 | 10,910.55 | 9,002.55 | -17.49% | +0.36% |
| Integer width | 10,299.25 | 12,414.25 | 10,424.25 | -16.03% | +1.21% |
| Float width | 10,560.73 | 12,937.73 | 10,685.73 | -17.41% | +1.18% |
| String padding | 10,320.91 | 11,802.91 | 10,352.91 | -12.29% | +0.31% |
| String width | 10,531.91 | 11,875.91 | 10,561.91 | -11.06% | +0.28% |

The refinement adds only 30 to 125 instructions per lookup relative to the original
in these cases. For each 2,000-lookup profile where both conversions are real:

| Function | Original calls | Landed calls | Refined calls |
|---|---:|---:|---:|
| `H5Mget` | 2,000 | 2,000 | 2,000 |
| `H5T_noop_conv` | 0 | 4,000 | 0 |
| `H5T_path_find` | 4,000 | 4,000 | 4,000 |
| `H5T_path_noop` | 0 | 4,000 | 4,000 |
| `H5T__path_table_search` | 4,000 | 8,000 | 4,000 |
| `H5T_convert` | 4,000 | 4,000 | 4,000 |

Thus the refinement removes one table search per real conversion. It does not skip
or replace the real conversion. It avoids calling `H5T_noop_conv` before entering
the path finder, but retains the datatype layer's no-op predicate on the chosen path.

### Mixed and identical cases

| Case | Mode | Original instructions/lookup | Landed | Refined | Refined vs landed | Refined vs original |
|---|---|---:|---:|---:|---:|---:|
| Integer byte order | Value only | 8,067.43 | 8,265.45 | 7,685.45 | -7.02% | -4.73% |
| Integer width | Value only | 9,673.15 | 10,328.15 | 9,339.15 | -9.58% | -3.45% |
| Float width | Value only | 9,480.58 | 9,902.58 | 9,146.58 | -7.63% | -3.52% |
| String padding | Value only | 9,513.91 | 9,673.91 | 9,126.91 | -5.65% | -4.07% |
| String width | Value only | 9,703.91 | 9,817.91 | 9,316.91 | -5.10% | -3.99% |
| Identical control | Neither | 7,184.10 | 6,021.17 | 6,388.17 | +6.10% | -11.08% |

In the mixed cases, the refinement makes 4,000 path-finder calls, but only 2,000 table
searches and 2,000 real conversions. In the identical control, it makes 4,000
path-finder calls and no table searches or conversion calls. Those extra entries into
the path finder explain the control's cost relative to the direct no-op precheck.

## Evidence, review, and source versions

All generated files live outside the repository in:

`build/hdf5/release/convert-single-path-20261206T142353Z/`

- `manifest.json` retains source, binary, reused-object, command, and supporting-source
  provenance. Each variant retains its generated source, compile and link output,
  and source diff. `single/refinement.diff` is the exact change from the landed helper.
- `data.json`, `data-provenance.json`, `data-passed.json`, and `heap-validation.json`
  retain file hashes, input origin, smoke coverage, and heap observations.
- Each `timings_*` directory contains its complete specification, variant order,
  eighteen process logs, and completion record. `summary.json` contains every
  process statistic, ratio, and range. `native-validation.json` records the complete
  native count and the independent raw-log fold.
- Each `profile_*` directory retains raw counts, run logs, annotation, and completion
  data. `instruction-summary.json` combines the eleven cases and their audited calls.
- The variant check directories retain the original check results. Final checks
  with explicit binary, library, and result hashes are under `review-checks/`.
  Its manifest identifies the final policy-probe and driver source. Loading is
  verified for the benchmark and all four check programs against each variant.

During final review, two descriptions in the policy probe were corrected: a comment
and printed label had claimed that an equal hard registration necessarily retained
a particular soft path. The assertions and conversion behavior did not change.
The final probe was rebuilt and passed against all three libraries. The driver also
gained explicit loading checks and receipts for every check program; its timing,
profile, and aggregation code did not change. The earlier supporting files remain
under `measured-sources/`. `driver-finalization.json` records an earlier diagnostic-only
change. These edits did not change a measured library or benchmark binary.

On continuation after interruption, the completed measurements were reused, not rerun.
An independent fold of all 918 native passes agrees with the retained summary and
all file hashes. A separate audit of all 33 raw profiles agrees with the retained
instruction totals and call counts. A read-only reviewer found no policy or measurement
blocker and independently inspected the duplicate-search call edges. That review did
not execute tests or claim exhaustive independent hash verification.

These results concern serial native maps and warmed successful lookups on this host.
They do not test concurrent registration, a cached path across operations, a new datatype
admission policy, cold metadata caches, smaller heap blocks, or a different machine.
Allocation-failure injection and hardware performance counters were not run. The full
HDF5 suite was not part of the isolated measurements; production adoption validation
is recorded separately below. Correctness checks for some exceptional values do not
measure their cost.

### Production adoption

The production helper uses the exact measured `single/H5Mnative.c` source. The new
`native_map_policy` regression test adapts the three private probe groups to the
standard HDF5 test setup and file cleanup. The original experiment results below
remain unchanged.

After adoption, both the assertion-enabled Debug build with command-line tools and
the optimized RelWithDebInfo build succeeded. The full Debug suite passed all 2,632
enabled tests; 37 tests disabled by that configuration are not counted as passes.
The optimized build passed all eight selected native-map and datatype cases and their
fixtures. The new policy program also passed its three groups directly with the
`sec2`, `stdio`, and `core` file drivers, including file cleanup. A read-only final
review found no substantive defects. Test logs and exit-code receipts are under
`build/hdf5/debug/convert-single-path-land-20261206T151120Z/`.

The reproduction helpers also recognize the adopted single-path source. They
reconstruct the previous separate check before deriving all three variants, and
still emit `single/refinement.diff` relative to that separate check rather than
an empty diff against the adopted production source.

## Reproduction

Use a current shared Ninja build with map support enabled and matching generated headers,
and a fresh timestamped external output directory. The build stage constructs all three
libraries from common objects; it does not require the previous experiment's libraries.
The data stage requires the preceding fallback files and manifest. If those files are
not retained, reproduce that report's data-generation stage first.

Run from the workspace root, without overlapping native timings with other experiment
work. Python must run without `-O`, because the drivers use assertions for validation.
Valgrind headers, Callgrind, its annotation program, a C compiler, Ninja, and `taskset`
are required. The procedure assumes this workspace's Linux shared-library layout.

```sh
DRIVER=worktrees/hdf5/default-map/docs/native-map-bench/conversion_single_path.py
BASE=build/hdf5/profile/rwdi
PREVIOUS=build/hdf5/release/convert-fallback-20261206T135949Z
OUT=build/hdf5/release/convert-single-path-YYYYMMDDTHHMMSSZ
experiment() { python3 "$DRIVER" "$@" --output "$OUT"; }
experiment build --base-build "$BASE" || exit
experiment check || exit
experiment data --previous "$PREVIOUS" || exit
for kind in identical integer_endian integer_width float_width string_padding string_width; do
    for n in 10000 100000; do
        experiment timings --case "$kind" --mode both --entries "$n" || exit
    done
done
for kind in integer_endian integer_width float_width string_padding string_width; do
    experiment timings --case "$kind" --mode value --entries 100000 || exit
done
experiment summary || exit
# Profiles run only after native timings finish.
experiment profile --case identical --mode both || exit
for kind in integer_endian integer_width float_width string_padding string_width; do
    experiment profile --case "$kind" --mode both || exit
    experiment profile --case "$kind" --mode value || exit
done
```

The defaults are six triples, three passes, and 100,000 lookups per pass. Timing and
profile stages refuse existing case directories instead of silently replacing completed
measurements. After a failure, inspect and repair the failed step; do not rerun the whole
experiment. The aggregate instruction table above can be reconstructed from the eleven
profile completion files; the driver emits the per-case profile results.
