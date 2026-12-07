# Explicit native map heap block size: current-baseline experiment

Smaller heap blocks help native maps when the metadata cache cannot hold the map.
On the current baseline, an explicit 8 KiB cap reduced random lookup time by about
49–61% with fixed 1 and 4 MiB caches. It did not improve every workload. With a
64 MiB cache, the 8 KiB cap increased GET time by 15% and EXISTS time by 24% in
this experiment. Near the managed-object size limit, it also increased file size
by 64%.

**Recommendation:** retain the 64 KiB creation default. Pursue a separately
selected maximum direct-block size on a map creation property list, but do not
ship the measured prototype. The [adoption review](heap-block-option-review.md)
records the two compatibility issues and their subsequent fixes in the isolated
prototype. The 8 KiB cap is useful for the measured cache-constrained workload, not
a universal recommendation. The experimental API name is provisional.

This work supplies an isolated prototype, measurements, checks, and reproduction
tools. It does **not** install a public API in the production library. No files
under `src/` or `test/` were changed. The default in the production library and
the default in the isolated prototype both remain 64 KiB. Only the experiment
tools and documentation are added to the checkout. All generated prototype
changes remain outside the production source tree.

The original default-cap comparison measured a 13.4% increase for EXISTS with
a 64 MiB cache. A [controlled follow-up](exists-parity-report.md) did not
reproduce it. The earlier result is unexplained; neither unchanged file
geometry nor the follow-up establishes zero cost for default users.

## Baseline and isolated setting

The baseline is `0f6f06a2cbb9b04974a546f7bc223b39d4a0ea02` on `default-map`.
It includes the upstream synchronization and corrected saved-result lookup
checks. It does not adopt the earlier GET value reuse or persistent-handle
experiments. Measurements here are new; the timings in
[the earlier block experiment](heap-block-report.md) are not reused.

`heap_block_option.py` takes an immutable source archive of the baseline and
builds fresh Debug and RelWithDebInfo libraries outside the checkout. The
optimized library uses GCC 15.2.0 with `-O2 -g -DNDEBUG`. The map API is enabled.
The build disables the high-level, C++, Fortran, Java, example, and tool targets,
and the zlib and SZIP options. This is not an all-features build.

The measured prototype recompiled only `H5Mnative.c`, `H5Pmcpl.c`, and `H5HF.c`.
It relinked the other baseline objects without changing them. The extra property
is `map_heap_max_direct_size`. Its temporary accessors are:

```c
herr_t H5Pset_map_heap_block_size(hid_t mcpl_id, size_t bytes);
herr_t H5Pget_map_heap_block_size(hid_t mcpl_id, size_t *bytes);
```

The names above exist only in `map_heap_option.h` and the generated experimental
library. For example, the prototype can create a map with an explicit cap:

```c
hid_t mcpl = H5Pcreate(H5P_MAP_CREATE);
H5Pset_map_heap_block_size(mcpl, 8192);
hid_t map = H5Mcreate(file, "m", key_type, value_type,
                    H5P_DEFAULT, mcpl, H5P_DEFAULT);
H5Pclose(mcpl);
```

Production code must check each return value. This short example shows only
where the option is supplied; it cannot link against an unchanged HDF5 library.

The prototype has these semantics:

- The accepted caps are 8, 16, 32, and 64 KiB. They are maximum direct-block
  sizes, not fixed allocation sizes. Starting blocks remain 1,024 bytes.
- A new map creation property list reports 65,536 bytes. `H5P_DEFAULT` creation
  continues to use that value. Named and anonymous creation support explicit
  selection. Changing the property list after creation does not alter the map.
- Property copying and encoding preserve the scalar. Invalid sizes, invalid
  identifiers, the wrong property-list class, and null getter outputs are
  rejected. Creation also validates the value after a generic `H5Pset`.
- `H5Mget_create_plist` reads the actual cap from the stored heap header. It does
  not reconstruct it from the current creation default. Object copy validates
  and preserves the source cap in newly allocated destination storage.
- Direct-block checksums remain enabled. The managed-object limit remains
  4,096 bytes. Heap width, index limit, heap ID width, datatype conversion,
  lookup code, and per-operation storage handle ownership are unchanged.
- A 4 KiB cap is not admitted. A 4,096-byte managed object must also fit the
  direct-block overhead, which is 22 bytes in these files. Reducing the managed
  limit would be a different experiment.

