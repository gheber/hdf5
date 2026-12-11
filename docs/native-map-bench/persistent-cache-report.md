# Persistent handles with the corrected lookup harness

## Outcome

**Persistent heap and B-tree handles still delay automatic metadata cache growth
and regress fresh-open lookup. The corrected harness also exposes a large
second-pass EXISTS regression that a median of later passes hides.**

With the normal harness, the paired median first-pass regressions are 19.25%
for GET and 15.65% for EXISTS. Both occur in all eight pairs. EXISTS pass two is
199.18% slower, also in every pair. Across all 80,000 measured calls, GET is
7.27% slower and EXISTS is 31.60% slower.

Resetting the metadata cache statistics at each pass boundary also restarts the
cache resize epoch. A separate control resets only before the first pass. That
reduces, but does not remove, the EXISTS delay: pass two is still 70.49% slower,
and the complete four-pass sequence is 13.71% slower in all eight pairs.

**Recommendation: do not adopt the retained-handle prototype as an unconditional
optimization.** The warm lookup benefit remains, but the default cache growth
problem is real. A smaller resize epoch or a map-specific cache policy has not
been tested here. Changing the library's global policy is not an established
remedy, and this rerun makes no production change.

This report supersedes the byte-workload performance conclusions in
[persistent-handles-report.md](persistent-handles-report.md) for the cases rerun
here. The historical conversion measurements, instruction profiles and lifetime
results are not repeated or replaced.

## Controlled setup and scope

The comparison reuses the repaired, sealed optimized libraries from
`build/hdf5/release/persistent-handles-20261206T181716Z/validated/`.
The baseline opens storage wrappers for each operation. The candidate retains
one heap wrapper and one B-tree wrapper per map and includes both lifetime
repairs described in the original report.

Both libraries and the common fixture match their recorded SHA-256 digests.
The current three map source files match the retained baseline byte for byte.
Running `persistent_handles.py::variant_sources` on those current sources also
reproduces every retained candidate source byte. This isolates the harness
correction from a library rebuild. **The libraries are historical controlled
artifacts, not fresh builds of the current repository revision.** Other upstream
library changes since their build are not part of this comparison.

The normal lookup harness, its call-count regression checker and a new cache
trace compile afresh with GCC 15.2.0, `-O2 -g -DNDEBUG`, and
`-Wall -Wextra -Werror`. Dynamic library resolution is checked for each binary
against each library. The generated build header and all non-system compilation
headers have recorded hashes.

The workload has 100,000 entries, eight-byte keys and 64-byte fixed-string
values. Each fresh process opens one map read-only and runs four passes of
20,000 deterministic random successful lookups. Every pass repeats the same key
sequence. There are eight paired trials per case, with baseline and candidate
order alternating. Native measurements are pinned to CPU 0, the first allowed
CPU. GET and EXISTS are separate cases. The cache settings are default automatic
resizing and fixed capacities of 1, 8 and 64 MiB.

No build, correctness test or profiler launched by this experiment runs beside
native measurements. The shared host is not guaranteed idle. The operating
system file cache is not cleared: a fresh open is not cold-storage timing.
Opening, allocation, key generation, value verification, final absent-key check
and close are outside the measured lookup loops.

The corrected harness saves every timed EXISTS Boolean and every GET result.
It reads cache statistics before checking those saved outputs. Verification
makes no map calls between passes. One absent-key EXISTS runs after all passes.

## Default automatic cache: every pass matters

Times are microseconds per operation. Displayed times are medians over eight
processes. Each paired change is the median of eight candidate/baseline ratios,
minus one; it is not the ratio of the displayed medians. Negative means faster.
Ranges are the smallest and largest paired changes, not confidence intervals.

