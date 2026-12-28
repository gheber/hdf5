# Object store VFD documentation

## Why use an object store?

The [original proposal](https://github.com/gheber/object-store-vfd-rfc) addresses
a mismatch: HDF5 applications change byte ranges, but replacing a large object
for each small change is expensive. The driver stores changed pages separately
and publishes a new version without overwriting the old one.

The object store virtual file driver (VFD) lets HDF5 read a versioned file image
without downloading the whole file first. Each commit identifies an immutable
byte image. A page map lets revisions share unchanged data and lets a pinned
reader see the same bytes while a writer publishes a new revision. The prototype
uses the public HDF5 VFD interface and builds separately from HDF5.

## Choose a task

| I want to… | Start here |
| --- | --- |
| Build, test, and try a local round trip | [Getting started](getting-started.md) |
| Import a closed HDF5 file or export an exact commit | [Import and export](getting-started.md#import-and-export-a-local-file) and the [`h5objstore` reference](h5objstore.md) |
| Read a pinned local or S3 commit with stock HDF5 tools | [Plug-in quick start](getting-started.md#read-a-commit-with-the-plug-in) and [read-only VFD reference](readonly-vfd.md) |
| Update or fork a local HDF5 snapshot from C | [Native update lifecycle](getting-started.md#native-update-lifecycle) and [native VFD reference](native-vfd.md) |
| Run a benchmark or find a tool or script | [Tools, scripts and benchmarks](tools.md) |
| Understand the storage layers | [Architecture and worked example](architecture.md), [store format](store-format.md), [byte engine](storage-engine.md), and [publication and recovery](publication-recovery.md). |
| Find a milestone, design note, or benchmark result | [Implementation timeline](timeline.md) |
| Read the original milestone-era text of a guide | [Archived guides](history/) listed in the [timeline](timeline.md#archived-original-guides): [store format](history/store-format.md), [byte engine](history/storage-engine.md), [native VFD](history/native-vfd.md), [publication and recovery](history/publication-recovery.md) |

## What works and what is experimental

- **Implemented in the prototype:** Import and export of closed, self-contained
  HDF5 images; exact-commit reads from local storage and S3; local native updates
  and forks with explicit publication and a durable journal; and local import
  of supported closed Onion v1 revisions. The native adapter does not implement
  `H5Fcreate`.
- **From import to update:** `h5objstore import` returns a commit ID, not a
  branch. In a local store, publish an `OS_FORK` at that commit to create a
  branch without copying the file. Then use `OS_UPDATE` on the new branch.
- **S3 write boundaries:** `h5objstore import` creates immutable objects and
  prints a commit ID; it does not update a branch. The public S3 store and the
  plug-in are read-only. Native S3 slot attachment is loopback-only. The
  [separate live slot qualification](m87-live-slots.md) was a limited test, not
  evidence of a protected deployment. See [S3 boundaries](getting-started.md#s3-boundaries).
- **Not a release:** The APIs and formats can change. Cache and read-ahead
  options, alternative map encodings, and S3 publication experiments do not
  imply compatibility, production safety, or performance guarantees.
