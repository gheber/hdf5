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
| M0: VFD probe | in progress |
| M1 to M7 | not started |
