# Getting started with the object store VFD

This guide takes you from a clean checkout to five tasks: import a local HDF5 file, read it back
with stock HDF5 tools, export it, publish a transactional update, and know where S3 stops. It is an
experiment, not a release feature. Read the [branch README](../README.md) for its status and rules. For the other programs in this directory see [tools and scripts](tools.md).

The default path is local: it needs no network or credentials. The S3 section describes optional
behavior; it does not ask you to run against a live bucket.

## Choose a path

| You want to | Use | Needs | Section |
| --- | --- | --- | --- |
| Copy a closed `.h5` file into a store and get it back byte for byte | `h5objstore import` and `export` | `h5objstore` | [Import and export](#import-and-export-a-local-file) |
| Read a stored commit with `h5dump`, `h5stat` or your own C program | `objstore` driver plug-in | `libh5fd_objstore.so`, HDF5 2.4.0 | [Read with the plug-in](#read-a-commit-with-the-plug-in) |
| Write new versions of a dataset and keep all of them | C adapter `objstore_vfd` | `libobjstore_vfd.so`, a lineage with a branch | [Transactional update](#transactional-update-lifecycle) |
| Use S3 | Same tools, with limits | S3 build, AWS CRT | [S3 boundaries](#s3-boundaries) |

## Build

You need Linux, CMake 3.20 or later, Ninja, C and C++23 compilers, OpenSSL development files, and
an installed **shared** HDF5 C library. Use HDF5 2.4.0 for this guide: the plug-in is built only
for that version. Use `h5dump` and `h5stat` from the same prefix so the tools and plug-in load the
same `libhdf5`. If you also want to build `objperf`, use an HDF5 installation built with
`HDF5_ENABLE_ROS3_VFD=ON` (see [tools and scripts](tools.md#objperf)).

Run from the repository root and keep using the same shell. Put the build directory outside the
working tree.

```sh
h5=/path/to/hdf5-install            # contains lib/libhdf5.so and bin/h5dump
b=/path/to/build/objstore           # new directory, outside the repository
cmake -S objstore -B "$b" -G Ninja -DCMAKE_BUILD_TYPE=Release \
      -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_WITH_S3=OFF \
      -DOBJSTORE_ENABLE_TEST_HOOKS=OFF -DCMAKE_PREFIX_PATH="$h5" &&
cmake --build "$b" --parallel 4
```

Build the default target, not just the three tools: CTest also needs the test executables.

| Option | Default | Effect |
| --- | --- | --- |
| `OBJSTORE_WITH_HDF5` | `AUTO` | `ON` requires a shared HDF5 C package and fails configuration if it is not found. If `AUTO` cannot find it, CMake prints a status message and skips the HDF5-dependent targets, including the CLI, plug-in and adapter. Use `ON` for this guide. |
| `OBJSTORE_WITH_S3` | `OFF` | Adds S3 to the CLI, the plug-in and the adapter. Needs the `aws-c-s3` CMake package: add its install prefix to `CMAKE_PREFIX_PATH` (separate entries with `;`). |
| `OBJSTORE_ENABLE_TEST_HOOKS` | `OFF` | Leave off for this guide. Use a separate build for tests and benchmarks that need hooks. |
| `OBJSTORE_LIVE_S3_*` | `OFF` | Build manual qualifiers that talk to real S3. You do not need them. |

What you get:

| Artifact | Path in `$b` | Purpose |
| --- | --- | --- |
| `h5objstore` | `h5objstore` | Import and export CLI. Installed by `cmake --install`. |
| Read-only plug-in | `plugins/libh5fd_objstore.so` | Driver `objstore` for stock tools. Not installed by `cmake --install`. |
| Transactional adapter | `libobjstore_vfd.so`, header [objstore_vfd.h](../include/objstore_vfd.h) | C API with writes. Installed by `cmake --install`. |

The examples use the build outputs directly.

### Check the build

After the full build succeeds, run the local checks below. The CLI and plug-in tests need Python
3.7 or later, and `readonly_vfd_local` needs the matching `h5dump` and `h5stat`. With these
prerequisites, expect five tests.

```sh
ctest --test-dir "$b" -R '^(h5objstore_local|readonly_vfd_(api|local)|native_smoke_(fixed|hybrid))$' \
      --output-on-failure --no-tests=error
```

These checks need neither S3 nor test hooks. For the instrumented tests, use a separate build as
described in the [testing guide](testing.md#build-and-test-the-transactional-vfd).

## Import and export a local file

Use a closed, self-contained, regular HDF5 file that nothing changes while you import. The full
rules and limits (16 GiB, user blocks, external files) are in [h5objstore](h5objstore.md).

```sh
export LD_LIBRARY_PATH="$h5/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"  # if needed at runtime
work=$(mktemp -d)
file=tools/test/testfiles/twithub.h5
id=$("$b/h5objstore" import "$file" "$work/store") && echo "$id"
"$b/h5objstore" export "$work/store" "$id" "$work/copy.h5" && cmp "$file" "$work/copy.h5" && echo identical
```

On success, `import` prints one 64-digit lowercase hexadecimal commit ID on standard output. The
new store has `commits`, `nodes`, `packs` and an empty `refs` directory. `cmp` should find no
difference.

Facts to keep in mind:

- **Save the commit ID.** Import copies immutable objects but publishes no branch in the destination.
  In a new store there is no `main` and no "latest" lookup.
- **The ID is not derived from file content alone.** Reimporting the same file can produce a new
  commit ID without changing the exported bytes. Import does not replace existing commits or move
  refs.
- **Export never replaces.** A second export to an existing path fails with `output exists`.
- **Export needs space and a writable directory.** It creates a private staging directory next to the
  output and then links the result into place. A missing or read-only output directory fails with
  `cannot create private staging directory`. Import uses `TMPDIR`; an invalid `TMPDIR` fails with a
  `temp_directory_path` error.
- **Local export is serial.** `--width N` (1 to 64, default 32) matters only for S3. `--width 0`
  fails with `invalid width`.
- **Only self-contained commits export.** A commit made by the transactional adapter on a base file fails
  with `export requires a self-contained commit`. Read such a commit with the plug-in instead.

## Read a commit with the plug-in

```sh
export PATH="$h5/bin:$PATH"
export HDF5_PLUGIN_PATH="$b/plugins"
h5dump --vfd-name=objstore --vfd-info="commit=$id" -H "$work/store"
h5dump --vfd-name=objstore --vfd-info="commit=$id" -d /g1/g1.1/dset1.1.1 -s 2,3 -c 2,3 "$work/store"
h5stat --vfd-name=objstore --vfd-info="commit=$id" "$work/store"
```

The file name is the store directory. `commit=` takes the exact ID. The selection should show
`(2,3): 6, 8, 10,` and `(3,3): 9, 12, 15`, the values in the source file.

Rules the driver enforces:

- A commit ID of the wrong length or an unknown ID fails at open (`unable to open file`).
- `region=` on a local path is an open error. S3 options never apply to local stores.
- Without `HDF5_PLUGIN_PATH` HDF5 cannot register the driver, so `H5Pset_driver_by_name` fails.
- The reader is read-only, takes no lock and creates no file. It does not collect HDF5 external files.

From C, call `H5Pset_driver_by_name(fapl, "objstore", "commit=<id>;options")` and keep that property
list, because `H5Fget_access_plist` does not return the string. All tuning options (`validation`,
`cache_bytes`, `locality`, `prefetch_bytes`, `concurrency`, `readahead`) and the statistics line you get
with `HDF5_OBJSTORE_STATS=1` are in [read-only plug-in](readonly-vfd.md). Two warnings from there apply
here: `validation=reuse` trades integrity checks for speed and is not for auditing a store, and all
tuning options are experimental.

Compare a store read with the original file by using `objperf`. It reads the same selection from
two sources, in alternating order, and exits 1 on any error or byte difference. Use the build
command in [tools and scripts](tools.md#objperf) with the current `$h5`, `$b` and `$work` to create
`$work/objperf`. Keep `HDF5_PLUGIN_PATH` set as above.

```sh
"$work/objperf" --dataset=/g1/g1.1/dset1.1.1 --rows=4 --blocks=2 --stride=5 --repeats=2 \
  --a-label=sec2 --a-vfd=sec2 --a-file="$file" \
  --b-label=objstore --b-vfd=objstore --b-file="$work/store" --b-info="commit=$id"
```

On success the last line is `result errors=0 mismatches=0 ok`. Timings vary. See [objperf](objperf.md).

## Transactional update lifecycle

The transactional adapter keeps versions by publishing commits to a branch. `OS_UPDATE` needs an existing
branch, so it cannot open `main` in a freshly imported store. A local import can still seed a
writable lineage: use `OS_FORK` to publish a branch pointing at the imported commit, then use
`OS_UPDATE` on that branch. See [Fork an imported commit](#fork-an-imported-commit) below.

For a separate example, `objperf --mode=write` creates a local lineage with a `main` branch and
writes `/data` in version 0. Each update overwrites a range.

```sh
"$work/objperf" --mode=write --store="$work/native" --elements=4096 --updates=1 --update-elements=16
```

The target must not exist (the command refuses even an empty directory) and its parent must exist. It
creates three directories:

| Directory | Holds | Keep |
| --- | --- | --- |
| `external/` | `base.h5`, a new HDF5 file with no objects, bound to the first commit by size and SHA-256 | With the store. Reads and updates need it. |
| `store/` | `commits`, `nodes`, `packs` and `refs/main` | Yes. |
| `journal/` | One `intent-*` record per publication, including genesis | Yes. `objperf` leaves these records in place. |

Each version prints its own commit ID. The tool then reopens every version by ID and checks all
elements. To read a version with the plug-in, pass its ID in `commit=`, use `"$work/native/store"`
as the file, and select `/data`. If the selected values differ between two versions, `objperf`
reports a mismatch and exits 1.

The commits in this example refer to `external/base.h5`, so `h5objstore export` rejects them. Keep
the base at that sibling path when reading these commits with the plug-in.

### Write your own update

The sequence is fixed. **Close never publishes**: you close the file, approve it, and then publish.
Save this example as `$work/update.c`. It updates four elements in `/data` on the `main` branch of
the `objperf` lineage above.

```c
#include <stdio.h>
#include <stdint.h>
#include "objstore_vfd.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

/* update STORE EXTERNAL JOURNAL NAMESPACE LINEAGE_ID_32_HEX */
int main(int argc, char **argv)
{
    os_store_t *store = NULL;
    os_txn_t   *t     = NULL;
    hid_t       file, p, d;
    uint32_t    v[4] = {7, 7, 7, 7};
    hsize_t     start = 100, count = 4;
    os_info_t   info;

    CHECK(argc == 6);
    CHECK(os_store_open(argv[1], argv[2], &store) == OS_OK);
    CHECK(os_store_bind_journal(store, argv[3], argv[4], argv[5]) == OS_OK);
    CHECK(os_begin(store, OS_UPDATE, "main", NULL, "data.h5", 1, &t) == OS_OK);
    p = H5Pcreate(H5P_FILE_ACCESS);
    CHECK(H5Pset_fapl_objstore(p, t) >= 0 && os_open(t, p, &file) == OS_OK);
    CHECK(H5Pclose(p) >= 0);                      /* file is borrowed: never H5Fclose it */
    d = H5Dopen2(file, "/data", H5P_DEFAULT);
    CHECK(d >= 0);
    hid_t fs = H5Dget_space(d), ms = H5Screate_simple(1, &count, NULL);
    CHECK(H5Sselect_hyperslab(fs, H5S_SELECT_SET, &start, NULL, &count, NULL) >= 0);
    CHECK(H5Dwrite(d, H5T_NATIVE_UINT32, ms, fs, H5P_DEFAULT, v) >= 0);
    CHECK(H5Sclose(ms) >= 0 && H5Sclose(fs) >= 0 && H5Dclose(d) >= 0);
    CHECK(os_close(t) == OS_OK);                  /* stages only */
    CHECK(os_decide(t, 1) == OS_OK);              /* explicit approval */
    CHECK(os_publish(t) == OS_OK);                /* the only call that moves the branch */
    CHECK(os_info(t, &info) == OS_OK && info.state == OS_PUBLISHED);
    printf("%s\n", info.attempted);               /* the new commit ID */
    CHECK(os_free(&t) == OS_OK && os_store_free(&store) == OS_OK);
    return 0;
}
```

```sh
gcc -Wall -Wextra -Iobjstore/include -I"$h5/include" "$work/update.c" -o "$work/update" \
    -L"$b" -L"$h5/lib" -lobjstore_vfd -lhdf5 -Wl,-rpath,"$b:$h5/lib" &&
updated=$("$work/update" "$work/native/store" "$work/native/external" "$work/native/journal" \
    objperf 01000000000000000000000000000000) &&
h5dump --vfd-name=objstore --vfd-info="commit=$updated" -d /data -s 98 -c 8 "$work/native/store"
```

The last `h5dump` command should show `(98): 98, 99, 7, 7, 7, 7, 104, 105`.

`objperf` uses namespace `objperf` and lineage ID `01000000000000000000000000000000`. Use the same
pair for every writer of one lineage. The adapter does not enforce a common pair across writers.

Rules from [transactional VFD](transactional-vfd.md) and the header:

- `OS_UPDATE` and `OS_FORK` need `os_store_bind_journal` first. The journal directory must be private,
  durable and outside the store. The store holds its lock until `os_store_free`. Readers need no
  journal.
- A veto (`os_decide(t, 0)`) cannot be undone. Any HDF5 or application error should veto.
- Call every function from one thread at a time, and finish all transactions before `H5close`.
- If `os_publish` returns `OS_UNKNOWN`, keep the transaction and journal. Follow
  [publication and recovery](publication-recovery.md#e4-live-recovery) to determine whether you can
  reconcile or retry the original submission.
- `h5objstore import` does not publish a branch in the destination, and `H5Fcreate` through the adapter
  is not supported.

### Fork an imported commit

Open the writable local store with `os_store_open`. It requires an existing external directory
separate from the store, even for a self-contained import; that directory can be empty for such an
import. Bind a private, durable journal outside the store with `os_store_bind_journal`, using a
stable namespace and a 32-hex-digit lineage ID. `OS_FORK` and `OS_UPDATE` both require an unfenced
journal and a backend that supports writable refs and non-reusable ref tokens.

Call `os_begin(store, OS_FORK, commit_id, new_branch, NULL, 1, &t)`. The source is an exact
64-digit hexadecimal ID for a readable commit in that store; it need not have a branch. The
new branch name must be valid and absent at publication. Fork does not open the HDF5 image:
call `os_decide(t, 1)` and then `os_publish(t)` without calling `os_open` or `os_close`.
On success, free the transaction with `os_free(&t)`. The new ref points to the same commit;
no new commit is created. Use `OS_UPDATE` on that branch to open the image and publish changes.
[workload_child.cpp](../bench/workload_child.cpp) shows the sequence for its synthetic fixture.

## S3 boundaries

What the branch does and does not do with S3 today:

| Operation | Status | Evidence |
| --- | --- | --- |
| `h5objstore import FILE s3://bucket/prefix --region R` | Writes real objects. Each uses `If-None-Match: *`; the CLI reads each back and sends the requested commit last. Can incur charges. Failed imports can leave objects. | [h5objstore.cpp](../tools/h5objstore.cpp), [upload.cpp](../tools/upload.cpp) and the optional `h5objstore_loopback` test. |
| `h5objstore export s3://bucket/prefix ID OUT --region R [--width N]` | Reads with HTTPS GET and HEAD. | Same. |
| Plug-in read, `commit=ID;region=R` with an `s3://` name | Read-only, exact commit only. | Optional `readonly_vfd_loopback` test. |
| Plug-in read, `commit=ID;region=auto;endpoint=https://account.example.org` | [Trusted HTTPS origin](readonly-vfd.md#trusted-https-origin-for-read-only-s3-compatible-stores), dedicated keys and path-style reads only. Not a CLI or writer option. | Offline `readonly_vfd_endpoint` test. |
| `os_store_open_s3` plus `OS_COMMIT` | Read-only. Other modes and `os_store_bind_journal` return `OS_REFUSED`. | Header comment; [S3 reads](history/m7-s3.md). |
| Transactional update, fork or publish through S3 | **Not supported.** The public S3 store has no writable refs. | [writable qualification](history/m7-writable-qualification.md). |
| Qualifiers and slot experiment | Test only, loopback emulator in CTest. Live runs need a separate build flag, an explicit command-line opt-in and separate authorization. | Same page, including the live ETag-reuse result and the eight open gates. |

CLI argument rules:

- With S3 enabled, both `import` to S3 and `export` from S3 require `--region REGION`. Omitting it
  fails with `expected s3://bucket/prefix and --region REGION`.
- `--region` on a local store fails with `invalid local store or S3 options`.
- A binary built without `OBJSTORE_WITH_S3` rejects `s3://` names with `built without S3`.
- `--loopback-port` selects anonymous HTTP on `127.0.0.1`. It exists for the test emulator. Do not use
  it for anything else.

Ordinary AWS access uses the AWS CRT default credential chain, for example an assigned role.
The explicit HTTPS endpoint instead requires its own trust setting and credentials and never uses that chain.
Never put credentials in a
command or URL. The S3 prefix must be nonempty with no trailing slash and contain only letters, digits
and `-._~/`. For a bucket policy that matches this write pattern, see `s3_contract.py` in [tools and scripts](tools.md).

## When something fails

| Message or symptom | Cause | Fix |
| --- | --- | --- |
| `h5objstore: usage: ...` | Wrong operation or argument count. | Use `import FILE STORE` or `export STORE ID OUT`. |
| `not a regular file` | Input is missing, a directory, or not a regular file. | Pass a closed regular file. |
| `output exists` | Export target exists. | Choose a new path. |
| `cannot create private staging directory` | Output directory is missing or not writable. | Create it first. |
| `export requires a self-contained commit` | Commit binds an external base file. | Read it with the plug-in. |
| `h5dump error: unable to open file` | Bad commit ID, S3 option on a local path, or wrong store path. | Use `--enable-error-stack=2` on the stock tool. |
| `ERROR ...: cannot set file driver` from `objperf` | `HDF5_PLUGIN_PATH` is missing or wrong. | Point it at the directory that holds `libh5fd_objstore.so`. |
| `os_begin` fails for `main` | The store has no `main` ref, as with a fresh import. | Use an existing branch or publish a new one with `OS_FORK` before updating. |
| `refusing to reuse existing directory` | `objperf --mode=write` target exists. | Use a new name. |

## Next

- [h5objstore](h5objstore.md): limits, S3 permissions, resource use.
- [Read an object-store commit with stock HDF5 tools](readonly-vfd.md): every driver option.
- [Transactional VFD](transactional-vfd.md) and [publication and recovery](publication-recovery.md): the full contract.
- [Read an exact commit from S3](history/m7-s3.md) and [writable qualification](history/m7-writable-qualification.md).
- [tools and scripts](tools.md): every program, script and benchmark.
- [README](../README.md): status and rules.