The cap is already encoded in the ordinary fractal heap header. The prototype
adds no new map message field or disk format version. Both the unchanged library
and the option library read all smaller-cap fixtures successfully. This is
reader compatibility, not a claim that an old library preserves the setting
when it copies a map: the old copy implementation still uses its own default.

## Lookup method

The host is a shared Linux virtual machine with 12 visible AMD EPYC logical
processors. Each native measurement is pinned to processor 0. Timings run
sequentially. The experiment does not run a build or profiler beside them.
Operating-system page cache contents are not cleared. These are not physical
storage read measurements or release performance guarantees.

Each timing process opens a file and map, then makes four timed passes. Open,
value generation, verification, and close are outside lookup timing. Keys and
values are deterministic and identical across caps. Each result is saved and
verified after its timed pass. No verification lookups warm the map between
passes. An absent-key check follows the last pass.

The wrapper calls `H5Freset_mdc_hit_rate_stats` only before the first pass. The
cache resize epoch therefore continues across the later passes. Every timing
log verifies four reset requests and one actual reset. Cache hit rates printed
on later passes are cumulative since that reset. They are neither per-pass
rates nor physical read counts.

There are eight independent trials per workload and cap. Cap order rotates and
then reverses. Across eight trials, each cap occupies each position twice.
The matrix has 28 workload cells:

- Random GET and EXISTS at 100,000 entries and 64-byte values, with the adaptive
  default cache or fixed caches of 1, 4, and 64 MiB.
- Random GET and EXISTS at 10,000 entries and 64-byte values, with the default
  cache and a fixed 64 MiB cache.
- Random GET and EXISTS at 1,000 entries with 1-byte values, with the default
  cache and a fixed 1 MiB cache.
- Random GET and EXISTS at 1,000 entries with 4,088-byte or 4,089-byte values,
  with fixed 1 and 64 MiB caches.
- Repeated-key GET and EXISTS at 100,000 entries and 64-byte values, with the
  default cache and a fixed 1 MiB cache.

Keys occupy eight bytes. Each pass has 20,000 operations for maps with at least
10,000 entries and 5,000 operations for the smaller maps. The main matrix has
896 processes, 3,584 checked passes, and 48,640,000 timed operations.

The main statistic is the mean time per operation over all four equal-length
passes of one process, followed by its median across eight trials. Percentage
changes are the median of eight paired trial ratios against the 64 KiB cap.
They need not equal the ratio of the two displayed medians. Ranges are observed
trial ranges, not confidence intervals. No outliers are removed.

## Random lookup at 100,000 entries and 64-byte values

The table gives all-four-pass times in microseconds per operation. The default
cache is adaptive; the other rows use fixed cache capacities.

| Cache | Operation | 64 KiB | 32 KiB | 16 KiB | 8 KiB | Paired change, 8 versus 64 KiB |
|---|---|---:|---:|---:|---:|---:|
| Default | GET | 10.037 | 7.851 | 7.223 | 7.216 | -28.9% |
| Default | EXISTS | 10.220 | 7.849 | 7.169 | 6.742 | -34.2% |
| 1 MiB | GET | 42.061 | 27.515 | 20.919 | 17.270 | -59.7% |
| 1 MiB | EXISTS | 42.510 | 25.628 | 20.229 | 16.507 | -61.3% |
| 4 MiB | GET | 22.541 | 16.186 | 13.178 | 11.366 | -48.8% |
| 4 MiB | EXISTS | 21.525 | 15.244 | 12.197 | 10.003 | -52.9% |
| 64 MiB | GET | 3.903 | 3.905 | 4.431 | 4.590 | +15.4% |
| 64 MiB | EXISTS | 3.430 | 3.814 | 3.815 | 4.210 | +23.8% |

The adaptive-cache benefit is concentrated in the first pass. Later passes
must not be discarded, but neither should the first pass be hidden behind a
later-pass median. These are the per-pass medians for the default-cache GET
case:

| Cap | Pass 1 | Pass 2 | Pass 3 | Pass 4 |
|---|---:|---:|---:|---:|
| 64 KiB | 23.033 | 5.670 | 5.845 | 5.775 |
| 32 KiB | 15.724 | 5.207 | 5.194 | 5.050 |
| 16 KiB | 13.552 | 5.224 | 5.189 | 5.079 |
| 8 KiB | 12.029 | 5.610 | 5.495 | 5.585 |

