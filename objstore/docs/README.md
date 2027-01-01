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
| Run a benchmark | [Tools and scripts](tools.md) · [objperf](objperf.md) · [results so far](benchmark-results.md) |

Import returns a commit ID, not a branch. To edit an imported file locally,
create a branch with `OS_FORK` and then open it with `OS_UPDATE`. Closing the
file does not publish changes. The public S3 driver is read-only.

## Engineering documents

Read these in order. Each one links to the specialist appendices below it.

| Document | Question it answers |
| --- | --- |
| [Architecture](architecture.md) | What are the layers, and how does one write become a commit? |
| [Storage engine](storage-engine.md) | How are bytes mapped to pages, packs and radix nodes? |
| [Transactions](transactions.md) | How do begin, open, decide and publish work, and what happens on failure? |
| [Performance](performance.md) | How is performance measured, and what do the costs depend on? |
| [Benchmark results](benchmark-results.md) | What was actually measured, on which build, and with what limits? |

## Specialist appendices

These component references retain some measurements from specific tests.

| Appendix | Covers |
| --- | --- |
| [Object format](store-format.md) | On-disk and on-wire encodings. |
| [Page cache](verified-page-cache.md) | Verified cache for reads. |
| [Publication and recovery](publication-recovery.md) | Journal, transaction states, restart. Part of [transactions](transactions.md). |
| [Transactional VFD](transactional-vfd.md) | The C adapter specification. |
| [Read-only plug-in](readonly-vfd.md) | Stock HDF5 tool access, S3 read limits. |
| [Onion compatibility](onion-compatibility.md) | Import of Onion revisions. |

## Test plans and measurement tools

| Page | What it is |
| --- | --- |
| [Building and testing](testing.md) | How to run the correctness tests. A pass is not a measurement. |
| [Qualification for versioned HDF5 files](versioned-qualification.md) | A test plan. It has no results. |
| [objperf](objperf.md) | Reference for the benchmark CLI. It includes loopback measurements for map experiments. |
| [Tools and scripts](tools.md) | All other tools and benchmark programs. |

See [benchmark results](benchmark-results.md) for the main comparisons. The dated notes in
[engineering history](history/README.md) record what was measured at the time and
are not maintained as current guides.
