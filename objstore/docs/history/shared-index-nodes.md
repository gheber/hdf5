# Share decoded index nodes across pinned readers

A shared radix node saves a node GET on reopen, not the HEAD. Readers can also
reuse unchanged subtrees across commits. This C++ option is independent of the
[verified page cache](../verified-page-cache.md) and does not share pack headers or pages.

## Opt in

Use the same `object_store_t` instance for the cache and each reader. With `store`
and a commit ID `id`, the [C++ engine API](../../include/objstore/engine.hpp) looks like this:

```cpp
objstore::node_cache_t nodes(store, 5);
objstore::engine_config_t cfg;
cfg.shared_node_cache = &nodes;
auto reader = objstore::session_t::open_commit(store, id, cfg).value();
```

Reuse `cfg` for later `open_commit` or `open_branch_read` calls where supported.
A different store instance fails with `bad_config`, even for the same lineage.
The cache is thread-safe and caller-owned. Keep the store alive longer than the
cache and the cache alive from open through destruction of every reader that
borrows it. Clear the pointer in all surviving config copies before reusing them
without the cache. Writers and `export_commit` ignore the shared cache.

* **Private first:** `node_cache_max` defaults to 1,024 decoded nodes per session.
  A private hit needs no store request.
* **Shared second:** `shared_node_cache` defaults to `nullptr`. The constructor's
  `max_nodes` bounds FIFO entries across readers, keyed by node digest and page
  size. Eviction does not release references held by private caches or active
  reads. This is an entry limit, not a process memory limit.

Zero capacity disables only the corresponding level. On a miss at both levels,
the reader fetches, verifies and decodes the node before caching it. Each shared
hit makes a fresh `stat_immutable` (HEAD on S3), checks the exact size and
revalidates the decoded node against the expected level, page geometry and
external binding. A failed check evicts the matching shared entry and fails the
read. **Nodes must be immutable:** a shared hit does not reread or hash the body,
so it cannot detect a same-size overwrite.

## Release loopback measurements

From the workspace root with the release build already configured:

```sh
cmake --build build/hdf5/release/m79b --target test_store_s3_exact -j2 && ctest --test-dir build/hdf5/release/m79b -R '^store_s3_exact_dense$' -V --no-tests=error
```

The [shared_nodes test](../../tests/store/test_store_s3_exact.cpp) serves two exact
commits from one loopback endpoint. Under hybrid mapping, A writes 4 KiB pages
0 and 256 in separate leaves. B rewrites only page 256, changing the root and
right leaf. Five shared entries fit both roots and all three distinct leaves.

Each row starts a new reader, checks its pin and reads and verifies both pages
in order. Private nodes and pack headers start cold; the private node limit stays
at its default and page caching stays off. Disabled controls use `nullptr`.
The four enabled sessions reuse one initially empty cache. Totals include nodes;
bytes count response bodies only. Rows follow the test's reporting order.

| Session | Node HEAD | Node GET | Node bytes | Total HEAD | Total GET | Total response bytes |
|---|---:|---:|---:|---:|---:|---:|
| A disabled | 3 | 3 | 36960 | 11 | 9 | 45416 |
| A cold | 3 | 3 | 36960 | 11 | 9 | 45416 |
| A reopen | 3 | 0 | 0 | 11 | 6 | 8456 |
| B first enabled | 3 | 2 | 24640 | 12 | 9 | 33160 |
| B reopen | 3 | 0 | 0 | 12 | 7 | 8520 |
| B disabled | 3 | 3 | 36960 | 12 | 10 | 45480 |

Compared with its own disabled control, B first reuses only A's left leaf,
saving one GET and 12,320 bytes. Each reopen saves three GETs and 36,960 bytes.
All three node HEADs remain, and non-node traffic is unchanged for each commit.
These are loopback traffic counts, not AWS latency measurements.
