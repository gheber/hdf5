# Performance decision guide

Start with the interface you use. For repeated reads, combine adjacent selections
before adding cache space. For edits, measure preparation, publication and later
reopens separately. A smaller upload can leave more objects to read in every
subsequent snapshot. See [benchmark results](benchmark-results.md) for workload
and measurement details, and [objperf](objperf.md) for the comparison controls.

## Defaults by interface

| Entry point | What you get without tuning | What changes it |
| --- | --- | --- |
| C++ `engine_config_t` | Fixed map, 16 MiB pack target, 1,024 private decoded nodes, no shared node cache or verified page cache. Strict checks, normal replacement, serial reads, no hot read-ahead. | Set `page_cache_max` in pages or a nonzero `page_cache_bytes` to override it in whole pages. Sharing decoded nodes is a separate C++ option. |
| Transactional C API | `os_begin` uses `OS_MAP_FIXED`. Neither it nor `os_begin_with_map` enables page caching. | Choose the writer map with `os_begin_with_map`. For a reader use `os_begin_read_cached` with a page count. Zero disables it. Writers never use this cache. |
| [Read-only VFD](readonly-vfd.md) | Exact commit, **16 native pages**, `validation=strict`, `locality=normal`, `prefetch_bytes=0`, `readahead=off`, `concurrency=1`. | `cache_bytes=0` disables caching. An explicit positive budget replaces the 16 slots. The driver does not turn on HDF5's own page buffer. |
| `h5objstore` export | The export code sets 16 page slots to coalesce a 1 MiB chunk at 64 KiB per page. | This is a tool setting, not an engine default. |

Source: [engine configuration](../include/objstore/engine.hpp), [C entry points](../src/native/transaction.cpp),
[plug-in configuration](../src/readonly_vfd.cpp) and [export](../tools/h5objstore.cpp).

## Repeated small reads

