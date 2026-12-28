# M6.4: store profiles

Hybrid saved one node fetch on a cold dense read. It did not remove the repeated pack checks or page transfers. These are local engine calls, not HDF5 callback counts or measurements of a remote service.

## Reproduce from the workspace root

```sh
s=worktrees/hdf5/feature-object-store-vfd/objstore
b=build/hdf5/release/m64-store-011548
p=$(realpath build/hdf5/release/m63-002556/h5rel)
test -f "$p/lib/cmake/hdf5/hdf5-config.cmake" &&
cmake -G Ninja -S "$s" -B "$b" -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=OFF \
  -DOBJSTORE_BUILD_MAP_BENCH=ON -DCMAKE_PREFIX_PATH="$p" &&
grep -Fx "HDF5_DIR:PATH=$p/lib/cmake/hdf5" "$b/CMakeCache.txt" &&
cmake --build "$b" -j3 && ctest --test-dir "$b" -j3 --output-on-failure &&
OBJSTORE_TRIALS=3 OBJSTORE_QUICK=0 "$b/bench_store_trace" "$b/profiles"
```

Run on 2026-12-22 with GCC 15.2.0, base `0cd88d00579` plus benchmark changes. The HDF5 package resolved under the specified prefix. The store benchmark links the importer, engine and fixture code, not the native driver. CTest runs `bench_store_trace_smoke` separately with one trial and delays of 0 and 1 ms in `store-smoke`.

Raw data in `build/hdf5/release/m64-store-011548/profiles/`:

- `summary.csv`: 438 verified rows. Three zero-delay trials of 114 scenarios, plus three delayed runs of 32 read scenarios in trial one. Wall and thread CPU times are in nanoseconds. Store times sum the individual calls. Overall times include trace overhead. The order column clips after 240 calls.
- `ops.csv`: 13,408 calls in the first zero-delay trial. Join `scenario` to `policy/layout/workload`. Sequence starts at zero. A repeat matches operation, kind, key, offset and requested range within that workload. Stat calls transfer zero payload bytes. Counts and transferred bytes matched the summary; sequence and repeat flags were checked from the raw rows.

Each read workload opens a fresh pinned session, sets the end address and reads into prepared buffers. The operating system cache is not cleared. Byte comparison is outside the timer. Dense exports and edits use a flat model. Sparse reads check data and zero holes. Generated Onion exports use fixture bytes; pinned revisions 0 through 6 use known image digests. The run must exit successfully because some export checks follow row emission.

## Results

Pairs give fixed then hybrid. Times are medians of three undelayed trials, in microseconds. Reads include metadata and stat calls. Sequential and random rows each request 32 pages; random sampling uses seed 6402 with replacement.

| Read workload | Calls | Bytes returned | Wall (µs) |
|---|---:|---:|---:|
| Dense 4 KiB | 7 / 6 | 28,996 / 16,676 | 423.5 / 365.5 |
| Dense same page 16 times | 52 / 51 | 90,496 / 78,176 | 1,121.5 / 1,123.2 |
| Dense sequential across pack boundary | 102 / 100 | 168,480 / 143,840 | 2,313.2 / 2,268.6 |
| Dense random | 106 / 102 | 193,248 / 143,968 | 2,887.9 / 2,326.3 |
| Sparse 4 KiB | 9 / 9 | 53,636 / 53,636 | 325.9 / 338.3 |
| Onion adjacent 4 KiB | 4 / 4 | 16,717 / 16,717 | 174.4 / 180.1 |
| Onion scattered 4 KiB | 4 / 4 | 16,717 / 16,717 | 191.3 / 177.9 |

Dense cold order was `CNNHSPI` versus `CNHSPI`: commit, two nodes versus one, pack header, pack stat, payload and checksum. Both policies repeated the last three calls 15 times on the same page. The four populated pages in a sparse 1 TiB address space needed four node reads for the selected page. The sequential sparse case reads that page and 31 holes for the same nine calls.

Both generated Onion layouts required one node and 66 calls for 32 sequential pages, including 31 repeated external stats. The pinned file was different: a 4 KiB read needed 128 external stats and 128 ranges of 32 bytes each. Including the commit and any nodes, this cost 257 calls at revision 0 and 259 at revision 6 for either policy.

Building 4 MiB wrote five nodes versus one and transferred 4,260,528 versus 4,211,248 write bytes. Forking read a 192-byte commit and wrote an 80-byte ref. The 1-byte and 64-byte edits each took 14 reads and five writes under both policies. The 1-byte edit wrote 29,077 bytes. Full page replacement took eight versus nine reads and five writes. After each edit the changed page needed seven cold calls for either policy. At depths 1, 16 and 64 the last edited page still needed seven calls at the tip. The original commit retained its seven versus six calls.

## Delay check

The wrapper sleeps before every read, including stats, but not writes. It checks each delayed call against its requested minimum and checks the delayed count. For each delay the first trial covers both policies, four layouts (dense, sparse and the two generated Onion layouts) and four patterns. Imports, pinned history and writes were not delayed.

| Delay per read (ms) | Calls | Minimum sleep total (ms) | Sum of workload wall times (ms) |
|---:|---:|---:|---:|
| 0 | 1,480 | 0 | 26.00 |
| 1 | 1,480 | 1,480 | 2,565.37 |
| 5 | 1,480 | 7,400 | 9,717.80 |
| 10 | 1,480 | 14,800 | 19,483.56 |

At 10 ms, the dense cold read took 75.74 versus 65.40 ms. Sleep can overshoot under scheduling load. Use call counts for comparisons, not the timing of a single delayed trial. This model has no network, request overlap or bandwidth limit.
