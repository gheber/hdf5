# Native map test repairs

The native map tests and lookup harness now use initialized filenames and verify
the results returned by the timed calls. No production library source or map
format changed. The earlier performance measurements were not rerun.

## Changes

- `test/native_map.c::test_modes` calls `h5_fixname` before the first SWMR file
  creation, instead of passing an uninitialized stack buffer to `H5Fcreate`.
- `map_lookup_profile.c::do_lookup` saves one Boolean for each timed EXISTS
  call and checks those saved results after timing. Verification no longer
  repeats the lookups or adds metadata cache warming between measured passes.
- Metadata cache hit statistics and size are collected after timing and before
  result verification. GET still checks every returned byte. The final
  absent-key check still runs once, outside all passes.
- EXISTS allocates only Boolean results and keys; GET allocates byte results,
  expected bytes and keys. Allocations are checked and occur outside timing.
- `map_lookup_profile_check.c` includes the actual harness with wrappers that
  count API calls, enforce statistics ordering and inject incorrect results.
  It is a regression program, not a performance harness.

The [original profile](profile-report.md) now distinguishes its historical
EXISTS method from the repaired method. Its numbers are unchanged. The
limitations already recorded in the other experiment reports remain applicable
to their original measurements.

## Validation

Validation used the existing external assertion-enabled Debug build after a
successful rebuild. Both standalone programs compiled with `-Wall -Wextra
-Werror`.

- The three native-map CTest programs passed: `native_map`, `native_map_convert`
  and `native_map_policy`. Their two setup and cleanup fixtures also passed.
  No selected case was disabled or skipped.
- There were 48 successful lookup runs across the normal and checked programs:
  GET and EXISTS, random and repeated keys, 1-, 64- and 4096-byte values,
  default and fixed 4 MiB metadata caches, and three passes. Each checked run
  required exactly `NLOOK * PASSES` timed calls and one final absent-key call.
- There were 84 fault checks. Every one of the 21 output positions across three
  seven-call passes was corrupted in turn, for GET and EXISTS and both key
  patterns. Each run exited with status 2 at the harness's actual byte or Boolean
  verification, not merely at the regression program's final guard.
- The same checker rejected the old harness in two control runs. EXISTS failed
  because its verification performed extra lookups. GET failed because byte
  verification preceded the metadata statistics snapshot. These old sources
  and binaries were generated outside the worktree.
- Memcheck with origin tracking reported zero errors for the complete ordinary
  native-map test and for the normal GET and EXISTS harness. No definite or
  indirect leaks were reported. No suppressions were added for these repairs.
- Independent source review found no blocker.
- The subsequent full configured CTest run executed and passed all 2,639
  enabled cases in 292 seconds after a successful rebuild. The 37 cases
  disabled by the configuration are not counted as passes. Every test name
  and actual JUnit status was reconciled with the CTest inventory. There were
  no runtime skips, failures or missing enabled cases. The tested source,
  native-map binary and shared library digests were unchanged throughout.

These are correctness checks, not a new performance comparison. The Debug
timing lines and the checked program's additional wrapper work must not be used
as performance results.

The full configured suite uses the shared serial C Debug build with assertions
enabled and the library, tool, API, shell and SWMR tests enabled. The configured
test express level is 3. C++, Fortran, Java, the high-level library, examples,
parallel builds, plugins and compression filters are not enabled in this build.

After defining `BUILD` and `OUT` as in the reproduction commands below, run
every configured case after a successful rebuild by omitting the test name
filter:

```sh
ctest --test-dir "$BUILD" --parallel 6 --output-on-failure --no-tests=error \
    --output-junit "$OUT/full-suite.xml"
```

Raw commands, output, source digests and completed exit receipts are retained in
`build/hdf5/debug/test-fixes-20261206T202850Z/`. Its
`validate_test_fixes.py` script records the executed matrix and negative controls.
The full suite runner is `full-suite-20261206T204256Z.py` in the same directory.
Its `full-suite-20261206T204256Z/` subdirectory holds the inventory, full output,
JUnit results, completion receipts and reconciled `verified-results.json`.
All generated binaries, HDF5 files and logs are outside the worktree.

