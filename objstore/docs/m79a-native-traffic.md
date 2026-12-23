# M7.9a.2: offline native read and update traffic

`bench_native_traffic` runs one bounded HDF5 workload through the native driver on a local
store and reports, per phase, three separate layers. It reuses the existing test hooks
(`native_test::trace`), the native replay library and the `smoke_fixture` style of genesis.
It needs `OBJSTORE_ENABLE_TEST_HOOKS=ON` and HDF5. It has no endpoint, credential or network
input, and it changes no production code.

## Reproduce

Use the build directory of [M7.9a](m79a-discovery.md) (hooks and HDF5 on, live read and
smoke off). From the repository root:

```sh
B=build/hdf5/debug/m79a   # any external build directory
cmake --build "$B" -j3 &&
ctest --test-dir "$B" -R '^bench_native_traffic_' --output-on-failure &&
ctest --test-dir "$B" -j3 --output-on-failure &&
"$B/bench_native_traffic" csv > "$B/native_traffic.csv"
```

`bench_native_traffic check` (the CTest mode) runs the whole workload twice in fresh scratch
directories, validates the structural checks below, and requires the two CSVs, without timing,
to be byte-identical. `OBJSTORE_TEST_MAP=fixed|hybrid` selects the map policy; CTest runs both.
Run `csv` again for another timing sample. The scratch directory is created in the current
directory and removed on exit.

## Workload

A contiguous 65536-element int32 dataset (256 KiB) is the external base of a genesis commit.
Phases, in order: `pin`; `base_*` (read the root commit); `update_*` (open `main` for update,
two hyperslab writes of 512 elements, close, decide, publish); `new_*` (reopen the published
commit and read); `old_*` (reopen the root commit and read); `end` (reopen by branch).
Each read session has the phases `begin`, `open`, `full` (whole dataset), `slab` (1024 elements
across an edited region), `close` and `release`. Every read is compared element by element with the
expected values, so the reopen of both the new and the old commit is verified.

## CSV columns

`run,kind,phase,name,calls,bytes,stored_bytes,elapsed_ns`

* `kind=logical`: application `H5Dread` and `H5Dwrite` calls and dataset bytes, counted by the
  benchmark around each call.
* `kind=vfd`: driver callbacks from the hook events. `read_*` and `write_*` carry the memory
  type and the requested bytes of successful calls. Other callbacks carry zero bytes.
* `kind=store`: requests from the engine to the object store, from the hook request log. Puts
  report submitted bytes and, in `stored_bytes`, the bytes of objects the store reported as
  newly created. Gets report bytes returned. `get_ref` reports the length of the returned ref
  body in `bytes` (one call each). `stat_*` requests are calls with zero bytes. `put_ref` reports
  the submitted body length. Every request must have succeeded (no error, no throw, `put_ref`
  outcome ok, put receipt size equal to the submitted size), or the benchmark fails.
* `kind=phase`, `name=elapsed`: wall time on the steady clock from entering the phase label to
  entering the next one. It includes the benchmark's own work in that span (buffer allocation,
  dataspace calls, element-by-element value checks) and hook recording, not only the HDF5 or
  store calls. It is the only nondeterministic column and is excluded from the determinism check.

Deferred work is visible by phase. The nodes, the commit and the one conditional `put_ref`
appear only in `update_publish`. Packs appear in `update_close` or `update_publish` (the checks
accept either). The driver may also defer raw writes, for example in the sieve buffer, to the
closing flush, so VFD raw write bytes are compared with the logical write bytes over
`update_write` and `update_close` together. Store puts never appear in `update_write`.

## Checks (CTest, no speed assertions)

No put in any read phase; no VFD write in a read phase or in publication; logical read bytes
equal the dataset or slab size; VFD raw read bytes are at least the logical bytes; each full
read makes at least one store get; no failed store request or receipt; exactly one
`put_ref`, in `update_publish`; exactly one commit put and at least one node and pack put, nodes
and commit only in `update_publish`; no put before close; logical write bytes equal the edits
and are covered by VFD raw write bytes in the write and close phases; two runs give identical
counts and bytes.

## Limits

Local store only: counts and bytes are the engine's requests, not S3 requests, retries, headers
or latency. `stat_*` calls are listed as calls with zero bytes. The sizes are fixed and small,
the page buffer and metadata cache are default, and the dataset is contiguous, so chunked or
compressed layouts and larger files are not covered. A phase label belongs to the current
step of the benchmark, so work HDF5 defers into a later call is attributed there. Timing
includes hook recording and the debug build, and predicts nothing about a remote service.
Base-file reads (`get_external_range`) in an updated session include the engine's
read-modify-write of partial pages. This is observed behavior, not a claim of optimality.
