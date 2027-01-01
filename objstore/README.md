# HDF5 object store virtual file driver

The [object store VFD RFC](https://github.com/gheber/object-store-vfd-rfc)
starts with a 1 TiB HDF5 file in an object store. One researcher wants to
correct a few datasets, another wants to try a different processing step, and
other jobs still need the original. S3 cannot patch an object in place, and
copying the whole file for each small change is slow and expensive. This
prototype stores revisions as immutable commits and shares unchanged pages, so
pinned readers see the same bytes while another writer publishes a revision.

**This is an experiment, not a release proposal.** Its APIs and on-disk formats
are unstable, and this branch must not be merged into `develop` as a finished
feature. The public S3 store and the HDF5 plug-in are read-only.

## What it provides

| Component | What it does |
| --- | --- |
| `h5objstore` | Imports an HDF5 file as an immutable snapshot and exports it again. |
| Read-only plug-in | Lets stock HDF5 tools open an exact commit on a local filesystem or S3. |
| Transactional VFD | A C library that opens a branch, stages edits, and publishes a new commit. |
| Storage engine | Maps byte offsets to pages and writes only the changed pages. Runs without HDF5. |

## Where to go next

- **Try it:** [getting started](docs/getting-started.md) builds the project, imports a file
  and reads a snapshot back.
- **All guides:** the [documentation index](docs/README.md).
- **Engineering documents:** [architecture](docs/architecture.md),
  [storage engine](docs/storage-engine.md), [transactions](docs/transactions.md),
  [performance](docs/performance.md) and [benchmark results](docs/benchmark-results.md).
- **Build options and tests:** [building and testing](docs/testing.md).
- **Raw history and per-milestone measurements:** [engineering history](docs/history/README.md).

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
