# Experiment A: radix index costs

Set `HDF5_OBJSTORE_INDEX_STATS=1` before opening a reader or starting a native
transaction. This enables one JSON line on standard error per session. It also
enables the normal read-only VFD statistics; `HDF5_OBJSTORE_STATS=1` alone
still gives the original flat record. No file, commit, driver option or C ABI
changes. For example, with a local objstore lineage:

```sh
HDF5_PLUGIN_PATH="$build/plugins" HDF5_OBJSTORE_INDEX_STATS=1 \
  "$prefix/bin/h5dump" --vfd-name=objstore --vfd-info="commit=$id" -H "$store" 2>cost.jsonl
```

The native transaction adapter emits `native_serial`, `writer`, `published`
(0 or 1) and `index` at session disposal. A reader normally ends with
`os_abort` after `os_close`; a published writer ends with `os_free`. File close
alone is too early to include publication. Fork operations have no session;
damaged sessions are not queried. Filter for `writer == 1 && published == 1`
for costs per successful commit. Other records can include wasted work.
Engine callers set `engine_config_t::index_stats` and inspect
`session_t::index_stats()` before destruction; it returns null when disabled.

`tools/benchmark_s3.py --index-stats` keeps each objstore reader's `index`
object in `index_sessions` for each pair, repetition and step in `summary.json`.
Pass `--build` for the plug-in build and `--hdf5-prefix` if the matching tools
are installed elsewhere. The benchmark requires live S3; neither test below
does. Raw stderr files retain the complete records. Missing stats fail an
opted-in run. Do not sum distinct counts or cache gauges across opens.

## The `index` object

`page_size` is in bytes. Level arrays are ordered leaf first, levels 0 to 7.
All counters are per session. There is no index scan, extra store request or
re-encoding for statistics. Collection adds CPU time and bounded memory.

* `lookups` counts node cache probes in both point lookup and rebuild;
  `misses` counts misses in the private decoded cache. Their difference is the
  number of private hits. `shared_hits` and `shared_bytes` describe validated
  shared decoded hits and their equivalent encoded lengths, not wire traffic.
  Shared validation may still perform a metadata check.
* `store_reads` counts actual node object read attempts, including replacement
  probes. `store_bytes` counts verified body bytes from those reads using the
  original wire size, not the in-memory structure size. Failed or missing
  objects add zero bytes. `rebuild_reads` and `rebuild_bytes` are the subsets
  during publication. A replacement probe can bypass the node cache. Store
  means the configured object backend, not necessarily S3. Local and routed
  lineage stores read local node objects. There is no separate sidecar index
  reader here. These are not HTTP counts: retries, headers, metadata checks,
  packs, commits and base data are not included.
* `fetch_depth[d]` counts successful point traversals that needed `d` dependent
  store node fetches (0 through 8). This includes holes, warm walks, prefetch
  and writer reads of inherited pages. It excludes rebuild, failed walks and
  page accesses that bypass the radix. It does not measure wall time.
* `distinct_regions` counts logical page numbers divided by 256, once per
  observed region of the pinned tree. `mapped_pages[n]` counts regions with
  exactly `n` nonempty slots (0 through 256), even if the requested slot was
  empty. Missing subtrees contribute zero. Native and external extents each
  contribute 256 and increment `extent_regions`. Base fallback and dirty or
  staged data are not radix mappings. This describes observed regions only,
  not global density or the new tree after a commit. After 65,536 unique
  regions or allocation failure the sample freezes and `regions_truncated`
  becomes 1 when an observation is dropped. Other counters continue.
* `cache_nodes` and `cache_bytes` describe current private residency by level,
  in nodes and equivalent encoded bytes, not heap usage. They reflect eviction
  and rebuild clearing the private cache, not shared cache contents.
* `rewritten_nodes` and `serialized_bytes` count successful node writes and
  encoder lengths during this session's single publication attempt. Reused
  nodes, encoding for probes, retries of an already prepared request and
  non-node objects do not count. A write does not imply new physical storage.

`engine_index_stats` checks a controlled sparse tree with a shared leaf,
missing subtrees, both extent kinds, a bounded sample and an independent store
meter. `native_index_stats` checks native reads and publication and parses
multiple records with the benchmark reader.
