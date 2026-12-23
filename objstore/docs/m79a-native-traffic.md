# M7.9a.3: offline native read and update traffic and amplification

`bench_native_traffic` runs one bounded HDF5 workload through the native driver on a local
store and reports, per phase, three separate layers. It reuses the existing test hooks
(`native_test::trace`), the native replay library and the `smoke_fixture` style of genesis.
It needs `OBJSTORE_ENABLE_TEST_HOOKS=ON` and HDF5. It has no endpoint, credential or network
input, and it changes no production code.

## Reproduce

Use the build directory of [M7.9a](m79a-discovery.md) (hooks and HDF5 on, live read and
smoke off). From the workspace root:

```sh
B=build/hdf5/debug/m79a
grep -E '^OBJSTORE_LIVE_S3_(READ|SMOKE):BOOL=' "$B/CMakeCache.txt"  # both must be OFF
cmake --build "$B" -j3 &&
ctest --test-dir "$B" -j3 -R '^bench_native_traffic_' --output-on-failure &&
ctest --test-dir "$B" -j3 --output-on-failure && (
    set -e
    cd "$B"
    for policy in fixed hybrid; do
        export OBJSTORE_TEST_MAP="$policy"
        ./bench_native_traffic csv > "native_traffic_$policy.csv"
        ./bench_native_traffic amplification > "native_amplification_$policy.csv"
    done
)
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

## Amplification CSV (`amplification`)

The default and `csv` modes retain the M7.9a.2 format above. The separate report uses the same
measured cells, without timing. `policy` is `OBJSTORE_TEST_MAP` (default `fixed`). Each `scope`
is one read phase (`base_full`, `base_slab`, `new_full`, `new_slab`, `old_full`, `old_slab`)
or the entire `update` transaction. Reads exclude begin, open, close and release. The slab follows
the full read in the same session, not with a cold cache. The update includes begin, open, write,
close, decide, publish and release, so deferred puts count. Neither `pin` nor `end` contributes.

* `direction` selects `H5Dread` or `H5Dwrite` for `logical_calls` and `logical_bytes`.
* `get_calls`, `get_bytes`, `put_calls`, `put_bytes` and `stat_calls` count all store operations
  of each type in scope, including ref bodies and reads needed to update partial pages.
  `created_immutable_bytes` counts only newly created immutable objects, not duplicate submissions
  or the mutable ref. It is not total disk usage.
* `byte_amplification` is returned get bytes divided by logical read bytes for reads, or submitted
  put bytes divided by logical write bytes for the update. Opposite direction traffic is visible
  but excluded from the ratio. Zero logical bytes leave the field empty; zero transfer with a
  nonzero denominator gives zero.

`check` compares both amplification reports byte for byte. It also checks seven hand-counted
synthetic rows, including excluded open traffic, both directions, deferred work, duplicate puts,
ref bodies and zero denominators. No observed amplification value is a performance threshold.

## Repeated trials (`trials`, M7.9a.4)

```sh
./bench_native_traffic trials --measured N --warmup W
```

Both options are required, each once, in any order. `N` is the number of measured runs, 1 to
1000. `W` is the number of excluded warmup runs, 0 to 100. Values must be plain decimal digits.
Any other argument, a missing or repeated option, an out-of-range value or an unknown mode
prints a usage line to stderr and exits with status 2. The other modes reject extra arguments.

The benchmark runs the whole workload `W + N` times, each in a fresh scratch directory. The
first `W` runs are discarded from the statistics. Every run, warmup included, is compared with
the first run for logical, VFD and store counts and bytes, and for the amplification report.
Any difference fails the command. Timing is the only column allowed to differ.

Output columns: `run,phase,samples,min_ns,median_ns,p95_ns,max_ns`. There is one row per phase,
in workload order. The sample is the `elapsed` value of that phase (defined above) in each
measured run, so `samples` equals `N`.

* `min_ns`, `max_ns`: smallest and largest sample.
* `median_ns`: the middle sample of the sorted samples. For an even count, the mean of the two
  middle samples, rounded down.
* `p95_ns`: nearest rank. The sample at 1-based rank `ceil(0.95 * N)` of the sorted samples. No
  interpolation. With fewer than 20 samples it equals the maximum.

With small `N` these are descriptive numbers of a debug build on one machine, not confidence
intervals. A phase that is entered twice in one run adds both spans into one sample.

`check` also tests these definitions with known-answer inputs (odd and even counts, ties,
unsorted input, a single sample, the largest 64-bit values, the rank boundaries at 20 and 21
samples), the argument rejections, the per-phase aggregation, and that the accounting
comparison ignores time but detects a changed call count or byte count. It does not run
`trials` and asserts no timing value.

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