| Operation | Pass | Baseline us | Persistent us | Paired change | Paired range | Faster pairs |
| --- | ---: | ---: | ---: | ---: | --- | ---: |
| GET | 1 | 21.388 | 26.090 | +19.25% | +6.30% to +33.77% | 0/8 |
| GET | 2 | 5.580 | 5.049 | -9.24% | -21.13% to -3.50% | 8/8 |
| GET | 3 | 5.349 | 4.642 | -13.16% | -15.12% to -7.18% | 8/8 |
| GET | 4 | 5.471 | 4.732 | -14.02% | -24.41% to +11.66% | 6/8 |
| EXISTS | 1 | 23.241 | 26.574 | +15.65% | +8.12% to +17.98% | 0/8 |
| EXISTS | 2 | 4.879 | 14.407 | +199.18% | +168.92% to +239.84% | 0/8 |
| EXISTS | 3 | 4.722 | 4.499 | -8.17% | -31.14% to +6.64% | 6/8 |
| EXISTS | 4 | 5.010 | 4.149 | -8.24% | -40.17% to -1.41% | 8/8 |

For each process, take the mean of all four per-operation times to represent
all 80,000 timed calls. This gives the same paired ratio as total lookup time,
because all passes contain the same number of operations.

| Operation | Baseline mean us | Persistent mean us | Four-pass paired change | Paired range | Faster pairs |
| --- | ---: | ---: | ---: | --- | ---: |
| GET | 9.364 | 10.045 | +7.27% | -0.81% to +13.49% | 1/8 |
| EXISTS | 9.441 | 12.337 | +31.60% | +15.46% to +40.11% | 0/8 |

A process median over passes two through four reports an 11.57% GET improvement
and a 7.42% EXISTS improvement. The EXISTS median discards the slow second pass.
It must not be used to describe the complete lookup sequence or the cost of
reaching the larger cache. These totals also exclude opening and validation;
they are lookup totals, not complete application time.

## Growth diagnostic

`map_cache_trace.c` directly includes the corrected harness. It wraps the
existing calls rather than implementing another lookup loop. It records cache
configuration, then samples size, resident bytes, entry count and hit rate at
lookup zero and every 100 completed operations in every pass. It preserves the
normal per-pass reset and result checks, and enforces the timed and final
absent-key call counts. No cache configuration is changed.

Trace timing output includes queries and printing inside the lookup loop and
is **not used as performance evidence**. The public size and hit-rate queries
read cache state without protecting metadata entries. All four pass-end cache
sizes, resident byte counts, entry counts and rounded hit rates match the
uninstrumented normal-harness runs for each variant and operation.

The initial cache maximum is 2 MiB. The configured epoch is 50,000 metadata
accesses, the lower hit-rate threshold is 0.9, the growth factor is 2, the maximum
increment is 4 MiB and the permitted maximum is 32 MiB. The observed runs stop
growing at 8 MiB, not at the configured upper limit.

| Operation | Event | Baseline first observed | Persistent first observed |
| --- | --- | --- | --- |
| GET | Maximum reaches 4 MiB | Pass 1, lookup 7,100 | Pass 1, lookup 9,900 |
| GET | Maximum reaches 8 MiB | Pass 1, lookup 14,200 | Pass 1, lookup 19,900 |
| EXISTS | Maximum reaches 4 MiB | Pass 1, lookup 8,300 | Pass 1, lookup 12,300 |
| EXISTS | Maximum reaches 8 MiB | Pass 1, lookup 16,600 | Pass 2, lookup 12,500 |

These indices have 100-lookup resolution. For example, the GET baseline's first
change lies after lookup 7,000 and no later than lookup 7,100.

After GET pass one, baseline resident metadata is 8,386,608 bytes in 916 entries.
The candidate holds only 5,961,776 bytes in 530 entries, although its maximum has
just reached 8 MiB. After EXISTS pass one, baseline again holds 8,386,608 bytes;
the candidate is still limited to 4 MiB and holds 4,193,328 bytes in 316 entries.
The candidate needs much of the second EXISTS pass to grow and fill the cache.

`H5C__UPDATE_CACHE_HIT_RATE_STATS` in `src/H5Cpkg.h` increments the metadata access
counter in `H5C_protect`, in `src/H5Centry.c`. That function checks the counter
against the resize epoch before calling `H5C__auto_adjust_cache_size`.
Retaining wrappers removes header accesses, so more map calls are needed to
reach each metadata-access epoch. EXISTS also omits GET's second heap read and
therefore reaches its epochs later still.

