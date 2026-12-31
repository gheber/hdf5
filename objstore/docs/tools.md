# Tools, scripts and benchmarks

This page lists every program and script that you run by hand in `objstore/`. For a first run start
with [getting started](getting-started.md). For status and rules see the [README](../README.md).

The status column distinguishes local examples checked in the plain Release build (**Run**), tools
or behavior described from source (**Code**), and operations that need real S3 (**Live**). Do not
run live operations without separate authorization.

| Tool | Purpose | Build target | Status |
| --- | --- | --- | --- |
| [`h5objstore`](#h5objstore) | Import a file into a store, export a commit | `h5objstore` | Run (local), Live (S3) |
| [`tools/list_commits.py`](#list-commits) | List every commit ID in a store; payload only with `--verbose` | none | Run (local, mocked S3), Live (S3) |
| [`libh5fd_objstore.so`](#read-only-plug-in) | Read a commit with stock HDF5 tools | `objstore_vfd_plugin` | Run |
| [`objperf`](#objperf) | Paired reads and local versioned writes | none (`g++` command) | Run |
| [`bench/offline_report.py`](#offline-report) | Validated report from two offline benchmarks | needs `bench_s3_discovery`, `bench_native_traffic` | Code |
| [`bench/workloads.py`](#workload-suite) | Synthetic read and lineage checks | needs `h5objstore`, plug-in, `h5dump`, `workload_child` | Run (synthetic) |
| [`bench/s3_report.py`](#pinned-s3-read-report) | One matched S3 read benchmark | `bench_s3_loopback` | Code (loopback), Live (S3) |
| [`tools/s3_contract.py`](#s3-bucket-policy-checker) | Generate and check a deny-only bucket policy | none | Code |
| [Other benchmarks](#other-benchmarks) | Map, store trace, memory, profiling | various | Code |
| [`tools/benchmark_s3.py`](#live-s3-programs) and live qualifiers | ROS3 comparison and write qualification | various | Live |

## Build the local tools

Use the full [Release build](getting-started.md#build) for the local examples. It uses shared
HDF5 2.4.0 and leaves S3, test hooks and live options off. Use a separate build directory for
benchmarks that require hooks or other options.

| Target or test | Needs |
| --- | --- |
| `h5objstore`, `objstore_vfd_plugin`, `objstore_vfd`, `workload_child` | `OBJSTORE_WITH_HDF5=ON`. The plug-in needs HDF5 2.4.0. |
| S3 support in the CLI, plug-in and adapter | `OBJSTORE_WITH_S3=ON` and the `aws-c-s3` CMake package. |
| `bench_s3_loopback`, `bench_native_traffic`, `native_n7_live_*` | `OBJSTORE_ENABLE_TEST_HOOKS=ON`, HDF5 and S3. |
| `bench_s3_discovery`, offline report | `OBJSTORE_LIVE_S3_SLOTS=ON`, which requires `OBJSTORE_LIVE_S3_WRITE=ON`. These switches only **build** the qualifiers. They do not run them. |
| `bench_map`, `bench_store_trace` | `OBJSTORE_BUILD_MAP_BENCH=ON` and test hooks `OFF`. |
| `shaw_append`, target `shaw_bench` | `OBJSTORE_BUILD_SHAW_BENCH=ON`, shared HDF5, Python with h5py. Runs all six Shaw workloads natively and as controls; see [bench/shaw/README.md](../bench/shaw/README.md). |

The examples use `$b` for the plain build, `$h5` for the shared HDF5 prefix, and `$work` for
example outputs. Run from the repository root. If you came from the getting-started guide, keep
your current values instead of resetting them; use fresh output paths for examples that refuse
existing files or directories.

```sh
b=/path/to/build/objstore
h5=/path/to/hdf5-install
export LD_LIBRARY_PATH="$h5/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"  # if needed at runtime
export PATH="$h5/bin:$PATH"
export HDF5_PLUGIN_PATH="$b/plugins"
work=$(mktemp -d)
```

`cmake --install` installs `h5objstore`, the transactional adapter and its header, but not the plug-in.
Use `$b/plugins` for the plug-in in these examples.

## h5objstore

```text
h5objstore import FILE STORE [--region REGION [--loopback-port PORT]]
h5objstore export STORE COMMIT OUTPUT [--width N] [--region REGION [--loopback-port PORT]]
```

Detail: [h5objstore](h5objstore.md). Local behavior:

- `import` prints the commit ID on standard output. Errors go to standard error with the prefix
  `h5objstore:` and exit code 1. A usage error also exits 1.
- `export` refuses an existing output path, a missing output directory, a bad commit length
  (`wrong hex length`), and a commit with an external base (`export requires a self-contained commit`).
- `--width` is 1 to 64 and defaults to 32. Local export is serial regardless of the requested width.
- Input must be a regular file. A directory or a store path as input fails with `not a regular file`.
- The import limit is 16 GiB. The tool writes a staging copy of the whole store under `TMPDIR`.

With `OBJSTORE_WITH_S3=ON`, `--region REGION` is required for both `import` to `s3://bucket/prefix`
and `export` from it. Do not use `--region` with a local store. `--loopback-port` is for the test
emulator only.

```sh
id=$("$b/h5objstore" import tools/test/testfiles/twithub.h5 "$work/store") &&
"$b/h5objstore" export "$work/store" "$id" "$work/copy.h5"
```

After the full build, the [local checks](getting-started.md#check-the-build) include
`h5objstore_local`. An S3 build also registers `h5objstore_loopback` if Python is available.

## List commits

```text
python3 objstore/tools/list_commits.py STORE [--region REGION] [--verbose]
```

`STORE` is a local store directory or `s3://bucket/prefix`. The tool prints the 64-digit ID of every
object stored as `commits/<id>`, sorted, one per line, and nothing else. By default it never reads a commit payload. It does not need a ref, so
it also lists commits that `h5objstore import` wrote without one (each import also stores its genesis
commit). It never writes.

- `--verbose` reads each commit and prints one line per commit with tab-separated fields: the full
  64-digit ID, the actual parent ID (`<none>` for a root commit) and the logical size in bytes. The size
  is the `eof` field of the [commit](store-format.md#commit), not the size of the stored object. Local
  reads open `commits/<id>`; S3 runs `aws s3api get-object` with a range of the maximum commit size, so
  it also needs `s3:GetObject`. Each object must hash (SHA-256) to its ID and must pass the commit
  header, CRC-32C and field checks of `decode_commit`, which the script repeats. Any failure, such as a
  digest mismatch, a short or long object or an invalid field, is an error with no standard output at
  all. Output is written only after every commit has been checked. The script does not check the pack,
  node or base objects that a commit refers to.

- Local: it lists the `commits/` directory of the store.
- S3: it runs `aws s3api list-objects-v2 --no-paginate` with the prefix `<prefix>/commits/` and follows
  `NextContinuationToken` page by page. It needs the AWS CLI on `PATH`, the CLI's own credentials and
  `s3:ListBucket`. `--region` is passed on to the CLI; without it the CLI configuration decides.
  A trailing slash on the prefix is ignored. The prefix must not be empty.
- Every key under `commits/` must be exactly 64 lowercase hex digits. Any other entry, a failed
  `aws` call or malformed output is an error: exit code 1, a `list_commits:` message on standard error
  and no standard output. A zero-byte `commits/` folder marker is ignored.
- Limits: it lists commits written by any branch, so it cannot tell which one is a branch tip. It does
  not check that the objects are valid. A listing is not atomic, so commits written during the run may
  be missed. `--region` is rejected for a local store. The loopback test port is not supported.
- Test: CTest case `list_commits` imports real files into a local store, and runs the S3 path against
  a fake `aws` that serves three pages and mocked `get-object` calls. It covers `--verbose` and
  malformed commits. It needs no AWS access.

## Read-only plug-in

`plugins/libh5fd_objstore.so` registers the driver `objstore` for stock tools and for
`H5Pset_driver_by_name`. Set `HDF5_PLUGIN_PATH` to the directory, then pass
`--vfd-name=objstore --vfd-info="commit=ID[;option...]"` to `h5dump`, `h5stat`, `h5ls` and similar tools
from the **same** HDF5 installation. The [local checks](getting-started.md#check-the-build) cover
`readonly_vfd_api` and `readonly_vfd_local`. The `local` and S3 `loopback` cases are registered only
when CMake finds matching `h5dump` and `h5stat`. Options, limits and the statistics line are in
[read-only plug-in](readonly-vfd.md).

## objperf

`objperf` has two modes. Detail and flags: [objperf](objperf.md).

**Build** (there is no CMake target). Use the plain Release build in `$b` with
`libobjstore_vfd.so`, `libobjstore_engine.a` and `libobjstore_store.a`. Its shared HDF5 in `$h5`
must have been built with `-DHDF5_ENABLE_ROS3_VFD=ON`, which requires the `aws-c-s3` CMake package
when building HDF5. `objperf` links against `H5Pset_fapl_ros3` even if you only run local examples,
so installing the header alone is not enough. `OBJSTORE_WITH_S3` can stay off for these examples.

This command writes `$work/objperf`:

```sh
g++ -std=c++23 -O2 -Wall -Wextra -I"$h5/include" -Iobjstore/include \
  objstore/tools/objperf.cpp objstore/tools/objperf_write.cpp -o "$work/objperf" \
  -L"$b" -L"$h5/lib" -Wl,-rpath,"$b:$h5/lib" \
  -lobjstore_vfd -lobjstore_engine -lhdf5 -lobjstore_store -lcrypto -pthread
```

**Paired reads** (**Run**). Sources are `sec2`, `ros3` (live S3, **Live**) or `objstore`. For
`objstore` give the store path and `--*-info="commit=ID;options"`:

```sh
"$work/objperf" --dataset=/g1/g1.1/dset1.1.1 --rows=4 --blocks=2 --stride=5 --repeats=2 \
  --a-vfd=sec2 --a-file=tools/test/testfiles/twithub.h5 \
  --b-vfd=objstore --b-file="$work/store" --b-info="commit=$id"
```

- Exit 0 means no HDF5 error and equal bytes. Exit 1 means an error or a byte difference. Exit 2
  means a bad argument. A missing plug-in path gives `cannot set file driver` and exit 1.
- Only integer and float datasets are supported. The selection must fit `--max-bytes`
  (default 64 MiB).
- Timers cover open and read only. Compare medians over several `--repeats` rather than relying on
  a single timing.
- You can compare two different commits. If the selected bytes differ, the tool reports a mismatch
  and exits 1.

**Local versioned writes** (**Run**). Put `--mode=write` first:

```sh
"$work/objperf" --mode=write --store="$work/native" --elements=65536 --updates=2 --update-elements=256
```

Defaults are 1,048,576 elements, 3 updates and 1,024 elements per update. The command prints one
`version=` line per commit, then `verified` lines, then `result verified=N ok`. The store directory must
not exist. It then holds `external/`, `journal/` and `store/` (see
[getting started](getting-started.md#transactional-update-lifecycle)). An existing directory fails with
`refusing to reuse existing directory` (exit 1), and an `s3://` path or `--update-elements=0` fails
with a usage message (exit 2).

## Offline report

`bench/offline_report.py` runs `bench_s3_discovery` (loopback emulator) and `bench_native_traffic`
(local store) for both map policies and validates the output. Detail:
[offline report](history/m79a-report.md). Use the Python standard library only. Set `bench_b` to a separate,
fully built directory with shared HDF5, S3, hooks, `OBJSTORE_LIVE_S3_WRITE` and
`OBJSTORE_LIVE_S3_SLOTS` enabled.
Leave the live read, smoke and benchmark options off; the runner checks for those live test and
benchmark binaries as well as the options.

```sh
bench_b=/path/to/build/objstore-bench
python3 -B objstore/bench/offline_report.py --build-dir "$bench_b" --output "$work/report" \
  --measured 1 --warmup 0
```

The report writes `discovery.csv`, `native_traffic_*.csv`, `native_amplification_*.csv`,
`native_trials_*.csv` and `manifest.json`. `manifest.json` is written last.

- The output directory must not exist. Remove a failed directory yourself.
- `--measured` is 1 to 100, `--warmup` 0 to 20. Add `--sweep`, `--locality`, `--scaling`, `--layout`,
  `--reads`, `--m79b` or `--history` for the larger suites described in
  [local workload characterization](history/m79b-workloads.md) and [history scaling](history/m79c-history.md).

Run one benchmark by hand with `bench_native_traffic MODE`. The mode list printed by an unknown mode is
`csv, amplification, trials, sweep, locality, scaling, layout, reads, history, adaptive, check`.
`bench_native_traffic check` is the CTest case `bench_native_traffic_{fixed,hybrid}`.

## Workload suite

`bench/workloads.py` builds two synthetic files (contiguous and compressed chunked), imports them,
reads selections with the plug-in and with stock `sec2`, and writes `results.jsonl` and
`manifest.json`. Detail, the ATL03 mode and replay mode: [workload suite](history/workloads.md).

```sh
python3 -B objstore/bench/workloads.py --output "$work/workloads" \
  --h5objstore "$b/h5objstore" --plugin-dir "$b/plugins" \
  --h5dump "$h5/bin/h5dump" --ld-library-path "$h5/lib" \
  --workload-child "$b/workload_child"
```

The synthetic run needs Python 3.10 or later with `h5py` and `numpy`, and HDF5 with DEFLATE support
for the compressed input. Check that the rows in `results.jsonl` have `"verified": true`. `--atl03`
needs a real ATL03 file. The `--replay` mode with `s3://` URIs reads S3 and is **Live** unless you pass
`--loopback-port`.

## Pinned S3 read report

`bench/s3_report.py` runs one matched read benchmark. Detail and results: [live S3 measurements](history/m79d-s3.md).
By default it uses loopback. Real S3 needs `--allow-live-s3-read`, a bucket, a region and a profile,
and a separate live build. **Do not use those flags without authorization.**

Use `$bench_b` from the offline report section, or another build configured from this worktree's
`objstore/` directory with `CMAKE_BUILD_TYPE=Release`, `OBJSTORE_WITH_HDF5=ON`,
`OBJSTORE_WITH_S3=ON` and `OBJSTORE_ENABLE_TEST_HOOKS=ON`. Leave the live read, smoke and benchmark
options off for loopback. The script checks these settings in `CMakeCache.txt` before running.

```sh
python3 -B objstore/bench/s3_report.py --build-dir "$bench_b" --output "$work/s3report"
```

## S3 bucket policy checker

`tools/s3_contract.py` is offline. It makes no network or AWS call. It prints a deny-only bucket policy
and checks an exported policy plus an evidence file against the same profile. Detail:
[offline storage contract](history/m83-storage-contract.md) and the docstring of the script.

```sh
python3 -B objstore/tools/s3_contract.py generate --bucket example-bucket \
  --account-id 123456789012 --region us-east-1 --prefix experiment/images --output "$work/policy.json"
python3 -B objstore/tools/s3_contract.py check --bucket example-bucket \
  --account-id 123456789012 --region us-east-1 --prefix experiment/images \
  --policy "$work/policy.json" --evidence "$work/evidence.json"
```

Supply `$work/evidence.json` from your own bucket review before using `check`. The checker requires
`lifecycle_absent` to be the boolean `true`, not a string or a false value.

- Exit 0 valid, 1 rejected, 2 usage error. `--output` creates the file exclusively: a second run fails
  with `cannot create exclusive output file`.
- The bucket name must be 3 to 63 lowercase DNS characters.
- The evidence file is a JSON object with `schema_version` 1, the bucket, account, region, prefix,
  `bucket_type` `general-purpose`, `versioning` `enabled` or `disabled`, and eight boolean flags that
  must all be `true`: `dedicated_bucket`, `dedicated_prefix`, `no_prefix_reuse`, `lifecycle_absent`,
  `replication_absent`, `control_plane_separated`, `bucket_owner_enforced`, `public_access_blocked`.
  The script trusts that file. It cannot see the real bucket.
- The policy only denies. It grants nothing. Callers still need their own read and write permissions.
  It does not change any production gate: the public S3 store stays read-only.
- Its test is the CTest case `native_s3_slots_contract` in a slots-enabled build.

## Other benchmarks

Each benchmark needs a build with specific switches.

| Program | How to run | What it does |
| --- | --- | --- |
| `bench_map` | `OBJSTORE_TRIALS=10 ./bench_map > map.csv` from the build directory | Local map policy benchmark. Needs `OBJSTORE_BUILD_MAP_BENCH=ON`, hooks off. See the [testing guide](testing.md#local-map-benchmark). |
| `bench_store_trace` | `bench_store_trace OUTPUT_DIR`, env `OBJSTORE_TRIALS`, `OBJSTORE_QUICK=1` | Store call traffic. Same switch. See [store profiles](history/m64-store.md). |
| `bench/memory.sh` | Run from a configured Ninja build directory | Memory probe. See [engine memory profile](history/m64-memory.md). |
| `bench/native_profile.sh`, `bench/native_flame.py` | `sh native_profile.sh BUILD_DIR`, then Callgrind | Instruction counts, not sampled time. See [native profiles](history/m64-native.md). |
| `bench_s3_pack_reads` | `bench_s3_pack_reads [--measure]` | Loopback pack read costs. Its CTest case runs without arguments. |
| `bench_s3_discovery` | `bench_s3_discovery [slots]` | Loopback slot discovery. Printed CSV with request counts. |

## Live S3 programs

These need real credentials, real buckets and separate authorization. They are not part of the
offline examples. Write tests can leave objects behind.

| Program | Gate |
| --- | --- |
| `tools/benchmark_s3.py` | Compares ROS3 with the objstore driver on a fixed team bucket and an AWS profile. The bucket name, region and profile are in the script. Not for general use. |
| `qualify_s3_write` | Build with `OBJSTORE_LIVE_S3_WRITE=ON`. Needs `--allow-live-s3-write BUCKET REGION`. See [writable qualification](history/m7-writable-qualification.md#m78-manual-live-qualification). |
| `qualify_s3_slots` | Build with `OBJSTORE_LIVE_S3_SLOTS=ON`. Needs `--allow-live-s3-slots BUCKET REGION`. |
| `bench_s3_live` | Build with `OBJSTORE_LIVE_S3_BENCH=ON`. Needs `--allow-live-s3-read BUCKET us-east-2`. |
| `test_store_s3_live_smoke`, `test_store_s3_live_read` | Opt-in CTest cases that skip (exit 77) unless a live key is set. |

The live ETag-reuse result and the open gates before any writable S3 are in
[writable qualification](history/m7-writable-qualification.md#what-this-does-and-does-not-show).
`h5objstore import s3://...` is the only tool here that writes real objects through the production code
path. See the cost and permission notes in [h5objstore](h5objstore.md#aws-s3-writes-real-objects-and-can-incur-charges).

## Related

- [getting started](getting-started.md): the end-to-end walk through.
- [README](../README.md): status and rules.
- [Transactional VFD](transactional-vfd.md), [read-only VFD](readonly-vfd.md), [S3 reads](history/m7-s3.md).
