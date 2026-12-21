# Object store virtual file driver: implementation branch

This directory holds the proof-of-concept implementation for the
[object store VFD RFC](https://github.com/gheber/object-store-vfd-rfc). It is an
experiment. It is not a release proposal, it has no stable wire format, and
this branch must not be merged into `develop` as a finished feature.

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

The charter defines milestones M0 to M7. Each milestone's exit evidence and
test results are recorded in the experiment repository, not here. This branch
holds code, fixture generators, tests and benchmark commands.

| Milestone | Status |
| --- | --- |
| M0: VFD probe | exit evidence collected; findings not yet recorded in the experiment repository |
| M1: Local store | [Store format and interfaces](docs/store-format.md) implemented |
| M2: Storage engine | [Byte engine and reference traces](docs/storage-engine.md) implemented; exit evidence collected locally |
| M3: Native integration | [Native VFD](docs/native-vfd.md) specified, not implemented |
| M4 to M7 | not started |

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

## Building and testing the M0 probe

Build the baseline HDF5 commit as a shared Debug library and install it outside
this working tree, then point the probe project at that install:

```
cmake -S objstore -B <build>/object-store-vfd-m0 -G Ninja -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_PREFIX_PATH=<hdf5-install-prefix>
cmake --build <build>/object-store-vfd-m0 --parallel
ctest --test-dir <build>/object-store-vfd-m0 --output-on-failure
```

The probe driver stores bytes in an ordinary local file and records every
callback HDF5 makes. Tests assert on both the file contents and that trace.
Cases that can leave HDF5 in a damaged state run in forked child processes.