`H5C_reset_cache_hit_rate_stats`, in `src/H5C.c`, clears both hits and accesses.
Thus the normal harness's per-pass reset discards unfinished epoch progress.
Automatic resize also resets these statistics. Reported automatic-cache hit
rates can therefore cover only the last partial epoch, not the entire pass.
Different access counts change their denominator. They are not counts of file
reads, and no physical storage I/O measurement is claimed.

## Control: let epochs continue across passes

`map_lookup_continuous.c` directly includes the same corrected lookup harness.
Only its reset wrapper differs: the first reset reaches HDF5; subsequent
per-pass reset requests return success without clearing the counter. All timed
lookups, saved-result checks and the final absent-key check remain unchanged.
This is a separate measurement policy, not a change to the normal harness.
Its hit-rate statistics are not independent per-pass rates.

A corresponding diagnostic changes that same reset statement in an external
copy of `map_cache_trace.c`. It does not change library code. GET growth indices
are unchanged. For persistent EXISTS, growth to 8 MiB moves from pass two,
lookup 12,500 to pass two, lookup 4,800. The baseline still grows during pass
one. Pass-end cache state again matches the uninstrumented control.

| Operation | Measurement | Baseline us | Persistent us | Paired change | Paired range |
| --- | --- | ---: | ---: | ---: | --- |
| GET | First pass | 21.259 | 24.455 | +18.07% | +6.50% to +26.56% |
| GET | All four passes, mean | 9.252 | 9.765 | +6.08% | +1.15% to +29.29% |
| EXISTS | First pass | 21.310 | 24.304 | +14.93% | -2.72% to +24.93% |
| EXISTS | Second pass | 4.678 | 7.804 | +70.49% | +56.48% to +106.40% |
| EXISTS | All four passes, mean | 8.884 | 10.147 | +13.71% | +4.93% to +26.85% |

Both complete four-pass sequences regress in all eight pairs. EXISTS pass two
also regresses in every pair. The first EXISTS pass has one faster pair, unlike
the normal-harness run. Shared-host variation remains material; continuous GET
has large individual later-pass outliers, all of which remain in the results.

This control establishes that per-pass counter resets amplify the delay, but
they do not create the whole regression. It does not isolate every effect of
header pinning, replacement order or cache reads, or quantify a causal share by
subtracting percentages from two separately timed series.

## Fixed-cache controls

Fixed caches turn off growth, flash growth and shrinkage. The fixed 8 MiB case
starts at the capacity that the automatic runs eventually reach. The 64 MiB
case can hold the complete metadata working set; all its later passes report a
hit rate of 1.0. The 1 MiB case remains constrained.

| Operation | Fixed cache MiB | First-pass change | Later median change | All-four-pass change | All-four-pass paired range | All-four-pass faster pairs |
| --- | ---: | ---: | ---: | ---: | --- | ---: |
| GET | 1 | -3.33% | +0.09% | -1.50% | -6.38% to +4.76% | 4/8 |
| GET | 8 | -9.09% | -13.45% | -11.14% | -17.00% to +6.99% | 7/8 |
| GET | 64 | -5.91% | -7.10% | -8.04% | -16.39% to +11.80% | 7/8 |
| EXISTS | 1 | -3.51% | -3.23% | -1.56% | -15.39% to +3.60% | 5/8 |
| EXISTS | 8 | -10.39% | -11.39% | -9.67% | -18.13% to -5.68% | 8/8 |
| EXISTS | 64 | -15.70% | -16.89% | -15.04% | -22.49% to -8.22% | 8/8 |

Without the automatic growth ramp, the paired medians favor persistent handles
at 8 and 64 MiB. Several GET ranges cross zero. The constrained 1 MiB results do
not establish a robust benefit. These are supporting controls, not evidence
that applications should always reserve 8 or 64 MiB, or that a global cache
policy change is safe.

## Correctness checks and audit

Before measurements, 16 full-workload checker runs cover both variants, both
operations and all four cache settings. Each requires exactly 80,000 timed map
calls and one terminal absent-key call, with no verification lookups between
passes. All 168 deliberately incorrect results are rejected at the actual
harness byte or Boolean verification: every output position in three seven-call
passes, both key patterns, both operations and both libraries.

The retained 24-group lifetime probe passes again for each variant. Both readers
confirm unchanged heap geometry and enabled direct-block checksums. This is not
a new complete lifetime proof, Memcheck run, or full HDF5 suite execution.