For default-cache EXISTS, first-pass medians are 25.224, 17.023, 14.566, and
12.147 microseconds for 64, 32, 16, and 8 KiB. Passes 2–4 are much closer.
The complete per-pass metrics remain in `summary.json` and individual logs.

The paired all-four-pass ranges for 8 versus 64 KiB show the direction in every
trial, including the cache-large-enough penalty:

| Cache | Operation | Median change | Observed paired range | Faster trials |
|---|---|---:|---:|---:|
| Default | GET | -28.9% | -35.9% to -22.3% | 8 of 8 |
| Default | EXISTS | -34.2% | -39.3% to -32.3% | 8 of 8 |
| 1 MiB | GET | -59.7% | -63.8% to -56.7% | 8 of 8 |
| 1 MiB | EXISTS | -61.3% | -69.2% to -52.9% | 8 of 8 |
| 4 MiB | GET | -48.8% | -55.9% to -40.0% | 8 of 8 |
| 4 MiB | EXISTS | -52.9% | -61.2% to -47.4% | 8 of 8 |
| 64 MiB | GET | +15.4% | +4.1% to +34.7% | 0 of 8 |
| 64 MiB | EXISTS | +23.8% | +13.5% to +80.4% | 0 of 8 |

## Workload controls and the managed-size boundary

All times below use the same all-four-pass statistic. Percentage changes are
paired medians for 8 versus 64 KiB.

| Entries | Value bytes | Cache | Operation | 64 KiB, us | 8 KiB, us | Change |
|---:|---:|---|---|---:|---:|---:|
| 10,000 | 64 | Default | GET | 2.458 | 2.559 | -1.3% |
| 10,000 | 64 | Default | EXISTS | 1.936 | 2.064 | +8.5% |
| 10,000 | 64 | 64 MiB | GET | 2.515 | 2.669 | +3.6% |
| 10,000 | 64 | 64 MiB | EXISTS | 1.976 | 2.149 | +8.6% |
| 1,000 | 4,088 | 1 MiB | GET | 36.080 | 16.673 | -53.9% |
| 1,000 | 4,088 | 1 MiB | EXISTS | 33.861 | 13.529 | -59.1% |
| 1,000 | 4,088 | 64 MiB | GET | 5.285 | 6.857 | +27.0% |
| 1,000 | 4,088 | 64 MiB | EXISTS | 3.092 | 4.025 | +34.1% |
| 1,000 | 4,089 | 1 MiB | GET | 9.286 | 10.003 | +6.8% |
| 1,000 | 4,089 | 1 MiB | EXISTS | 5.002 | 5.296 | +0.9% |
| 1,000 | 4,089 | 64 MiB | GET | 9.229 | 9.392 | +6.0% |
| 1,000 | 4,089 | 64 MiB | EXISTS | 5.150 | 5.084 | -3.2% |

The 4,088-byte value and eight-byte key form a 4,096-byte managed object.
Increasing the value by one byte makes the pair a huge object under the
unchanged managed-object limit. Private inspection verifies the actual heap ID
classes and counts. These two cases are not interchangeable large-value tests.
The small cap helps the managed case with a constrained cache but gives no
corresponding benefit for the huge case.

One-byte values form tiny objects. File sizes are identical across caps in that
control. GET paired changes are +5.0% with the default cache and +2.3% with
1 MiB; the observed ranges cross zero. EXISTS changes are -6.8% and -2.3%, also
with ranges that cross zero. These small differences do not establish a useful
block-cap effect on tiny storage.

Repeated-key results likewise show no general benefit. GET changes are -5.1%
with the default cache and +9.0% with 1 MiB. EXISTS changes are +1.2% and +4.0%.
The fixed 1 MiB GET control is slower in all eight pairs. The other repeated-key
ranges cross zero. The near-limit EXISTS case with 64 MiB has a very wide range
of -84.4% to +59.3%; its median alone must not be read as a precise penalty.

## File size, creation, and updates

Closed-file sizes are exact. Creation times include file and map creation,
value generation, 100,000 insertions, and close. Each fresh file is reopened by
the unchanged library for 1,000 checked sample lookups. The eight creation trials
alternate forward and reverse cap order. They do not isolate an insertion call,
include an `fsync`, or measure durable commit latency.