A cache hit saves payload traffic, not necessarily a request. A strict warm run
still checks pack size once. One call can group adjacent native pages in the same
pack and cache state, normally up to 1 MiB. Separate calls cannot share that
check. In the [loopback sweep](verified-page-cache.md#compare-identical-reads-on-loopback),
sixteen adjacent 64-byte reads took 18 requests with caching; one 1,024-byte read
in that sweep took one. The latter was already warm, not a cold comparison.

* **Repeated offsets:** size the cache for the working set per open. Normal
  replacement uses `page % slots`; a stride equal to capacity collides even in
  an otherwise empty cache. Try `prefix` for low metadata offsets that a scan
  displaces, or `adaptive` for a moving working set. Prefix can reject higher
  hot pages; adaptive needs extra bookkeeping. Neither justifies a large cache
  for a single pass. Payload budgets exclude scratch buffers and metadata.
* **Repeated opens:** page contents belong to one pinned reader. A shared
  [node cache](history/shared-index-nodes.md) can save decoding across readers,
  but does not share verified payload or make a writer a cached reader.
* **PAGE files:** try one HDF5 file page above the driver only if metadata
  requests dominate. On [ATL03 loopback](verified-page-cache.md#atl03-loopback),
  8 MiB cut HEADs from 3,322 to 11 but more than doubled response bytes. Larger
  buffers did not save more requests. Do not apply that size to other layouts.

## S3 validation and read-ahead

Remove a HEAD only when another operation supplies its evidence. Direct S3
can fetch bounded commits and nodes in one GET. A cached reader can learn pack
size from a checked cold header range. Require HTTP 206, the exact interval and
length, and a total consistent with pack geometry on subsequent ranges. Reject
bad responses instead of retrying with weaker checks. Verify each full native
page against CRC32C before using even a slice. A failed read leaves caller bytes
unchanged; a pack validation failure invalidates its cached data.

Keep strict validation unless the pack will remain immutable **and present** for
the open's lifetime. `validation=reuse` can skip a warm stat with a cached header
and retain up to 128 checksum tables per direct S3 reader (4 KiB per table,
64 KiB total). It can hide deletion or resize on a hit. Even strict size checks miss same-size replacement. Neither
policy audits stored content. External bases are not verified native cache hits.

Choose speculation only after measuring unused bytes:

1. For a known hot prefix, set `prefetch_bytes` within the cache budget. The
   first valid nonempty read pays for it. For uncertain locality, `probe` starts
   with at most 1 MiB for ordinary small pages on a larger image and decides once
   whether to grow, up to 8 MiB. A distant demand cancels growth. A split probe
   checks pages, not a whole-pack digest.
2. For nearby sequential demands on direct S3, `locality=probe;readahead=hot`
   can extend a synchronous GET after a nearby hit pattern. The window starts at
   four pages and adjusts between one and sixteen. It needs known geometry and
   adjacent cold slots in the same pack and leaf, within cache, EOF and EOA.
   No background scan or prediction across holes: unused pages cost bytes and a
   bad speculative page fails the demand. Leave it off for isolated reads.
3. For latency rather than request count, try `concurrency=2` to overlap payload
   and checksum ranges. Three or four slots can overlap eligible distinct packs
   in one cached read. Parallel waves do not speculate. More slots cannot help
   a single pack beyond two, and overlap does not eliminate requests.

Use [reader statistics](readonly-vfd.md#opt-in-reader-statistics) to compare GETs,
HEADs, body bytes, `prefetch_unused`, peak concurrency and elapsed time for the
same selection. These tuning choices are **not qualified as general live S3
speedups** by local traffic counts or by the writer trials below.

## Choose the writer map before creating history

Keep **fixed** for conventional updates unless the layout gives a specific reason
to change. Native genesis defaults to 4 KiB pages. Larger pages reduce the number
of mappings but increase the bytes resolved and rewritten for a small edit.
Full replacements need no old page to preserve untouched bytes. Group related
edits before flush when memory permits: flush stages immutable packs, not a
visible version. Earlier flushes bound dirty memory but can stage data again.

| Opt-in policy | When it helps | Why not use it everywhere? |
| --- | --- | --- |
| `OS_MAP_HYBRID` | A full aligned run of 256 contiguous 4 KiB pages can replace a leaf with one extent. | Scattered writes do not form runs. A small edit can demote an extent. A [local comparison](history/adaptive-bench.md) measured node bytes, not end-to-end S3 cost. |
| `OS_MAP_SCOPED` | Version 3 keeps checksum claims with the mapping so a reader need not fetch an entire pack's checksum history for the pages it uses. | Start with an empty native 4 KiB map or compatible scoped tip, not a populated conventional map, external base or Onion binding. Fixed and hybrid writers cannot update version 3. |
| `OS_MAP_SCOPED_ADAPTIVE` | A small dense image can put runs and checksums in one version 4 root, avoiding child reads. | Holes or too many runs, packs or pages rule out that encoding. The root must fit 12,320 bytes and at most 3,061 pages. Only adaptive writers can update version 4. Do not force one large root for sparse histories. |

Readers follow each pinned commit, not the parent's encoding. See the
[format limits](store-format.md#version-4-scoped-dense-root) and
[radix implementation](../src/engine/radix.cpp). Reader `locality=adaptive`
does not select a writer format.

## Scoped writer gap policy

**Only scoped S3 slot writers** automatically batch eligible partial-write edges
and bridge a single interior 4 KiB gap. This includes adjacent partial edges
with no gap. Both edges must be partial, on distinct pages at most two pages
apart, with the last page starting below EOF. Local scoped writers retain
contiguous read runs, split at gaps and resolve write edges separately. Neither
checked range support alone nor selecting S3 for a pinned reader enables this.

A writer run stays inside one call, one pack and one checksum source (staged
trailer or inherited claims). The physical span including edges and gap is at
most 16 pages (64 KiB). The offsets on both sides must line up. Do not bridge
if the remaining request from the run start exceeds the cap: splitting the next
run could pay for extra bytes without saving a request. Holes, masks and a
second gap break the run.

On read the gap is dirty: return the overlay bytes. On write the caller fully
replaces the middle page. In both cases discard the old gap bytes without a
checksum lookup; never cache or expose them. Check all other fetched pages in
full before use. This is not permission to skip verification of any demanded
old data, combine separate calls or relax publication checks. Flush still stages;
publication still verifies objects and conditionally advances the ref. See
[`read_scoped_writer` and `session_t::write`](../src/engine/session.cpp),
[store capability](../include/objstore/object_store.hpp), [S3 slot override](../src/store/s3_slot_store.hpp)
and [publication](../src/engine/publication.cpp).

**Live evidence:** in eight pairs, the bounded policy saved 329 range GETs, all
in edit preparation, for 1,347,864 extra body bytes. Aggregate preparation fell
from 207.64 to 199.38 seconds; publication did not improve. One seed and one run
per cell support this narrow trade, not wider gaps or a latency guarantee. The
adopted scope was checked offline. Loopback reproduced range counts and bytes,
but duplicate PUTs changed other traffic. Keep raw totals separate from adjusted
comparisons; a duplicate can require three more HEADs and a full GET.

**Rejected as a default:** [parent page reuse](experimental-parent-reuse.md)
compares final bytes at flush with a saved verified original. It can double dirty
page memory and preserve dependencies on older packs. In eight concurrent live
correction runs, smaller edit uploads did not offset extra history requests in
three small-correction workloads. This single-seed comparison does not isolate
timing. Count all edit request bodies and measure cached and uncached reopens,
not just new pack bytes. The build experiment is independent of gap reads.

Use the [HEAD trace](head-trace.md) for offline attribution and the
[benchmark results](benchmark-results.md) for measured comparisons. Local tests
establish behavior and accounting, not service latency, pricing or reliability.
