# Building and testing

This page holds the build and test recipes for the object store VFD. It covers correctness
tests. A passing test is not a measurement; see [performance](performance.md) and
[benchmark results](benchmark-results.md) for those, and the
[versioned qualification plan](versioned-qualification.md) for the planned comparison workloads. For a first
build and a guided tour, use [getting started](getting-started.md). For benchmarks and
scripts, see the [tools reference](tools.md).

The recipes use Debug builds, which keep assertions and debugging symbols. Debug is not
a requirement for the VFD. Getting started uses an optimized Release build, and Release is
the right choice for performance measurements. Set the build type separately for HDF5 and
for the companion project, and record both for benchmarks.

## Build and test without HDF5

From the repository root, choose a build directory outside the working tree:

```sh
b=/path/to/build/object-store-vfd-nohdf5
cmake -S objstore -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DOBJSTORE_WITH_HDF5=OFF
cmake --build "$b" -j4 && ctest --test-dir "$b" --output-on-failure
```

To run a single seed or replay a saved failure prefix (starting at `OBJSTORE-TRACE 1`):

```sh
OBJSTORE_SEED=1 "$b/test_engine_differential"
"$b/test_engine_differential" /path/to/prefix.trace
```

## Build and test the transactional VFD

The [transactional VFD specification](transactional-vfd.md) covers existing HDF5 images
on a local filesystem, not `H5Fcreate`. For the test setup, start with a
cleanly closed, immutable `sec2` file and use the engine's `create_genesis` to create an
initial commit and branch. The adapter reads pinned commits and branches.
`os_begin` with `OS_UPDATE` selects a branch, and `os_open` then opens its current
HDF5 image for editing. `OS_FORK` takes an exact commit ID from the same local store.
It creates a new branch at that commit. It does not open the image, copy data or
write a commit. The source need not already have a branch. To edit an older
commit, a local `h5objstore import` commit, or a supported local Onion import,
fork it first, then update the new branch. Keep any referenced external base
or sidecar available and immutable. See the [example of forking an imported
commit](getting-started.md#fork-an-imported-commit).

Before `OS_UPDATE` or `OS_FORK`, bind a private journal directory with
`os_store_bind_journal`. An update then runs `os_begin`, `os_open`, `os_close`,
`os_decide` and `os_publish`. A fork runs `os_begin`, `os_decide` and `os_publish`,
with no open or close. If `os_publish` returns `OS_UNKNOWN`, see
[live recovery](publication-recovery.md#e4-live-recovery).
[Publication and recovery](publication-recovery.md) describes the journal and the
transaction states. [S3 boundaries](getting-started.md#s3-boundaries) covers remote access.

Install the HDF5 shared C library (Debug) outside the working tree.
These commands use Linux with `pidfd_open` for restart tests, C and C++23
compilers, OpenSSL development files, CMake, CTest and Ninja. From the repository
root, set the paths to the HDF5 installation and a separate build directory:

```sh
h5=/path/to/hdf5-install
b=/path/to/build/object-store-vfd-hdf5
cmake -S objstore -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_PREFIX_PATH="$h5" -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON
cmake --build "$b" -j4 && ctest --test-dir "$b" --output-on-failure
```

`OBJSTORE_WITH_HDF5=ON` requires HDF5. If CMake cannot find HDF5, the default
`AUTO` omits the probe, the transactional adapter and the stock comparison. The full suite
includes store, engine, probe, native, Onion and publication tests. Hooks enable the native
acceptance cases and additional store tests. To run only native tests, add
`-R '^native_'` to CTest. See [instrumented restart tests](transactional-vfd.md#instrumented-restart-tests)
for the separate Valgrind procedure.

### Installing the experimental C adapter

Use a separate build with test hooks disabled (the default). Run the C smoke
test before installing the shared library and header:

```sh
plain=/path/to/build/object-store-vfd-plain
prefix=/path/to/objstore-install
cmake -S objstore -B "$plain" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_PREFIX_PATH="$h5" -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=OFF
cmake --build "$plain" -j4 &&
ctest --test-dir "$plain" -R '^native_smoke_(fixed|hybrid)$' --output-on-failure --no-tests=error &&
cmake --install "$plain" --prefix "$prefix"
```

Include [objstore_vfd.h](../include/objstore_vfd.h) and link with `-lobjstore_vfd`
and `-lhdf5`. Use both installations' include and library paths and make the
same shared libraries available at run time. The store and engine are private
to the adapter.

## Onion import tests

Use the shared HDF5 installation described above. From the repository
root, with `h5` set to that installation:

```sh
b=/path/to/build/object-store-vfd-onion
cmake -S objstore -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_PREFIX_PATH="$h5" -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON
cmake --build "$b" -j3 && ctest --test-dir "$b" --output-on-failure
```

Run `ctest --test-dir "$b" -R '^onion_stock$' -V --no-tests=error` for the
per-revision comparisons. Each case imports a separate commit and writes its
`export_commit` stream to a standalone file. Revision 0 must match the canonical
file. Positive revisions must match a fresh read-only stock Onion VFD stream
through logical EOF, including gaps and partial pages. A separate `sec2` reopen
checks the objects, attributes and dataset values, not just file readability.

- `tst_onion_objs.h5`: public revisions 0 through 6, including creation and
  deletion of `DS2`, `file_attribute` and `new_group`.
- Generated `unaligned` and `shortened`: revisions 0 and 1, including a sparse
  extension and an EOF below the canonical size.
- Generated `scratch`, `adjacent` and `scattered`: revision 1 only. The
  `ONIONEOF` marker is for stock only. The last two layouts represent the same
  1 MiB image with different physical ordering of 4 KiB pages.

`onion_parser`, `onion_import` and `onion_corpus` also run without HDF5.
The corpus checks generated images against flat byte expectations and pins
sizes and hashes in [corpus.sha256](../tests/onion/corpus.sha256). Run
`"$b/test_onion_corpus" --manifest` to print them. Malformed inputs and sparse
wire cases above 4 GiB are not sent to stock; its v1 header decoder reads only
the low 32 bits of the 64-bit fields. No generated binaries are required.

## Publication and recovery tests

[Publication and recovery](publication-recovery.md) describes the behavior under test and
lists the [qualification tests](publication-recovery.md#qualification) in detail. With either
build above, run the tests that need no HDF5:

```sh
ctest --test-dir "$b" -R '^(publication_|engine_(preparation|qualification|restart|publication)$)' --output-on-failure --no-tests=error
```

The `publication_hold_release`, `publication_hidden_win`, `publication_sibling_win` and
`publication_retry_*` tests use a [scripted store](../tests/publication/scripted_store.hpp) and a
[recovery oracle](../tests/publication/recovery_oracle.hpp). The `publication_journal_*` tests
cover the journal without either. Enable `OBJSTORE_ENABLE_TEST_HOOKS` to add the journal crash
and fault injection cases. With HDF5 and hooks enabled, this command runs the
live update and fork tests:

```sh
ctest --test-dir "$b" -R '^native_n7_live_' --output-on-failure --no-tests=error
```

## Map policy tests

`os_begin_with_map` belongs to the [C adapter](../include/objstore_vfd.h).
It takes the same arguments as `os_begin`, with `OS_MAP_FIXED` or
`OS_MAP_HYBRID` immediately before the output pointer. **`os_begin` still
selects `OS_MAP_FIXED`.** The policy controls how a writer builds the map.
Readers can open either layout. The engine and Onion importer default to
`map_policy_t::fixed`.

Hybrid can represent a logically aligned run of 256 consecutive 4 KiB pages
in one pack or sidecar as a 1 MiB extent. A partial replacement splits the
extent into page mappings. A full contiguous replacement can form an extent
again. Other page sizes retain their geometry and use page mappings. Neither
the HDF5 free space map nor callback memory types select this policy.

Run the full suite twice: once in the build without HDF5 and once in the build with HDF5.

```sh
cmake --build "$b" -j4 && ctest --test-dir "$b" -j4 --output-on-failure
```

For focused checks after building, run the first command in either build.
The second requires HDF5. Without `OBJSTORE_ENABLE_TEST_HOOKS=ON`, only its
`native_smoke_*` cases match.

```sh
ctest --test-dir "$b" -R '^(engine_(extents|map_comparison|replay_.*|differential_.*)|onion_(import|corpus))$' --output-on-failure --no-tests=error
ctest --test-dir "$b" -R '^native_(smoke|mixed_types|n[123]_.*)_(fixed|hybrid)$' --output-on-failure --no-tests=error
```

The tests check complete old node and pack bytes (or the external sidecar) after
both transitions. `onion_corpus` checks adjacent 2 KiB pages on import, after
a one-byte edit and after a full rewrite. `native_mixed_types` compares raw,
metadata and mixed callback writes with a direct engine write. After reopening,
it reads aligned and unaligned ranges without hints and checks the stored node
and commit bytes against an encoding that uses no memory types. Publications differ only
in branch and operation ID, so the test does not compare commit checksums or IDs. The `native_n1_*`, `native_n2_*` and `native_n3_*` cases (reader isolation, address reuse
and restart) run under both policies. CTest sets `OBJSTORE_TEST_MAP` for these cases, including
child processes. This is not an adapter configuration variable.

### Local map benchmark

From the repository root, use an external Release directory and the shared
HDF5 installation `h5` above. Record its build type separately: the baseline
Debug library stays Debug even when this project uses Release.

```sh
b=/path/to/build/object-store-vfd-mapbench
cmake -S objstore -B "$b" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$h5" \
      -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=OFF -DOBJSTORE_BUILD_MAP_BENCH=ON
cmake --build "$b" -j4 && ctest --test-dir "$b" -j4 --output-on-failure
(cd "$b" && OBJSTORE_TRIALS=10 ./bench_map > map.csv)
```

CTest runs one smoke trial with no speed threshold. Run measurements alone on
the filesystem of interest. The executable uses the working directory for
scratch files and defaults to six trials. Discard partial CSV on failure.
Each trial copies one closed sec2 base into fresh directories and reuses the
same seeded bytes. Fixed and hybrid alternate first place. The sec2 and stock
Onion controls follow, also alternating. Compare matching phases within a
trial. There is no cache eviction or warm-up exclusion.

Each driver runs one cumulative history in these steps:

1. Write 4 MiB aligned to 1 MiB.
2. Edit a 64-byte hyperslab.
3. Create 256 groups.
4. Extend an empty dataset to 4 MiB with 64 KiB chunks.
5. Repeat step 4 with deflate level 4, if available.
6. Delete and recreate the dense dataset at 1 MiB.

Transactional drivers also fork the dense revision before editing main. Reopens check the changed data or groups and
fork isolation. The smoke fixture checks all four initial spans for hybrid
promotion versus fixed leaves, then the edited leaf and its untouched neighbor.

`elapsed_ns` is steady-clock wall time. It starts at transaction and file access
setup and stops at HDF5 close. For transactional writes, it also includes approval
and publication. Fork measures only transaction begin through publication. Genesis, input
generation, verification, storage inspection and transaction free are outside
timing. Controls include file close but have no equivalent journal or branch
publication. Onion uses the latest revision with 4 KiB pages. These are local
measurements, not equal durability comparisons or remote request estimates.

Each CSV row reports trial, execution order, seed, driver, phase and elapsed
time. Native node and pack counts and file lengths are cumulative across all
revisions, not allocated blocks or upload traffic. They exclude the base,
commits, refs and journal. `extents` counts native extent slots in the current
two-level map. Control rows leave these storage fields blank.

## Probe tests

To select only the probe tests in the HDF5 build, run:

```sh
ctest --test-dir "$b" -R '^(lifecycle|fapl_counts|close_degree|cmp_binding|mem_types|semi_close_release|sticky_errors|eof_eoa|bounds|reuse_.*)$' --output-on-failure --no-tests=error
```

The probe driver stores bytes in an ordinary local file and records every
callback HDF5 makes. Tests assert on both the file contents and that trace.
Cases that can leave HDF5 in a damaged state run in forked child processes.

## S3 writable qualification tests

Needs `-DOBJSTORE_WITH_S3=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON` and the `aws-c-s3` CMake
package. In a build with both switches, run
`ctest --test-dir "$b" -R '^store_s3_writable_' --output-on-failure --no-tests=error`. The cases cover conditional create,
competing `If-Match` replacement, stale and ABA writers, lost replies with readback reconciliation, and
negative controls (broken servers, content-derived tokens). The server is a loopback emulator and the write
path is test-only; the public S3 store remains read-only. Passing is evidence about the client and the
harness, not about live S3, bucket policy or IAM. See the
[remaining live gates](history/m7-writable-qualification.md#what-this-does-and-does-not-show), also summarized in [S3 boundaries](getting-started.md#s3-boundaries).

## Offline Release build with S3 enabled

This configuration builds the S3 store, test hooks and the loopback S3 tests in Release mode. It
contacts no network service. Keep the `OBJSTORE_LIVE_S3_*` switches OFF to avoid building live
programs; they need runtime opt-in anyway and are never part of an offline run. Use `aws-c-s3` and a
ROS3-enabled HDF5 in `CMAKE_PREFIX_PATH`.

```sh
b=/path/to/build/object-store-vfd-release-s3
cmake -S objstore -B "$b" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$h5;$crt" \
      -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_WITH_S3=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON
cmake --build "$b" --parallel 6 && ctest --test-dir "$b" --output-on-failure
```
