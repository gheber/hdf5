# Object store VFD

**[Get started](getting-started.md)** with a local HDF5 file. Build the driver,
import the file, and read back a snapshot with standard HDF5 tools.

The object store virtual file driver (VFD) stores changed pages separately.
A reader can keep reading the same snapshot while a writer publishes a new one.
This is a prototype. Its interfaces and file formats can change.

## Use the driver

| Task | Guide |
| --- | --- |
| Import or export a file | [h5objstore](h5objstore.md) |
| Read a local or S3 snapshot | [Read-only plug-in](readonly-vfd.md) · [S3 limits](getting-started.md#s3-boundaries) |
| Fork or update a local snapshot from C | [Update example](getting-started.md#transactional-update-lifecycle) · [Transactional API](transactional-vfd.md) |
| Import an Onion revision | [Onion compatibility](onion-compatibility.md) |
| Build and run the tests | [Building and testing](testing.md) |
| Run a benchmark | [Tools and scripts](tools.md) · [objperf](objperf.md) |

Import returns a commit ID, not a branch. To edit an imported file locally,
create a branch with `OS_FORK` and then open it with `OS_UPDATE`. Closing the
file does not publish changes. The public S3 driver is read-only.

## Understand the implementation

Start with the [architecture and worked example](architecture.md). For details,
see the [object format](store-format.md), [storage engine](storage-engine.md),
[page cache](verified-page-cache.md), and [publication and recovery](publication-recovery.md).

[Engineering history](history/README.md) contains the timeline, experiment results, and archived guides.
