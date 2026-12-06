# Native map conversion no-op experiment

A no-op fast path in `H5M__convert` reduced warm lookup work without changing heap geometry
or checksum settings. In the longer trials pinned to one processor, median random lookup
latency fell from 2.402 to 2.098 microseconds at 10,000 entries and from 3.692 to 3.310
microseconds at 100,000 entries. These are reductions of 12.7% and 10.3%, respectively.
Callgrind measured about 1,172 fewer instructions per warm lookup at both sizes.

**Outcome:** this separate no-op check was first applied in `src/H5Mnative.c`, with
permanent regression coverage in `test/native_map_convert.c`. It has since been replaced
by the [single-path refinement](conversion-single-path-report.md), which avoids duplicate
searches during genuine conversion. The measurements below describe the original isolated
experiment, not the refined implementation. The change addresses part of the fixed lookup
cost, not the remaining cache miss cost or all of the warm gap to GDBM. Heap geometry and
checksum settings remain unchanged.

## Change under test

The driver, `conversion_fastpath.py`, creates baseline and modified copies of
`src/H5Mnative.c` outside the repository. The modified copy adds this block after the
existing null-buffer and datatype checks, before the conversion buffers are allocated.
After integration, the driver removes exactly this known block from its external baseline
copy, rather than comparing two libraries that both contain the optimization:

```c
if (H5T_noop_conv(src, dst)) {
    H5MM_memcpy(out, in, H5T_get_size(src));
    HGOTO_DONE(SUCCEED);
}
```

The existing conversion code remains the fallback. No raw comparison of datatype identifiers
is used: separately copied and committed but equivalent datatypes can also take the fast
path. The no-op helper uses the datatype layer's current policy, including the forced
conversion flags. For the fixed atomic types accepted by this map, it recognizes equivalent
representations. The map still rejects unsupported and padded numeric types before this test.

The library already selects its special no-op conversion when equivalent types do not need
forced conversion. The deciding code is `H5T__path_find_real` and `H5T_noop_conv` in
`src/H5T.c`. `H5T__conv_noop` in `src/H5Tconv.c` leaves bytes unchanged. Thus this fast path
removes allocation, conversion-path setup, the no-op dispatch, and the intermediate copies;
it does not introduce numeric or string normalization. The helper is reused rather than
duplicating its equality policy in the map.

Registration semantics were checked too. This library ignores hard conversion registrations
for equal types, and its special no-op path takes precedence over soft conversion callbacks
for equal supported atomic types. The experiment preserves that behavior. A registered hard
conversion for unequal float types is still invoked and can change the stored value.

The only other source change in the external modified copy is to qualify the existing buffer
comment as applying to nontrivial conversions. The 64 KiB maximum heap direct-block size,
4,096-byte managed-object threshold, B-tree settings, and both enabled checksum settings stay
unchanged. This experiment does not combine conversion changes with the earlier 8 KiB heap
experiment.

## Build and measurement controls

- The source worktree is `worktrees/hdf5/default-map`. The shared library build is
  `build/hdf5/profile/rwdi`, built successfully before extracting its compilation and link
  commands. The configuration uses GCC 15.2.0, `-O2 -g -DNDEBUG`, and an enabled map API.
- Both variants recompile `H5Mnative.c` and relink the same other object files. The manifest
  records their hashes, the library and benchmark hashes, and the actual commands. During the
  original experiment the worktree source was unchanged. After integration the driver
  records the worktree hash separately from its reconstructed baseline source hash.
- One baseline file is made for each map size. Both variants read the same files, with
  8-byte keys and 64-byte fixed-string values. The files are 972,966 and 9,519,067 bytes.
  Their hashes are checked before each timing case; this is not a file-size experiment.
- The existing `map_lookup_profile.c` harness is reused without changing its timed loop.
  Each process opens the map, then runs four passes. Keys are generated before timing;
  every returned value is checked after the timed pass. Open time and verification are not
  included in lookup time. A missing-key check also runs outside timing.
- For each case, the baseline and modified processes run next to each other, and their order
  is reversed on alternate trials. Native timing cases run sequentially, without concurrent
  builds or profilers started by this experiment. Other activity on the shared host is not
  controlled.
- The initial cases use nine paired trials, with 20,000 operations per pass. They cover
  random lookups with a fixed 64 MiB cache, repeated lookup of one key with that cache, and
  random lookups with the adaptive default cache.
- A separate confirmation case uses seven paired trials and 100,000 random lookups per pass
  with a fixed 64 MiB cache. All its processes are pinned to the first permitted logical
  processor, processor 0 on this host. Pinning does not reserve that processor or isolate
  the virtual machine.
