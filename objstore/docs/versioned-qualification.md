# Qualification for versioned HDF5 files

> **Test plan only.** This page contains no measurements. It is not a benchmark report and no
> result in it has been produced. Measured numbers belong in [benchmark results](benchmark-results.md);
> the method and metrics are in [performance](performance.md). The local controls for these workloads
> are run by [`bench/shaw/README.md`](../bench/shaw/README.md). Tool reference: [objperf](objperf.md);
> build and test recipes: [testing](testing.md).

This is a test specification, not performance results. Use the same logical edits and expected arrays, not the same on-disk layout. [D. E. Shaw and Quansight](https://www.deshaw.com/library/desco-quansight-introducing-versioned-hdf5) share immutable chunks through virtual datasets. Our unit of change is a file page, including HDF5 metadata. A sparse array in the article is **not** evidence of holes in the physical file.

## Paired traces

Pin [Versioned HDF5 benchmarks](https://github.com/deshaw/versioned-hdf5/tree/3f8818141500a8dbc64b21c816d8474632e53a56/benchmarks) and the HDF5 library version. Keep source-sized cases before scaling. The seeds, distributions, history lengths and extra probes below are qualification choices, not claims about upstream settings.

1. **Corrections to recent observations.** Use the article's three arrays (two coordinates and a value), 5,000 entries each. In separate runs modify 10 or 1,000 positions per version. Hold size fixed for the heavy control. In variable runs cycle zero, ten appended, ten removed rows. Draw unique ranks from the newest end with probability proportional to 1/(rank+1); repeat with uniform selection. Use 100 versions for smoke tests and 5,000 for retention. Repeat with 1,000 initial rows and 1,000 new rows per version plus ten corrections. Track distinct chunks, file pages and packs touched, not just element count.
2. **Repeated append and reopen.** Follow [resize.py](https://github.com/deshaw/versioned-hdf5/blob/3f8818141500a8dbc64b21c816d8474632e53a56/benchmarks/resize.py): start at (1,10,2), chunks (600,2,4), reopen and resize to (1,10*(i+1),2), assign i to the last ten columns, publish and close for i=1..99. Check final shape (1,1000,2) and earlier tails. Separately grow (2,15220,2) to (3,15222,2) with chunks (300,100,2) without assignments. Verify fill values. Use resizable dimensions for oversized chunks.
3. **Scattered changes versus complete replacement.** Follow [many_chunks.py](https://github.com/deshaw/versioned-hdf5/blob/3f8818141500a8dbc64b21c816d8474632e53a56/benchmarks/many_chunks.py): shape (2,15220,2), chunks (600,2,4), compare 30 sorted distinct random columns (120 of 60,880 elements) with all columns. Keep initial creation in the upstream timing and also time each edit separately. Extend to 200 versions to expose fragmentation. Record the actual first fallback, not an assumed edit threshold.
4. **History and reuse.** For each trace, reopen latest, first, middle and a seeded random version. Read a single value, one slice crossing a chunk boundary and the complete array. As extensions, submit an unchanged version and restore A after A, B. Record whether a new version exists and actual additional storage; do not assume equal bytes imply deduplication. Compare all versions against independent logical hashes and shapes outside timed sections.

## Controls and gates

Generate one edit log per seed (17, 23, 41) before timing and reuse it on every backend. Record dtype, chunk geometry, fill policy, compression (off first), library versions, hardware, cache state and durability boundary. Compare Versioned HDF5 locally with the local file driver, ordinary HDF5 in place (no history), and whole-file copies. Separately rotate fixed 4 KiB, scoped tree, adaptive 4 KiB and fixed 32 KiB over identical loopback storage. Do not rank local times against network times. Keep live S3 separate.

Report initialization, open through durable close, publication alone, cold and warm read times, median and p95 across versions, peak memory, physical retained bytes across all versions, and bytes per changed logical byte (absolute bytes for unchanged versions). Split object requests by method, phase and object kind, including verification, and separate packs from metadata. Report failures and retries. Mark which representation each commit actually used. Compare costs before, during and after fallback. A lower request count alone is not a latency result.

Use the previous 4 MiB dataset plus 4 KiB edit as a calibration. Require one verified mapping object while eligible, unchanged payload granularity and readable old snapshots. Eleven full-write publication requests is a target, not a pass already measured. Force holes and size overflow separately. Check partial final pages, shrink then regrow, and verify zero fill and no resurrection of hidden bytes. Any content mismatch, unverified publication or lost historical version fails qualification.

## File-level tests outside the head-to-head comparison

Publish related datasets, group renames and attributes together. Verify that readers pinned to old commits see none of the new state. Fork two branches from one commit and edit independently. Exercise competing writers to the same tip, interrupted publication and recovery. Check that branch references expose only complete snapshots and that all reachable historical files remain readable. Score these as correctness capabilities, not speedups over an array library.
