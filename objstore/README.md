# HDF5 object store virtual file driver

The [object store VFD RFC](https://github.com/gheber/object-store-vfd-rfc)
starts with a 1 TiB HDF5 file in an object store. One researcher wants to
correct a few datasets, another wants to try a different processing step, and
other jobs still need the original. S3 cannot patch an object in place, and
copying the whole file for each small change is slow and expensive. This
prototype stores revisions as immutable commits and shares unchanged pages, so
pinned readers see the same bytes while another writer publishes a revision.

Start at the [documentation index](docs/README.md) to build the companion
project, import or export a snapshot with `h5objstore`, read a pinned commit
with stock HDF5 tools, or publish a transactional update to a local store. See the
[architecture overview](docs/architecture.md) for how the storage layers fit
together.

This is an experiment, not a release proposal. Its APIs and on-disk formats
are unstable, and this branch must not be merged into `develop` as a finished
feature. The public S3 store and the HDF5 plug-in are read-only. On both local
storage and S3, `h5objstore import` copies immutable objects and prints a commit
ID; it does not create or update a branch. S3 branch publication is a separate
experiment.

## Reproducibility record

| Item | Value |
| --- | --- |
| HDF5 repository | <https://github.com/gheber/hdf5> (fork of <https://github.com/HDFGroup/hdf5>) |
| Implementation branch | `feature/object-store-vfd` |
| HDF5 baseline commit | [`270a4259549911daf63527251a84ca59b3be128a`](https://github.com/HDFGroup/hdf5/commit/270a4259549911daf63527251a84ca59b3be128a) (`develop` on both remotes when the branch was created) |
| Governing charter | [`poc/CHARTER.md` at `8f02bb9`](https://github.com/gheber/object-store-vfd-rfc/blob/8f02bb9b90e330a68b76d19e6a140fdf884f6455/poc/CHARTER.md) (merged to `main` by pull request 7) |
| Governing RFC revision | [`e9a73e7`](https://github.com/gheber/object-store-vfd-rfc/tree/e9a73e7ddd3a536da63519f91e74da53d6af5aaa) |

The fixture commit `eafe22ba...` named in the RFC README pins the Onion test
files only. It is not the implementation baseline.

## Rules for this branch

- The HDF5 library sources stay unmodified. All new code lives under
  `objstore/` and builds as a separate CMake project against an HDF5 build of
  the baseline commit. If a private HDF5 interface appears necessary, record
  the smallest failing callback sequence first, as the charter requires.
- The HDF5 adapter (a public C VFD interface) stays separate from the byte
  storage engine, which must run reference byte traces without HDF5.
- C++23, CMake and CTest.
- Build output goes outside the repository working tree.

## Milestones

See the [documentation index](docs/README.md) for current guides and the
[tools and benchmarks reference](docs/tools.md). Milestone notes, benchmark
results and archived guides are indexed in [docs/history](docs/history/README.md).
The milestone test recipes below use
Debug builds to reproduce the checks with assertions and debugging symbols.
Debug is not a requirement for the VFD. [Getting started](docs/getting-started.md)
uses an optimized Release build; use Release for performance measurements.
Set the build type separately for HDF5 and the companion project, and record
both for benchmarks.

## Building and testing M2 without HDF5

From the repository root, choose a build directory outside the working tree:

```sh
b=/path/to/build/object-store-vfd-m2
cmake -S objstore -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Debug -DOBJSTORE_WITH_HDF5=OFF
cmake --build "$b" -j4 && ctest --test-dir "$b" --output-on-failure
```

To run a single seed or replay a saved failure prefix (starting at `OBJSTORE-TRACE 1`):

```sh
OBJSTORE_SEED=1 "$b/test_engine_differential"
"$b/test_engine_differential" /path/to/prefix.trace
```

## Building and testing the M3 transactional VFD

The [transactional VFD specification](docs/transactional-vfd.md) covers existing HDF5 images
on a local filesystem, not `H5Fcreate`. For the M3 test setup, start with a
cleanly closed, immutable `sec2` file and use M2 `create_genesis` to create an
initial commit and branch. The adapter reads pinned commits and branches.
`OS_UPDATE` takes a branch name and opens its current HDF5 image for editing.
`OS_FORK` takes an exact commit ID from the same local store and creates a new
branch at that commit without opening the HDF5 image, copying data, or making
another commit. The source need not already have a branch. To edit an older
commit, a local `h5objstore import` commit, or a supported local Onion import,
fork it first, then update the new branch. Keep any referenced external base
or sidecar available and immutable. See the [example of forking an imported
commit](docs/getting-started.md#fork-an-imported-commit).

Before `OS_UPDATE` or `OS_FORK`, call `os_store_bind_journal` with an existing
private journal directory outside the store, a stable namespace and a nonzero
lineage ID (32 hex digits). The store holds the lock until free. Readers need
no journal. For an update, flush only stages data. Call `os_close`, approve the
successful close with `os_decide`, then call `os_publish`. For a fork, call
`os_decide` and `os_publish` without an open or close. The fork publishes only
if the new branch name is unused. See [publication and recovery](docs/publication-recovery.md)
for recovery semantics and [S3 boundaries](docs/getting-started.md#s3-boundaries)
for remote access.

Install the baseline HDF5 shared C library (Debug) outside the working tree.
These commands use Linux with `pidfd_open` for restart tests, C and C++23
compilers, OpenSSL development files, CMake, CTest and Ninja. From the repository
root, set the paths to the HDF5 installation and a separate build directory:

```sh
h5=/path/to/hdf5-install
b=/path/to/build/object-store-vfd-m3
cmake -S objstore -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_PREFIX_PATH="$h5" -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON
cmake --build "$b" -j4 && ctest --test-dir "$b" --output-on-failure
```

`OBJSTORE_WITH_HDF5=ON` requires HDF5. If CMake cannot find HDF5, the default
`AUTO` omits the M0 probe, M3 adapter and M4 stock comparison. The full suite
includes store, engine, probe, native, Onion and publication tests. Hooks enable the native
acceptance cases and additional store tests. To run only native tests, add
`-R '^native_'` to CTest. See [instrumented restart tests](docs/transactional-vfd.md#instrumented-restart-tests)
for the separate Valgrind procedure.

### Installing the experimental C adapter

Use a separate build with test hooks disabled (the default). Run the C smoke
test before installing the shared library and header:

```sh
plain=/path/to/build/object-store-vfd-m3-plain
prefix=/path/to/objstore-install
cmake -S objstore -B "$plain" -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_PREFIX_PATH="$h5" -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=OFF
cmake --build "$plain" -j4 &&
ctest --test-dir "$plain" -R '^native_smoke_(fixed|hybrid)$' --output-on-failure --no-tests=error &&
cmake --install "$plain" --prefix "$prefix"
```

Include [objstore_vfd.h](include/objstore_vfd.h) and link with `-lobjstore_vfd`
and `-lhdf5`. Use both installations' include and library paths and make the
same shared libraries available at run time. The store and engine are private
to the adapter.

## Testing M4 Onion imports

Use the baseline shared HDF5 installation described above. From the repository
root, with `h5` set to that installation:

```sh
b=/path/to/build/object-store-vfd-m4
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
sizes and hashes in [corpus.sha256](tests/onion/corpus.sha256). Run
`"$b/test_onion_corpus" --manifest` to print them. Malformed inputs and sparse
wire cases above 4 GiB are not sent to stock; its v1 header decoder reads only
the low 32 bits of the 64-bit fields. No generated binaries are required.

## Testing M5 publication

With either build above, run `ctest --test-dir "$b" -R '^publication_' --output-on-failure`.
The [scripted store](tests/publication/scripted_store.hpp) records ref bytes and
conditions, delivery, backend changes and client observations separately.
`publication_hold_release` parks a request before delivery and then drops it.
`publication_hidden_win` loses the reply to a successful advance and moves the
branch again. In `publication_sibling_win`, a sibling wins while the first
request is parked. The client again sees an unknown outcome.

After the writer exits, a new process opens the persistent local store. The
[test oracle](tests/publication/recovery_oracle.hpp) uses the original branch,
operation and pinned head with its token, not the trace. It reads the current
head and walks validated parents without writing. The restart tests compare
`reconcile` with this oracle at walk limits one and two.

Checkpoint 2 adds the standalone [publication journal](include/objstore/publication_journal.hpp).
A caller prepares one ref body and condition, checks staged receipts in a ledger,
and persists an intent in a pre-existing durable private directory outside the
object store. This uses Linux directory locks, atomic no-replacement rename and
file and directory sync. The caller supplies a stable store namespace and lineage
ID and must retain the directory and the target graph. The journal accepts records
up to 4 MiB, with up to 4096 staged objects and 4096 bytes per opaque token or
version. A SHA-256 checksum detects damage; it does not authenticate the directory.

`publication_journal_*` covers fresh-process discovery, exact request bytes,
receipt verification, collisions, exclusive ownership, malformed records and
wrong bindings. Enable `OBJSTORE_ENABLE_TEST_HOOKS` for crash and syscall fault
injection. Temporary files never count as intents. A rollback that cannot be
proved durable fences the owner; incomplete inventory must block cleanup.
Scanning syncs the directory before reporting a complete inventory. It does
not send or certify an intent for replay.

[Store recovery](include/objstore/publication_recovery.hpp) requires the caller's
independent store binding and a locked journal. `reconcile` reads the branch
without writing it. Calling `retry_exact` authorizes one conditional submission,
not a rebase. Both reload the record and sync its file and directory. The retry
tests compare wire requests and exercise refusal and a delayed original that
wins against its retry.

`retire` checks the outcome again and removes the record only if it can prove
that publication won or lost. Cleanup errors do not change that verdict.
At E2, `create_genesis`, `fork_branch` and `session_t::open_branch_write` borrow
an open, bound `local_journal_t`. Keep it alive through the call or session.
The engine sends only after it durably installs the frozen request and staging
ledger. Keep the record and target graph until explicit store retirement.
The engine returns the operation ID in `publish_result_t::op`. Transactional callers
can read `os_info_t.operation` and `reason` with `os_info`. `journal_uncertain`
means no send, but an intent may survive. Like unknown delivery, this returns
`OS_UNKNOWN` and blocks abort and free. Only unknown delivery permits `os_detach`
after closing all borrows. Success permits free, not journal cleanup.

Run `ctest --test-dir "$b" -R '^engine_(preparation|publication)$' --output-on-failure`
to check the engine gate. Enable `OBJSTORE_ENABLE_TEST_HOOKS` for installation
and rollback faults. With HDF5 and hooks enabled, run `ctest --test-dir "$b" -R '^native_n7_live_' --output-on-failure` for live updates and forks.

After unknown delivery, call `os_reconcile(t, limit, &proof)` with a positive
walk limit to check the outcome without writing. Only `os_retry_exact(t, &proof)`
authorizes another send. It checks the original evidence and branch condition
again. Neither call permits recovery from `journal_uncertain` or retires the
intent. See [live recovery](docs/publication-recovery.md#e4-live-recovery).

## Testing M6 map policies

M6.1 adds `os_begin_with_map` to the [C adapter](include/objstore_vfd.h).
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

Set `b` to the standalone M2 and integrated M3 build directories above in
turn. Run the full suite in each:

```sh
cmake --build "$b" -j4 && ctest --test-dir "$b" -j4 --output-on-failure
```

For focused checks after building, run the first command in either build.
The second requires HDF5 and `OBJSTORE_ENABLE_TEST_HOOKS=ON`.

```sh
ctest --test-dir "$b" -R '^(engine_(extents|map_comparison|replay_.*|differential_.*)|onion_(import|corpus))$' --output-on-failure --no-tests=error
ctest --test-dir "$b" -R '^native_(smoke|mixed_types|n[123]_.*)_(fixed|hybrid)$' --output-on-failure --no-tests=error
```

M6.2 checks complete old node and pack bytes (or the external sidecar) after
both transitions. `onion_corpus` checks adjacent 2 KiB pages on import, after
a one-byte edit and after a full rewrite. `native_mixed_types` compares raw,
metadata and mixed callback writes with a direct engine write. After reopening,
it reads aligned and unaligned ranges without hints and checks the stored node
and commit bytes against an encoding that uses no memory types. Only the branch
and operation ID vary between publications, so the commit checksums and IDs can
differ. The native N1 isolation, N2 address reuse and N3 restart cases run
under both policies. CTest sets `OBJSTORE_TEST_MAP` for these cases, including
child processes. This is not an adapter configuration variable.

### M6.3 local map benchmark

From the repository root, use an external Release directory and the shared
HDF5 installation `h5` above. Record its build type separately: the baseline
Debug library stays Debug even when this project uses Release.

```sh
b=/path/to/build/object-store-vfd-m63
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

Each driver runs one cumulative history: write 4 MiB aligned to 1 MiB, edit a
64-byte hyperslab, create 256 groups, extend an empty dataset to 4 MiB with
64 KiB chunks, repeat with deflate level 4 if available, then delete and
recreate the dense dataset at 1 MiB. Transactional drivers also fork the dense
revision before editing main. Reopens check the changed data or groups and
fork isolation. The smoke fixture checks all four initial spans for hybrid
promotion versus fixed leaves, then the edited leaf and its untouched neighbor.

`elapsed_ns` measures steady-clock wall time from transaction and file access
setup through HDF5 close and, for transactional writes, approval and publication.
Fork measures only transaction begin through publication. Genesis, input
generation, verification, storage inspection and transaction free are outside
timing. Controls include file close but have no equivalent journal or branch
publication. Onion uses the latest revision with 4 KiB pages. These are local
measurements, not equal durability comparisons or remote request estimates.

Each CSV row reports trial, execution order, seed, driver, phase and elapsed
time. Native node and pack counts and file lengths are cumulative across all
revisions, not allocated blocks or upload traffic. They exclude the base,
commits, refs and journal. `extents` counts native extent slots in the current
two-level map. Control rows leave these storage fields blank.

## Testing the M0 probe

To select only the probe tests in the M3 build, run:

```sh
ctest --test-dir "$b" -E '^(store_|engine_|native_|onion_|publication_)' --output-on-failure
```

The probe driver stores bytes in an ordinary local file and records every
callback HDF5 makes. Tests assert on both the file contents and that trace.
Cases that can leave HDF5 in a damaged state run in forked child processes.

## Testing M7.6 writable qualification

Needs `-DOBJSTORE_WITH_S3=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON`. Run
`ctest --test-dir "$b" -R '^store_s3_writable_' --output-on-failure`. The cases cover conditional create,
competing `If-Match` replacement, stale and ABA writers, lost replies with readback reconciliation, and
negative controls (broken servers, content-derived tokens). The server is a loopback emulator and the write
path is test-only; the public S3 store remains read-only. Passing is evidence about the client and the
harness, not about live S3, bucket policy or IAM. See the
[remaining live gates](docs/history/m7-writable-qualification.md#what-this-does-and-does-not-show), also summarized in [S3 boundaries](docs/getting-started.md#s3-boundaries).