- The first-pass statistic is the median of the first pass across trials. The later-pass
  statistic is the median across trials of each trial's median of passes 2 through 4.
  Ranges are the minimum and maximum of those trial statistics, not confidence intervals.
  The paired speedup is calculated separately as the median of the baseline-to-modified
  ratio within each trial; it need not equal the ratio of the two overall medians.

## Warm random lookup

The longer, pinned confirmation case gives the following later-pass results. All later
passes report a metadata cache hit rate of 1.0.

| Entries | Baseline microseconds (range) | Fast path microseconds (range) | Reduction in overall median | Median paired speedup (range) |
|---|---:|---:|---:|---:|
| 10,000 | 2.402 (2.332–3.362) | 2.098 (1.872–2.531) | 12.7% | 1.226 (1.109–1.328) |
| 100,000 | 3.692 (3.550–4.175) | 3.310 (2.997–3.616) | 10.3% | 1.146 (1.021–1.283) |

Every paired later-pass statistic in this confirmation case favors the fast path. The trial
ranges still overlap, so these percentages are not precise predictions for another host.
Longer trials and processor pinning were changed together; their individual effects were
not separated.

The earlier nine-trial cases, without processor pinning, were noisier:

| Pattern and cache | Entries | Baseline later microseconds (range) | Fast path later microseconds (range) |
|---|---:|---:|---:|
| Random, 64 MiB | 10,000 | 2.480 (2.237–2.735) | 2.263 (2.078–2.621) |
| Random, 64 MiB | 100,000 | 3.635 (2.970–4.517) | 3.272 (2.827–3.979) |
| Same key, 64 MiB | 10,000 | 1.888 (1.797–2.117) | 1.733 (1.507–2.067) |
| Same key, 64 MiB | 100,000 | 2.038 (1.826–2.362) | 1.732 (1.615–1.940) |
| Random, adaptive default | 10,000 | 2.287 (2.175–2.821) | 2.194 (1.916–2.416) |
| Random, adaptive default | 100,000 | 5.239 (4.671–5.878) | 5.032 (4.212–5.467) |

At 100,000 entries with the adaptive default, the first-pass median is 20.175 microseconds
for the baseline and 19.012 for the fast path. Their ranges, 18.739–22.429 and 16.700–22.374,
overlap strongly. This small change does not solve the cold metadata cache problem. A fresh
process is not an empty operating-system page cache, and the default metadata cache can grow
inside a pass.

## Instruction counts

Callgrind runs are separate from native timing. For each variant and entry count, it collects
instructions inside `H5Mget` with a fixed 64 MiB metadata cache. A one-pass run is subtracted
from a two-pass run, each using the same sequence of 5,000 lookups per pass. The difference
isolates a repeat pass, which reports a cache hit rate of 1.0. Profiler wall times are not used.

| Entries | Baseline one-pass total | Baseline two-pass total | Fast one-pass total | Fast two-pass total |
|---|---:|---:|---:|---:|
| 10,000 | 48,701,566 | 90,767,050 | 42,836,954 | 79,042,410 |
| 100,000 | 110,299,829 | 156,934,561 | 104,420,869 | 145,195,661 |

| Entries | Baseline warm instructions per lookup | Fast warm instructions per lookup | Reduction |
|---|---:|---:|---:|
| 10,000 | 8,413.10 | 7,241.09 | 13.9% |
| 100,000 | 9,326.95 | 8,154.96 | 12.6% |

Both sizes save about 1,172 instructions per warm lookup. The modified benchmark profile
contains `H5T_noop_conv` instead of `H5T_path_find` and `H5T_convert`. This supports reduced
fixed conversion overhead as the cause. Type validation, representation comparison, pair
allocation, heap and B-tree opening, hashing, and heap reads still take place. The original
profile's conversion share was not all removable work.

## Correctness checks

Both libraries pass all 23 sections of the existing `test/native_map.c` program. That includes
numeric and endian conversion, hash collisions, multiple handles, iteration, object copying,
exact string bytes and floating keys, close behavior, and error paths. The test program and
helpers are compiled with `-DNDEBUG` to match the library layout.

The additional `map_convert_check.c` program passes 17 check groups per variant:

- Exact-byte put, get, exists, iteration, and deletion with signed integers, unsigned
  integers, bitfields, fixed strings with all three padding modes, a UTF-8 string type, and
  floating types. Floating samples include both signs of zero, a quiet NaN, and a signaling
  NaN with a different payload. Keys and values are passed as raw bytes, not host arithmetic.
- Separate datatype copies, a committed equivalent type, deliberately offset input and
  output buffers, output guard bytes, and unchanged caller input bytes.
- Unequal endian orders, integer widths and signedness, float widths, string padding, and
  string widths. The stored and retrieved bytes are compared with public `H5Tconvert`.
- Hard and soft registrations for equal types leave the no-op behavior unchanged. An
  unequal-type hard callback is invoked for two puts with different sentinel values, then
  unregistering it restores the built-in conversion.