| Cap | File bytes, 100,000 entries and 64-byte values | Growth | Creation seconds, median | Observed seconds |
|---|---:|---:|---:|---:|
| 64 KiB | 9,519,067 | Baseline | 0.680 | 0.633–0.788 |
| 32 KiB | 9,569,516 | 0.53% | 0.672 | 0.644–0.728 |
| 16 KiB | 9,630,202 | 1.17% | 0.712 | 0.616–0.784 |
| 8 KiB | 9,738,614 | 2.31% | 0.753 | 0.711–0.822 |

The 8 KiB creation median is about 11% higher than the 64 KiB median. The ranges
overlap. No creation speedup is claimed.

At 10,000 entries and 64-byte values, the 8 KiB file grows by 0.82%. With
1,000 near-limit managed pairs, file sizes are 5,049,695, 5,962,269, 6,576,833,
and 8,287,537 bytes for 64, 32, 16, and 8 KiB. Thus the 8 KiB file grows by
64.12%. An 8 KiB block cannot pack two 4,096-byte objects plus its header.
The tiny and huge control files have the same sizes across all four caps.

Update measurements use a separate copy of each 100,000-entry, 64-byte-value
fixture. The copy is checked against the fixture digest and flushed with
`fsync` before the benchmark starts. This does not clear the operating-system
page cache; the copy is page-cache hot. Keys and replacement values are prepared
before the timer. Duplicate selected keys receive the same changed value.
Exactly one cache statistics reset precedes the timed loop of 20,000 updates.
Flush and close are timed separately and do not include `fsync`.

Every updated copy is then reopened read-only. All 100,000 keys are verified:
only selected keys have changed, and the map count is unchanged. Eight trials
per cap and cache give 64 processes, 1,280,000 timed updates, and 6,400,000
post-reopen key checks.

| Cap | Default-cache update, us | Paired change | 64 MiB update, us | Paired change |
|---|---:|---:|---:|---:|
| 64 KiB | 67.350 | Baseline | 9.242 | Baseline |
| 32 KiB | 48.537 | -30.2% | 10.414 | +11.1% |
| 16 KiB | 38.433 | -44.6% | 11.087 | +20.0% |
| 8 KiB | 34.550 | -52.2% | 13.257 | +39.1% |

The 8 KiB update loop is faster in all eight default-cache pairs, with changes
from -78.6% to -38.7%. It is slower in all eight 64 MiB pairs, with changes from
+28.7% to +321.1%. The extreme result is retained, not filtered out.

For 64 and 8 KiB respectively, default-cache median flush times are 4.76 and
9.08 milliseconds, and close times are 1.05 and 3.10 milliseconds. With 64 MiB,
flush times are 17.06 and 23.78 milliseconds, and close times are 1.66 and
5.76 milliseconds. A faster constrained-cache update loop does not mean every
part of the write workload improves.

## Default-cap library comparison

A separate comparison uses the same `map_lookup_continuous` executable and the
same 64 KiB fixture with either the unchanged library or the option library.
The executable does not set a heap property. Library order alternates. There
are eight paired trials for GET and EXISTS with the default and 64 MiB caches.
This contributes 64 processes and 5,120,000 timed operations, separate from the
main cap matrix.

| Cache | Operation | Option library versus unchanged library | Paired range |
|---|---|---:|---:|
| Default | GET | +6.2% | -5.5% to +21.4% |
| Default | EXISTS | +1.6% | -11.8% to +17.6% |
| 64 MiB | GET | -2.0% | -8.5% to +11.4% |
| 64 MiB | EXISTS | +13.4% | +1.4% to +21.7% |

The last row is slower in all eight pairs. The lookup implementation source is
unchanged, but its object is recompiled and the library is relinked. This test
does not distinguish code placement, host effects, or another cause. It does
not establish performance parity. The [controlled follow-up](exists-parity-report.md)
did not reproduce +13.4% and does not exclude a cost of a few percent. The
comparison does not invalidate the within-option-library cap measurements.

The separate 10,000-entry unchanged-library and explicit-64-KiB fixture files
are byte-identical in the retained artifacts. Stored geometry is also checked
for the implicit default. That verifies the default's storage behavior, not
its execution time.

## Correctness, review repairs, and provenance

Debug and optimized validation both pass:

- The existing `native_map`, `native_map_convert`, and `native_map_policy`
  programs pass against the unchanged and option libraries.