## Reproduce the checks

Run from the workspace root. `BUILD` must name a configured shared Debug build
of this source with the map API enabled. Rebuild successfully before testing.
The example reuses the build used for validation; set `OUT` to a fresh external
directory for a separate run.

```sh
set -eu
SRC="$PWD/worktrees/hdf5/default-map"
BUILD="$PWD/build/hdf5/debug/sync-origin-0078fc5-20261206T200425Z/cmake"
OUT="$PWD/build/hdf5/debug/test-fixes-20261206T202850Z/reproduce"
export OUT
mkdir -p "$OUT"
cmake --build "$BUILD" --parallel 6
ctest --test-dir "$BUILD" -R native_map --output-on-failure --no-tests=error

for NAME in map_lookup_profile map_lookup_profile_check; do
    cc -std=c11 -D_GNU_SOURCE -DH5_BUILT_AS_DYNAMIC_LIB -Wall -Wextra -Werror -O0 -g \
       -I"$SRC/src" -I"$SRC/src/H5FDsubfiling" -I"$BUILD/src" -I"$BUILD" \
       "$SRC/docs/native-map-bench/$NAME.c" \
       -L"$BUILD/bin" -Wl,-rpath,"$BUILD/bin" -lhdf5 -lm -o "$OUT/$NAME"
done

for SIZE in 1 64 4096; do
    "$OUT/map_lookup_profile" build "$OUT/map-$SIZE.h5" 257 "$SIZE"
    for NAME in map_lookup_profile map_lookup_profile_check; do
        for OP in get exists; do
            for PATTERN in same random; do
                for CACHE in 0 4; do
                    "$OUT/$NAME" lookup "$OUT/map-$SIZE.h5" 257 257 3 \
                        "$OP" "$PATTERN" "$CACHE" "$SIZE"
                done
            done
        done
    done
done
```

The checked program must fail at real result verification when an output is
corrupted. Requiring the corresponding error marker prevents its final
injection guard from being mistaken for successful verification coverage.

```sh
python3 - <<'PY'
import os
from pathlib import Path
import subprocess

out = Path(os.environ['OUT'])
for op in ('get', 'exists'):
    marker = 'FAILED memcmp(' if op == 'get' else 'FAILED exs[i] '
    for pattern in ('same', 'random'):
        for bad_at in range(21):
            args = [str(out / 'map_lookup_profile_check'), 'lookup',
                    str(out / 'map-64.h5'), '257', '7', '3', op, pattern, '0', '64']
            result = subprocess.run(args, capture_output=True, text=True,
                                    env=dict(os.environ, LOOKUP_CHECK_BAD_AT=str(bad_at)))
            assert result.returncode == 2 and marker in result.stderr, result
            assert result.stdout.count('verified=yes') == bad_at // 7
print('All 84 incorrect timed results were rejected at result verification.')
PY
```

Run the ordinary test and normal harness under Memcheck, not the program that
intentionally corrupts results:

```sh
(
    cd "$OUT"
    HDF5_DRIVER=sec2 HDF5_TEST_EXPRESS=3 valgrind --tool=memcheck \
        --track-origins=yes --error-exitcode=99 --leak-check=full \
        --show-leak-kinds=definite,indirect --errors-for-leak-kinds=definite,indirect \
        "$BUILD/bin/native_map"
)
for OP in get exists; do
    valgrind --tool=memcheck --track-origins=yes --error-exitcode=99 \
        --leak-check=full --show-leak-kinds=definite,indirect \
        --errors-for-leak-kinds=definite,indirect \
        "$OUT/map_lookup_profile" lookup "$OUT/map-64.h5" 257 257 3 "$OP" random 0 64
done
```
