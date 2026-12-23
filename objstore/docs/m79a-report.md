# M7.9a.5: consolidated offline benchmark report

`bench/offline_report.py` is one command that runs the offline benchmarks of
[M7.9a](m79a-discovery.md) and [M7.9a.3/.4](m79a-native-traffic.md) and writes a validated
report directory. It uses only the Python standard library. It has no endpoint, credential or
network input, and it changes no production code.

## Run

Use an existing build with test hooks, HDF5 and slots on. The runner requires live read,
smoke and benchmark switches off in `CMakeCache.txt`. It also refuses `test_store_s3_live_read`,
`test_store_s3_live_smoke` or `bench_s3_live` in the build directory. Keep the
[M7.9d live build](m79d-s3.md) separate. Choose a new report directory. From the workspace root:

```sh
B=build/hdf5/debug/m79a
grep -E '^OBJSTORE_LIVE_S3_(READ|SMOKE|BENCH):BOOL=' "$B/CMakeCache.txt"   # all three must be OFF
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/reports/m79a5-$(date -u +%Y%m%dT%H%M%SZ)" --measured 5 --warmup 1
```

Bounds: `--measured` 1 to 100 (default 5), `--warmup` 0 to 20 (default 1). They are tighter than
the benchmark limits so that a report stays short.

## What it runs

Seven commands, one at a time, in a scratch directory inside the report directory, with a minimal
environment (`LC_ALL`, `PATH`, `LD_LIBRARY_PATH` if set, and `OBJSTORE_TEST_MAP` for the native
runs). Nothing else is inherited. Each must exit 0 with empty stderr.

| Output file | Command |
|---|---|
| `discovery.csv` | `bench_s3_discovery` (IPv4 loopback emulator) |
| `native_traffic_{fixed,hybrid}.csv` | `bench_native_traffic csv` |
| `native_amplification_{fixed,hybrid}.csv` | `bench_native_traffic amplification` |
| `native_trials_{fixed,hybrid}.csv` | `bench_native_traffic trials --measured N --warmup W` |

## Validation (before any file is kept)

* Discovery: exactly the cases 0, 1, 10 and 100 slots, in order, each with a setup and a get_ref
  row. Counts of GET, HEAD and PUT, request and response bytes, and the selected slot are checked
  against the sizes in the M7.9a document. Elapsed times must be positive. No speed threshold.
* Traffic csv: exact header, plain integers, no duplicate rows, the full ordered phase list, the
  logical read and write calls and bytes of the workload, exactly one `put_ref` and it is in
  `update_publish`, no store put or VFD write in a read phase, stored bytes only on immutable puts.
* Amplification: the seven scopes in order, the policy column, and every count and ratio
  recomputed from the csv rows of the same policy (accounting cross-check).
* Trials: the full ordered phase list, `samples` equal to `--measured`, and
  `min <= median <= p95 <= max`.
* Both policies must show identical logical calls.

Timing columns are reported as the benchmarks produce them and are never checked against a limit.

## Output and completeness

Files are created exclusively (`open(..., "x")`); an existing output directory is refused and
nothing in it is touched. The csv files are written only after every check passes.
`manifest.json` is written last, through a temporary name and an atomic rename, so its presence
means the report is complete. A failed run leaves no manifest (and no csv unless the failure came
after validation). Remove a failed directory by hand.

The manifest records: schema, start and end UTC, the runner invocation, parameters, build
directory, build type, the live switch values, test-hook setting, SHA-256 of `CMakeCache.txt`,
git commit, branch and dirty flag of the source tree, path, size and SHA-256 of both benchmark
executables, SHA-256 of the runner, Python version, host system, kernel release, machine and CPU
count, every command with its exit status and duration, and the size and SHA-256 of every output
file. It records no environment variables and no credentials. Digests describe the files as they
were when the report ran; they do not prove the build matches the source.

## Limits

The numbers are those of a debug build on one machine against a local store and a loopback
emulator. They are not S3 measurements. The commit and dirty flag describe the source tree at
report time, not at the time the binaries were built.

## Regression test

`tests/bench/test_offline_report.py` runs under CTest as `bench_offline_report` (needs Python 3
and the slots build). It runs the real runner once with `--measured 2 --warmup 1` and checks the
file set, digests, manifest ordering and the absence of credentials from a poisoned environment.
It then checks the refusal to overwrite, argument bounds, live switch and live executable
refusals, and that a failing child or invalid output leaves no manifest.