- All 27 standalone creation-option groups pass. They cover property defaults,
  validation, copying, encoding, generic property injection, anonymous creation,
  updates through another file handle, iteration, tiny/managed/huge objects,
  empty and populated object copy, and read-only reopening.
- Twenty workload fixtures per mode retain their expected stored cap, checksum
  flag, managed limit, starting size, width, index limit, and heap ID width.
  Both libraries read every fixture. The two default-control fixtures also pass.
- For each cap, damaged direct-block checksums are rejected by both readers.
  The intact source fixtures retain their recorded digests.
- All 168 saved-output negative controls per mode are rejected. They cover
  GET and EXISTS, repeated and random keys, and each of 21 saved result slots.

Review found a cleanup leak in the added creation-property getter: a storage
close failure could occur after the new property-list ID was published. The
generator now keeps ownership until cleanup succeeds and releases the list
on failure. The correction is built separately under `cleanup-validation` in
each mode. The measured library is retained unchanged.

The only source difference between each measured prototype and its corrected
validation variant is inside `H5M__get`. The lookup operation, creation, copy,
and conversion implementations are unchanged by this repair. The existing
three map programs and all 27 creation-option groups pass again against each
corrected variant. Six injected close failures per mode also pass without an
extra property-list ID. The fault helper calls the real close and then reports
failure; it tests getter ownership, not every possible low-level close failure.
Against the retained measured library, the same helper detects the old leak:
the property-list ID count rises from 22 to 23. This expected failure validates
the negative control.

Consequently, performance figures in this report describe the retained
pre-repair option library. They are not timings of the corrected getter build.
The report does not silently substitute a new library under old timing logs.
The temporary getter is not called in the timed lookup or update loops.

Review also found that the first audit could read a timing log without checking
its completion receipt. The final audit requires a successful receipt for every
consumed lookup, creation, update, and library-comparison measurement. It checks
the command, processor selection, executable digest, library digest, relevant
environment, working directory, and log digest. It validates the complete
28-cell, eight-trial lookup plan. Update copy receipts are checked as well.
Eight separate invalid receipt controls are rejected; a valid copied receipt
is accepted.

The optimized audit verifies 5,099 source archive files and 1,754 retained log
receipts, including expected failed controls and earlier saved check attempts.
These are not 1,754 successful timing processes. Repeated digest reads of the
same executable and library were cached during the final read-only audit, with
file identities checked before and after. This avoids repeatedly hashing the
same library for hundreds of receipts. No measurements are skipped. The source,
fixture, tool, and measured library digests remain intact. The Debug artifact
audit passes separately.

The initial experiment used the map programs and focused integrity checks
listed above. A separate full regression follow-up is described below; the
earlier baseline result is not substituted for a run of this option. No new
profiler run, GDBM comparison, variable-length type experiment, production
migration test, or physical read measurement is claimed.

## Full regression suite follow-up

The follow-up uses a fresh tracked source archive of the same baseline and a
full Debug build with assertions enabled. It enables the map API, shared C
library, tools, utilities, serial tests, shell tests, and SWMR tests. It disables
C++, Fortran, Java, the high-level library, examples, static builds, plugins,
zlib, and SZIP. It is not a parallel HDF5 build or an all-features build.

The unchanged baseline is built and tested first. The three corrected prototype
sources and two experiment headers are then installed only in the external
source copy, followed by a successful rebuild before the second test run. All
three generated source hashes match the corrected `cleanup-validation` variant
recorded above. The production checkout and permanent tests remain unchanged.
The measured libraries and their timing artifacts are not overwritten.

Each run invokes the complete CTest inventory without a test selection filter:

```sh
ctest --test-dir "$OUT/cmake" --parallel 6 --output-on-failure \
      --output-junit "$OUT/VARIANT-suite.xml"
```

Six CTest workers run the serial configuration. The inventory and JUnit records
are reconciled by test name. Every enabled test must have executed without
failure or a runtime skip. Configuration-disabled tests are counted separately,
not as passes. The map program completion messages are checked as well.

| Full Debug run | Enabled tests passed | Configuration-disabled tests |
|---|---:|---:|
| Unchanged baseline | 2,640 | 37 |
| Corrected option prototype | 2,640 | 37 |

Both full runs passed with identical inventories. The final audit found no
missing enabled tests, no runtime skips, and no correctness regression in this
configuration. The 37 disabled cases per run are not counted as passes.

