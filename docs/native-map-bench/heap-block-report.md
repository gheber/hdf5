# Smaller native map heap blocks, with checksums enabled

An 8 KiB maximum direct-block size improves lookup when the metadata cache cannot hold
the map. At 100,000 entries it reduced the first pass with the default cache from 17.53 to
9.62 microseconds per lookup. With a fixed 1 MiB cache, later passes fell from 31.25 to
14.31 microseconds. Checksums remained enabled throughout.

**Recommendation:** use 8 KiB as the leading candidate for this small-value workload when
lookup with a constrained cache is the priority. Do not call it an unconditional improvement:
fully cached lookup did not improve, and the file grew by 2.31%. No production library source
was changed, and no creation default was adopted.

This is a follow-up to [the original lookup profile](profile-report.md). It is an experiment
on a shared virtual machine, not a release performance claim.

## Controlled change and method

- The driver is `heap_block_sweep.py`. It reuses `map_lookup_profile.c` without changing its
  lookup loop. The workload uses 8-byte keys and 64-byte fixed-string values.
- The baseline is the existing shared library build in `build/hdf5/profile/rwdi`, checked
  with a successful build before use. It uses GCC 15.2.0 and `-O2 -g -DNDEBUG`, with the map
  API enabled. The host has an AMD EPYC processor and 12 logical processors.
- Each variant recompiles an external copy of `src/H5Mnative.c` and relinks the same other
  library objects. The only source changes are the two `max_direct_size` assignments, for
  map creation and map storage copy. Caps are 64, 32, 16, and 8 KiB.
- Both `checksum_dblocks` assignments remain true. The managed-object limit remains 4,096
  bytes. Heap width, starting block size, index parameters, datatype conversion, and the
  lookup implementation are unchanged. The global heap defaults used by other objects
  are not edited.
- Files are created separately for each cap at 10,000 and 100,000 entries. The same keys,
  values, insertion order, and lookup sequence are used in all variants.
- Each timing trial starts a new process, opens the file and map, then makes four passes of
  20,000 random lookups. Open time is not part of lookup time. Every returned value is
  checked after its timed pass. An absent-key check is also made outside timing.
- Five trials are run per combination of cap, entry count, and cache setting. Cap order is
  reversed on alternate trials. Cache settings are the adaptive default and fixed sizes of
  1, 4, and 64 MiB. Native wall-time measurements run sequentially, without concurrent builds
  or profilers started by this experiment.
- The first-pass statistic is the median of five first passes. The later-pass statistic is
  the median across trials of each trial's median of passes 2 through 4. Ranges below are
  the minimum and maximum of those five trial statistics, not confidence intervals.

The first pass starts with a fresh process metadata cache, after the file and map have been
opened. It is **not** a measurement with an empty operating-system page cache. Later passes
repeat the same key sequence. In the adaptive case, the cache can resize during a pass.

## Lookup results at 100,000 entries

All times are microseconds per lookup. Parentheses give the trial range where shown.

| Maximum direct block | Default cache, first pass | Default cache, later passes |
|---|---:|---:|
| 64 KiB | 17.527 (16.872–21.903) | 4.809 (4.363–5.065) |
| 32 KiB | 12.202 (11.879–14.633) | 4.314 (4.129–4.651) |
| 16 KiB | 11.360 (10.554–12.099) | 4.395 (3.663–4.638) |
| 8 KiB | 9.618 (9.001–11.601) | 4.247 (3.820–5.622) |

The default cache starts at 2 MiB and reaches an 8 MiB maximum during these runs. The large
first-pass improvement is not a comparable improvement after the cache has grown: later
medians are much closer and their ranges overlap.

| Maximum direct block | Fixed 1 MiB, later passes | Fixed 4 MiB, later passes | Fixed 64 MiB, later passes |
|---|---:|---:|---:|
| 64 KiB | 31.249 (29.431–32.530) | 18.505 | 3.305 (2.807–4.049) |
| 32 KiB | 20.888 (20.153–29.233) | 13.286 | 3.559 (3.246–3.648) |
| 16 KiB | 17.157 (15.009–20.352) | 10.845 | 3.336 (3.091–4.658) |
| 8 KiB | 14.306 (13.941–15.939) | 9.287 | 3.804 (3.359–4.136) |

Compared with 64 KiB, the 8 KiB cap gives a 1.82 times first-pass speedup with the default
cache, a 2.18 times speedup in later passes with 1 MiB, and a 1.99 times speedup with 4 MiB.

With 64 MiB, later passes have a metadata cache hit rate of 1.0 for every cap. There is no
fully cached speedup. The 8 KiB median is about 15% slower than the 64 KiB median, but the
ranges overlap, so this is not evidence of a precise 15% penalty. At 10,000 entries the map
fits in the default cache; later medians are 2.173, 2.291, 2.375, and 2.353 microseconds for
64, 32, 16, and 8 KiB respectively. The smaller caps do not help that case either.

## Instruction counts support the cause

Callgrind collected instructions only inside `H5Mget`, for two passes of 5,000 lookups at
100,000 entries with a fixed 1 MiB cache. These are separate runs from the native wall-time
measurements. Only the 64 and 8 KiB variants were profiled. Profiler wall times are not used.

| Collected instructions | 64 KiB | 8 KiB |
|---|---:|---:|
| Total for 10,000 lookups | 2,155,812,707 | 576,729,757 |
| Total per lookup | 215,581 | 57,673 |
| Direct-block checksum verification, inclusive | 1,491,853,178 | 201,302,636 |
| Direct-block deserialization, inclusive | 256,219,787 | 8,494,995 |
| B-tree leaf checksum verification, inclusive | 197,500,615 | 164,033,816 |

