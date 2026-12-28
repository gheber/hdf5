# M6.4: native map profile

On the local ext4 filesystem the hybrid map saved **12 fsync calls on the
4 MiB dense write**, all during publication. It did not reduce the total
count for a branch fork or the 64-byte edit. In those two phases the median
fraction of wall time inside fsync exceeded 90% for both maps. The measured
latencies are not a prediction for a remote store.

## Run and measurements

Base `0cd88d00579`, GCC 15.2, HDF5 2.4.0 shared with deflate, OpenSSL 3.5.5.
Six trials (seed 6301), alternating fixed/hybrid order, fresh store per history,
no cache eviction. All four drivers ran, including deflate: 156 rows. The
first trial matched the ordinary benchmark on all ten non-time fields.
Each row passed the benchmark's readback checks; the fork retains the original
dense data after edits to main. All wall and CPU stage sums matched their row
totals. The table gives independent medians in milliseconds. Counts were
constant across trials. Parentheses give the subset inside `os_publish`.

| Phase | Map | Wall | Process CPU | Publish wall | Publish CPU | Rest wall | fsync calls (publish) | fsync wall (publish) |
|---|---|---:|---:|---:|---:|---:|---:|---:|
| dense | fixed | 174.50 | 94.82 | 94.64 | 37.92 | 72.65 | 46 (35) | 103.49 (88.22) |
| dense | hybrid | 137.41 | 81.77 | 55.75 | 18.76 | 68.21 | 34 (23) | 87.29 (51.67) |
| fork | fixed | 55.98 | 17.43 | 55.93 | 17.40 | 0.03 | 12 (11) | 54.04 (54.04) |
| fork | hybrid | 38.31 | 13.96 | 38.28 | 13.93 | 0.03 | 12 (11) | 36.09 (36.09) |
| edit | fixed | 132.18 | 52.77 | 106.01 | 42.60 | 13.03 | 62 (32) | 124.48 (101.61) |
| edit | hybrid | 101.99 | 34.11 | 67.25 | 25.95 | 14.58 | 62 (33) | 90.33 (62.47) |

The dense history had 73,920 fixed versus 24,640 hybrid cumulative node
bytes. Fork added none. Edit added 24,640 on either map and reduced the
hybrid root's extent count from four to three. Do not infer a stable speedup:
dense wall ranged from 135–216 ms fixed and 91–469 ms hybrid, fork 25–69
and 15–65, edit 95–175 and 44–728. All trials are included. Median per-row
fsync wall fractions were 68%/60% for dense, 97%/95% for fork and 94%/91%
for edit (fixed/hybrid). The same count can have very different latency.

`elapsed_ns` uses the steady clock from open through publication, or from
fork begin through publication. `cpu_ns` uses the process CPU clock (user
plus system) just outside those boundaries. `publish_ns` and `publish_cpu_ns`
start after `os_decide`; the rest includes open, writes, close/flush and
decision as applicable. Setup, transaction free, verification and reporting
are outside. For sec2 and onion publication is zero. The single-threaded
wrapper measures real fsync calls, including directory syncs, in the linked
objects, not inside shared libraries. The latter drivers' fsync columns are
blank, not measured zeros. The sync interval includes CPU and waiting; do not
add it to stage or CPU times or interpret it as pure device wait.

## CPU and memory

`perf record -e cpu-clock:u` was denied (`perf_event_paranoid=4`). The SVG
flame graphs show **Callgrind user instructions, not time or cycles**. One
separate trial per map collected only the timed regions. Callgrind 3.26
reported a brk segment growth warning for each; both completed all checks.
The renderer checks the self-cost sum against each dump's instruction total.
It uses up to 30 callers, so deep stacks can lose outer frames. Valgrind can
change CPU dispatch and does not count kernel work or waiting.

- Dense: 283.27/280.20 million instructions. The unnamed leaf under OpenSSL
  `SHA256_Update` accounted for about 84% on both maps. Two large stacks
  came from staging packs at close: `write_object` hashed the pack and
  `local_store_t::put_immutable` hashed it again. `crc32c` accounted for
  another 12%. Most of this work precedes `os_publish`.
- Fork: 93,905/93,914 instructions. The two maps did nearly identical user
  work, despite different median wall times.
- Edit: 7.48/6.52 million instructions. The same digest leaf accounted for
  59%/58%, including radix node reads and writes; memset accounted for
  18%/20%. Deflate was a different workload: the largest stacks were in zlib.
- GNU time reported **40,836 KiB peak resident memory for each map** in
  separate one-trial processes run concurrently, without Valgrind. This
  includes fixture buffers, HDF5, verification and all phases, not map-only
  allocations or phase peaks.

## Reproduce from the workspace root

Use a single HDF5 prefix. The normal target keeps its original CSV and has
no profiler dependency. The script builds a sibling executable with GNU ld
`--wrap=fsync` and the same VFD objects, not the already linked shared VFD
whose internal calls would bypass an executable-only wrap. Install Valgrind
headers before running the script for per-phase instruction profiles.

```sh
set -eu
s=$(realpath worktrees/hdf5/feature-object-store-vfd/objstore)
b=build/hdf5/release/m64-native-011548
h=$(realpath build/hdf5/release/m63-002556/h5rel)
test -f "$h/include/hdf5.h" && test -f "$h/lib/cmake/hdf5/hdf5-config.cmake"
cmake -G Ninja -S "$s" -B "$b" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DCMAKE_CXX_FLAGS=-fno-omit-frame-pointer -DOBJSTORE_WITH_HDF5=ON \
  -DOBJSTORE_ENABLE_TEST_HOOKS=OFF -DOBJSTORE_BUILD_MAP_BENCH=ON \
  -DCMAKE_PREFIX_PATH="$h"
cmake --build "$b" --target bench_map -j3
sh "$s/bench/native_profile.sh" "$b"
cd "$b"  # scratch files use the current filesystem
ldd ./bench_map_native | grep -F "$h/lib/libhdf5"
OBJSTORE_TRIALS=1 ./bench_map > baseline.csv
OBJSTORE_TRIALS=6 ./bench_map_native > native.csv
mkdir "profiles-$$"
cd "profiles-$$"
for m in fixed hybrid; do
  (
    export OBJSTORE_MAP_ONLY=$m OBJSTORE_TRIALS=1
    /usr/bin/time -v -o "$m.time" ../bench_map_native > "$m.csv"
    valgrind --tool=callgrind --instr-atstart=no --separate-callers=30 \
      --callgrind-out-file="$m.cg" ../bench_map_native > "$m.cg.csv" 2> "$m.log"
  ) &
  if [ "$m" = fixed ]; then fixed_pid=$!; else hybrid_pid=$!; fi
done
status=0
wait "$fixed_pid" || status=1
wait "$hybrid_pid" || status=1
test "$status" = 0
python3 "$s/bench/native_flame.py" fixed.cg.[1-7] hybrid.cg.[1-7] > hotspots.txt
```

Use `native.csv` for timings, never `*.cg.csv`. Dumps and corresponding
`*.cg.N.svg` files follow phase order: 1 dense, 2 fork, 3 edit, 4 groups,
5 chunked, 6 deflate, 7 recreate with this HDF5 build. `OBJSTORE_MAP_ONLY`
filters histories in the profiling executable only; order retains the original
schedule position. The raw data and graphs stay in the external build directory.