- Padded numeric and variable-length types remain refused at creation. Padded memory types
  and null input or output buffers remain refused during operations.

The initial focused test tried registering its soft equal-type callback after it had already
created unequal float paths. The baseline itself returned a registration failure while probing
those paths. The test was repaired to register and remove the callback before those unrelated
paths are created. Neither measured library needed a change for this test-order issue.

Files created by either variant are also read successfully by both variants. Stored heap
inspection confirms enabled checksums and a 64 KiB block cap. The timing matrix completes
136 processes and 19,840,000 timed lookups, all with checked values. The new C test also passes
`-Wall -Wextra -Wconversion -Werror` syntax checking.

The full HDF5 regression suite was not run during the isolated experiment. Integration
validation is recorded below. Forced-conversion reference and variable-length types are
outside the map's supported type set, so they are not admitted to exercise this fast path.
Performance for genuine datatype conversion was not measured in that isolated experiment.
The follow-up [genuine-conversion measurements](conversion-fallback-report.md) close that
gap: the separate-check helper duplicates conversion-table searches and slows warm lookups
when both keys and values require conversion. The single-path refinement removes that
duplicate search. The benefit reported here is limited to the original no-op experiment,
not all lookups. No combination with smaller heap blocks, hardware performance counters,
GDBM rerun, or other host was measured.

## Integration validation

The production fast path matches the experimental fast source byte for byte. The permanent
regression test is gated by `HDF5_ENABLE_MAP_API` and registered as
`H5TEST-native_map_convert` through the existing CMake test loop. It contains 18 check groups,
including an additional transfer-property-list exception callback check: equal-type copies
leave the callback silent, while overflowing reads and writes still invoke it.

A fresh external Debug build, with assertions enabled and the command-line tools included,
passed all 2,630 enabled CTest tests. Another 37 tests were disabled by that configuration;
they are not counted as passes. The final map and conversion targets were rebuilt, and their
CTest cases and cleanup fixtures passed again. The corresponding RelWithDebInfo build,
with assertions disabled, also passed both map test cases and their fixtures, plus all 18
conversion groups directly with file cleanup. The new conversion program also passed all
18 groups directly with the `sec2`, `stdio`, and `core` file drivers, including test file
cleanup, and passed separately with `HDF5_NOCLEANUP=1` to exercise preserved test files. It
passed `-Wall -Wextra -Wconversion -Werror` syntax checking. A separate read-only review found
no blockers in the conversion policy, fallback, test coverage, or baseline reconstruction.

The driver reconstruction check accepts both the historical source and the landed source,
reproduces the recorded baseline byte for byte, and rejects an unrecognized fast path.
Debug build output, the complete CTest log, its JUnit result, and direct-run receipts are
under `build/hdf5/debug/convert-land-20261206T130610Z/` or in adjacent log files.

## Reproduction and artifacts

All generated sources, source diffs, object files, libraries, test data, checks, individual
trials, and profiler output are outside the repository in:

`build/hdf5/release/convert-fastpath-20261206T021512Z/`

The directory contains `manifest.json`, `data.json`, `checks-passed.json`, `summary.json`, and
`instruction-summary.json`. The last file is derived from the retained Callgrind totals; the
main driver produces the timing summary and keeps the profiler source data. `baseline` and
`fast` hold the two copied library sources, build commands, tests, and profiler runs. Timing
cases have their own directories, expected trial specifications, and completion records.
Existing cases cannot be overwritten or silently mixed into another case.

From the workspace root, choose a new timestamped output directory and run:

```sh
DRIVER=worktrees/hdf5/default-map/docs/native-map-bench/conversion_fastpath.py
BASE=build/hdf5/profile/rwdi
OUT=build/hdf5/release/convert-fastpath-YYYYMMDDTHHMMSSZ
experiment() { python3 "$DRIVER" "$@" --base-build "$BASE" --output "$OUT"; }
experiment build && experiment generate && experiment check || exit
experiment timings --cache 64 --pattern random --trials 9 || exit
experiment timings --cache 64 --pattern same --trials 9 || exit
experiment timings --cache 0 --pattern random --trials 9 || exit
experiment timings --cache 64 --pattern random --trials 7 --lookups 100000 --pin || exit
experiment summary || exit
experiment profile
```

The driver uses the shared build helpers from `heap_block_sweep.py` and requires this Linux
Ninja shared-library layout. `tests-build` permits repair of the focused test compilation
before accepted checks or timing, without rebuilding the completed library variants. The
experiment itself does not modify `src/` or `test/`. Integration applies the measured source
change to `src/H5Mnative.c` and ports the public API checks into the normal CMake test suite as
`H5TEST-native_map_convert`. That regression test also covers conversion exception callbacks
and uses explicit IEEE byte samples for registered converter results, without assuming a
particular native floating-point byte order.