Total instructions fall by 73.25%. Instructions in direct-block checksum verification fall
by 86.51%, without removing verification. The large reduction in deserialization instructions
also supports reduced copying cost. Inclusive rows must not be added to the total or treated
as separate wall-time shares.

In the second profiler pass, overall metadata cache hit rates are 0.7313 and 0.7385 for 64
and 8 KiB. The large instruction reduction therefore does not depend on making all requests
hit in cache. It is consistent with reducing the work done on a miss. The checksum and
copying instructions remain present.

## File size, cache use, and creation cost

File sizes are exact sizes of closed files. Creation times are medians from five fresh files
per cap at 100,000 entries, with cap order reversed on alternate trials. Creation time includes
file and map creation, deterministic value generation, insertion, and close; it is not an
isolated `H5Mput` time or a durability measurement. Each new file is reopened for 256 checked
sample lookups after its creation timing.

| Maximum direct block | File bytes at 100,000 entries | Increase from 64 KiB | Creation seconds, median (range) |
|---|---:|---:|---:|
| 64 KiB | 9,519,067 | baseline | 0.655 (0.597–0.719) |
| 32 KiB | 9,569,516 | 0.53% | 0.636 (0.602–0.720) |
| 16 KiB | 9,630,202 | 1.17% | 0.662 (0.600–0.678) |
| 8 KiB | 9,738,614 | 2.31% | 0.700 (0.637–0.711) |

The 8 KiB creation median is about 7% higher, but the trial ranges overlap. There is no
measured creation benefit. In the fixed 64 MiB lookup runs, reported metadata cache contents
at the end are about 9.49 MB for 64 KiB and 9.57 MB for 8 KiB. These are cache bytes, not
process resident memory. Smaller blocks do not reduce the total cached working set here.

## Correctness and integrity checks

- All 23 sections of the existing `test/native_map.c` program pass for each valid cap:
  92 section passes in total. These cover creation, updates, deletion, iteration, collisions,
  conversions, multiple handles, unlink, close modes, rejection paths, and object copying.
  The test program and its helpers are compiled with `-DNDEBUG` to match the library.
- Inspection after reopening all eight benchmark files confirms the requested stored cap,
  enabled direct-block checksums, the unchanged 4,096-byte managed-object limit, and the
  expected managed-object count. `ldd` confirms the benchmark loads the selected variant.
- In a separate copy of each 100,000-entry file, the stored checksum byte in every matching
  heap direct block is changed. Lookup fails with `incorrect metadata checksum after all
  read attempts` for all four valid caps. Intact files pass value verification. This is a
  checksum-rejection test, not an exhaustive corruption audit.
- The 4 KiB variant is a negative control. Creation is refused because a 4,096-byte block
  cannot hold a 4,096-byte managed object plus the 22-byte direct-block overhead. The refusal
  comes from `H5HF__hdr_create` in `src/H5HFhdr.c`. A smaller managed-object threshold would
  be a second change, so it was not used to make 4 KiB appear comparable.
- The main lookup matrix completes 160 processes, with four checked passes each: 12,800,000
  timed lookups. No production source change was needed for these experiments. The full
  HDF5 regression suite was not run; validation was the native map program and these
  benchmark checks.

Changing a map creation default would affect newly created or copied storage. Existing heap
geometry is stored in the file; recompiling a different default does not resize an existing
heap. This experiment does not select a migration policy or introduce a public tuning API.

## Reproduction and artifacts

The measured artifacts are outside the repository under:

`build/hdf5/release/heap-blocks-20261206T013857Z/`

The directory contains the variant source diffs, compiler and linker commands, libraries,
benchmark files, native map test receipts, integrity checks, individual trial logs,
`storage.json`, `summary.json`, `manifest.json`, and `environment.json`. The `cap64` and
`cap8` directories also contain the Callgrind data and inclusive annotations.

From the workspace root, set `OUT` to a **new** timestamped directory before running:

```sh
DRIVER=worktrees/hdf5/default-map/docs/native-map-bench/heap_block_sweep.py
BASE=build/hdf5/profile/rwdi
OUT=build/hdf5/release/heap-blocks-YYYYMMDDTHHMMSSZ
sweep() { python3 "$DRIVER" "$@" --base-build "$BASE" --output "$OUT"; }
sweep build && sweep generate && sweep check || exit
for cache in 0 1 4 64; do
    sweep timings --cache "$cache" --trials 5 || exit
done
sweep inserts --trials 5 && sweep summary || exit
sweep profile --cap 64 && sweep profile --cap 8
```

The driver requires this Ninja build and Linux shared-library layout. It refuses to rebuild
or regenerate the main files after timing logs exist, and refuses to overwrite a cache's
existing timing trials. The `tools` and `tests-build` stages repair helper compilation without
rebuilding the completed library variants. During this run, missing helper include paths and
an explicit library initialization call in the private inspector were repaired before the
successful checks; no completed library build or benchmark data generation was restarted.

Only the 64-byte value workload was timed. Larger values, different access distributions,
other hosts, and physical disk reads remain unmeasured. GDBM was not rerun. These results
support the smaller-block hypothesis for a constrained metadata cache, not a general storage
performance ranking. The reports and benchmark tools archive the experiment; the production
library default was not changed.
