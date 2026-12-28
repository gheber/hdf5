# Object store VFD: history and measurement notes

This directory holds the milestone notes, benchmark results and archived original
guides of the proof of concept. They record what was measured or decided at the
time and are not maintained as current guides. For current workflows, start at the
[object store documentation index](../README.md). The timeline below is the index
of every file in this directory. It is not a release roadmap. Dates and
commit IDs come from the implementation branch.
The [branch record](../../README.md#reproducibility-record) pins the HDF5
baseline, charter and RFC revision.

## Local foundations (M0–M6, December 20–22, 2026)

| Date | What landed | Notes and evidence |
| --- | --- | --- |
| Dec 20 | Instrumented VFD callback probe (`c6c4b71abf`); POSIX object store with conditional references (`7696eb4de5`). | [M0 probe](../../README.md#testing-the-m0-probe), [M1 store interfaces and formats](../store-format.md) |
| Dec 21 | HDF5-independent byte snapshots (`12438624aa`); native local transactions with explicit publication (`6098b2d192`); pinned Onion v1 import (`76cfc43536`). | [M2 engine and reference traces](../storage-engine.md), [M3 transactional VFD](../transactional-vfd.md), [M4 Onion compatibility and stock comparisons](../onion-compatibility.md) |
| Dec 21 | Durable intents, exact retries and local restart qualification (`50d1e96590`, `33b584073e`). | [M5 publication and recovery](../publication-recovery.md) |
| Dec 21–22 | Hybrid extent reads and opt-in writes alongside fixed pages; local benchmark and profiling (`15082965a7`, `0cd88d0057`, `a63b9ee38f`). | [Extent reader](extent-reader.md), [M6.3 map benchmark](../../README.md#m63-local-map-benchmark), M6.4 profiles: [native](m64-native.md), [store traffic](m64-store.md), [engine memory](m64-memory.md) |

## S3 access and measurement (M7, December 22–23)

Exact-commit S3 reads landed first (`92841b6ad2`, native integration
`0a0177879c`). Conditional ref updates and immutable uploads were exercised on
loopback (`6d927e92d4`, `97e4969681`, `b004ada381`). Opt-in live checks and their
results followed (`0e2c1393d7`, `7682af5a56`). The append-only slot qualification
in `28705789f4` used loopback. These experiments did not turn the public S3
store into a writer.

- **Design and qualification:** [Storage access review](m7-storage-access.md),
  [exact-commit reads and M7.8 live checks](m7-s3.md),
  [M7.6–M7.7b loopback write qualification](m7-writable-qualification.md).
- **Offline measurements (M7.9a):** [Slot discovery](m79a-discovery.md),
  [native traffic and amplification](m79a-native-traffic.md),
  [consolidated report](m79a-report.md) (`b3b55c1cd2`).
- **Local workloads (M7.9b):** [Consolidated characterization](m79b-workloads.md)
  (`ff22d23ce2`), with notes on [modification size](m79b-modification.md),
  [write locality](m79b-locality.md), [dataset scaling](m79b-scaling.md),
  [dataset layouts](m79b-layout.md), and [read patterns](m79b-reads.md).
- **History and live read cost:** [M7.9c history scaling](m79c-history.md)
  (`a5215806fa`) covers local and loopback cases. [M7.9d latency and request cost](m79d-s3.md)
  (`751294a695`, `fe75e16401`) compares a pinned live S3 commit with loopback, not branch discovery or writes.

## Stock HDF5 tools, slot publication and read optimization (December 23–28)

- **Dec 23–24, pinned reads and user tools.** Reader work added a
  [verified page cache](../verified-page-cache.md) (`81553f8903`),
  [concurrent cold pack reads](concurrent-cold-pack-reads.md)
  ([CSV](concurrent-cold-pack-reads.csv), `3a288782c0`), and
  [shared verified radix nodes](shared-index-nodes.md) (`fbc59df05a`).
  [`h5objstore`](../h5objstore.md) (`456d51b83b`) and the
  [read-only HDF5 plug-in](../readonly-vfd.md) (`119c4aa483`) followed.
- **Dec 25, retained S3 slots (M8.1–M8.7).** Loopback work covered
  [restart](m81-slot-restart.md), [writer races](m82-slot-race.md),
  [the storage contract](m83-storage-contract.md), [transport limits](m84-transport.md),
  [logarithmic discovery](m85-discovery.md), and [native attachment](m86-native-slots.md).
  [One live native slot run](m87-live-slots.md) (`da86f137a2`) did not establish retention or test a live crash or writer race.
- **Dec 25–27, radix and S3 retrieval.** [Adaptive bitmap nodes](../store-format.md#m89-adaptive-serialization-current-format)
  (`b33b585e99`) were measured in [native commits](adaptive-bench.md) and [offline imports](adaptive-workloads.md).
  [M8.10 bounded metadata reads](../readonly-vfd.md#m810-bounded-metadata-get-and-complete-packs)
  (`dc6a3b1203`) and [M8.11 partial pack reads](../readonly-vfd.md#m811-partial-pack-reads-and-bounded-prefix-probing)
  (`32d6a72f9f`) reduced remote requests. Later changes added bounded aggregation and read-ahead,
  [radix cost instrumentation](index-cost.md) (`1c99a497dc`), and
  [compact leaves with pack metadata](../store-format.md#compact-leaf-read-contract-experimental-extension) (`0954593edd`).
- **Dec 25–28, workload tooling and integration.** The
  [reproducible workload suite](workloads.md) merged (`a00bd91125`).
  Import and export gained concurrency (`73cf72b39a`), the
  [S3 benchmark](../tools.md#other-benchmarks) switched to seven pinned stores (`9b451831d6`),
  and the Dec 28 integration (`0f5f2442a8`) brought in [`objperf`](../objperf.md)
  for paired reads and local versioned writes, plus [M8.8 optional immutable readback](m88-readback.md)
  for the experimental slot writer. Full readback remains the default.

## Archived original guides

The current guides ([store format](../store-format.md), [byte engine](../storage-engine.md),
[transactional VFD](../transactional-vfd.md), [publication and recovery](../publication-recovery.md))
replace these texts. The originals are kept unchanged, with a historical notice, in this directory:

| Milestone | Archived original | Current guide |
| --- | --- | --- |
| M1 | [store-format.md (archived)](store-format.md) | [store-format.md](../store-format.md) |
| M2 | [storage-engine.md (archived)](storage-engine.md) | [storage-engine.md](../storage-engine.md) |
| M3 | [native-vfd.md (archived)](native-vfd.md) | [transactional-vfd.md](../transactional-vfd.md) |
| M5 | [publication-recovery.md (archived)](publication-recovery.md) | [publication-recovery.md](../publication-recovery.md) |