The primary audit reconciles all 128 normal timing processes, 512 passes and
10,240,000 timed calls with their raw logs and completion receipts. The continuous
control adds 32 processes, 128 passes and 2,560,000 timed calls. Every saved
output is verified by the included harness. All eight diagnostic runs remain
separate from these performance totals. Reported paired results are recomputed
from individual process logs. Source, library, fixture, binary and header hashes
are intact.

A bounded independent review of the first EXISTS pair, both corresponding cache
traces and the actual lookup source corroborates the hidden second-pass cost
and absence of extra validation lookups. It is not a complete independent code
review or audit of every trial. A broader review attempt could not complete.

The tool wait expired during the fixed 1 MiB GET series. Reconciliation found
all 16 successful process receipts and the completed summary, with no live
benchmark process. The series was not restarted. The driver then gained bounded
trial prefixes; subsequent long controls continued from checked receipts.
The original and revised runner snapshots are both retained.

Production library sources and permanent tests are unchanged. No conversion
workloads, huge-value workloads, instruction profiles, allocation failure tests,
concurrency configurations or additional hosts were rerun. These results apply
to this shared serial optimized build and this lookup sequence. They do not
replace either earlier full-suite result.

## Artifacts and reproduction

All raw artifacts are outside the checkout, under
`build/hdf5/release/persistent-cache-20261206T210112Z/`.
The primary files are `manifest.json`, `checks-passed.json`, the individual
`timing-*.txt` logs and receipts, `summary-*.json`, `timings.json`,
`all-pass-analysis.json`, `cache-traces.json` and `audit-passed.json`.
The `continuous-control/` directory contains its compiled source, commands,
receipts, summaries, traces and `verified-results.json`.

The original supplementary runner is `continuous_control.py` in that external
directory. Its command bodies are retained. The repository utility
`persistent_cache_control.py` provides the same control with explicit arguments
and recomputes both operation summaries from all 32 retained process logs.
`map_lookup_continuous.c` is the reset-only wrapper. `map_cache_trace.c` is the
separate sampling diagnostic. `persistent_handle_cache.py` is the main driver.

Run from the workspace root. The sealed library pair, retained lifetime probe,
fixture and configured build headers named below must exist. Select a fresh
external output path. Run every stage sequentially, without a build, test,
profiler or second timing process beside it.

```sh
set -eu
DOCS=worktrees/hdf5/default-map/docs/native-map-bench
PREVIOUS=build/hdf5/release/persistent-handles-20261206T181716Z/validated
OUT="build/hdf5/release/persistent-cache-<new-timestamp>"
python3 "$DOCS/persistent_handle_cache.py" build \
    --previous "$PREVIOUS" --output "$OUT" --trials 8
python3 "$DOCS/persistent_handle_cache.py" check --output "$OUT"
for OP in get exists; do
    for CACHE in 0 1 8 64; do
        python3 "$DOCS/persistent_handle_cache.py" timings --output "$OUT" \
            --operation "$OP" --cache "$CACHE" --trial-stop 3
        python3 "$DOCS/persistent_handle_cache.py" timings --output "$OUT" \
            --operation "$OP" --cache "$CACHE" --trial-stop 6
        python3 "$DOCS/persistent_handle_cache.py" timings --output "$OUT" \
            --operation "$OP" --cache "$CACHE"
    done
done
python3 "$DOCS/persistent_handle_cache.py" trace --output "$OUT"
python3 "$DOCS/persistent_handle_cache.py" audit --output "$OUT"
python3 "$DOCS/persistent_cache_control.py" build --output "$OUT"
for OP in get exists; do
    python3 "$DOCS/persistent_cache_control.py" timings --output "$OUT" --operation "$OP"
done
python3 "$DOCS/persistent_cache_control.py" trace --output "$OUT"
python3 "$DOCS/persistent_cache_control.py" audit --output "$OUT"
```

The trial-stop option runs only trials before that index and reuses completed,
hash-checked receipts when the prefix grows. It does not repeat successful
measurements. Build stages refuse existing output directories. A log without a
completion receipt is indeterminate and requires inspection before retrying.