The newly built corrected prototype also passed all 27 creation-option groups
and all six getter close-failure controls. The accounting checker accepted a
valid synthetic record with a disabled test but no skipped child, and rejected
nine invalid synthetic records. Those controls are not additional HDF5 tests.

The follow-up artifacts are under:

`build/hdf5/debug/heap-option-full-20261207T022057Z/`

`run_suite.py` retains the archive manifest, candidate source diffs, compiler and
CTest logs, completion receipts, inventories, JUnit results, and library hashes.
It runs the 27 creation-option groups and six getter cleanup fault controls
against the newly built prototype after CTest. It compares both full test
inventories before writing `all-checks-passed.json`. That final audit passed.
The runner and generated build artifacts stay outside the checkout.

An initial option CTest attempt was interrupted by the enclosing command's
execution limit before its last test completed. It has no final JUnit file or
completion receipt and is not counted as a completed regression run. Its log
and partial CTest records are preserved under
`interrupted-option-ctest-20261207T023724Z/` in the follow-up artifact directory.
The successful baseline and both builds are retained; only the interrupted
option test stage is repeated.

This is correctness validation, not a new performance measurement. It cannot
resolve the default-cap EXISTS warning or turn this experiment into an adopted
public API. Sanitizer coverage is not established by this run. The production
creation default remains 64 KiB.

## Reproduction and artifacts

Measured optimized artifacts are under:

`build/hdf5/release/heap-option-20261207T003300Z/`

Debug validation artifacts are under:

`build/hdf5/debug/heap-option-20261207T003300Z/`

Each contains the immutable source archive, source and library digests, generated
source diffs, compiler and linker receipts, property checks, storage inspection,
reader checks, and checksum controls. The optimized directory additionally
contains the timing plan, individual trials, creation and update copies,
`summary.json`, `creation-summary.json`, `update-summary.json`,
`parity-summary.json`, and the final audit. Each mode has its corrected getter
library and fault checks under `cleanup-validation`. Invalid receipt control
artifacts are separate under
`build/hdf5/release/heap-option-audit-controls-20261207T015659Z/`.

For a fresh experiment, run from the workspace root and use a new timestamped
output directory outside the checkout. The current generator includes the
getter repair and the [MCPL compatibility fixes](heap-block-option-review.md#compatibility-fixes).
It also recompiles `H5Pencdec.c`. It does not reproduce the measured binary.

```sh
DRIVER=worktrees/hdf5/default-map/docs/native-map-bench/heap_block_option.py
OUT=build/hdf5/release/heap-option-YYYYMMDDTHHMMSSZ
option() { python3 "$DRIVER" "$@" --output "$OUT"; }
option baseline && option prototype && option tools && option generate && option check || exit

# Run these loops sequentially. Cache 0 means the adaptive default.
for cache in 0 1 4 64; do
    for op in get exists; do
        option timings --entries 100000 --value 64 --cache "$cache" --operation "$op" --trials 8 || exit
    done
done
for cache in 0 64; do
    for op in get exists; do
        option timings --entries 10000 --value 64 --cache "$cache" --operation "$op" --trials 8 || exit
    done
done
for cache in 0 1; do
    for op in get exists; do
        option timings --entries 1000 --value 1 --cache "$cache" --operation "$op" --trials 8 || exit
        option timings --entries 100000 --value 64 --cache "$cache" --operation "$op" --pattern same --trials 8 || exit
    done
done
for value in 4088 4089; do
    for cache in 1 64; do
        for op in get exists; do
            option timings --entries 1000 --value "$value" --cache "$cache" --operation "$op" --trials 8 || exit
        done
    done
done
option creation --trials 8 || exit
option updates --cache 0 --trials 8 && option updates --cache 64 --trials 8 || exit
option parity --trials 8 && option audit || exit
```

Use a separate output directory and `baseline --mode Debug` for Debug checks.
`map_heap_option_error_check` is a diagnostic executable compiled by the tools
stage. Run it with the corresponding option library in a fresh external working
directory. `cleanup-check` is specifically the repair comparison against the
retained older prototype; it is not needed for a fresh corrected prototype.

Completed command receipts are reused. A log without a receipt is indeterminate
and requires inspection before retry. Do not rerun prototype or tools stages
inside measured artifact roots after changing the generator or helper sources.
Use a separate validation root, as this experiment does. No production default
change follows from these results.
