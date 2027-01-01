# Verified pages in a pinned reader

See the [performance guide](performance.md#defaults-by-interface) for interface defaults
and [benchmark results](benchmark-results.md) for the scope of the measurements.

<a id="m711-atl03-loopback"></a>

## ATL03 loopback

Stock HDF5 2.4 `h5dump` read indices 0–99 of `/gt1l/heights/h_ph` in the
[ATL03 example](readonly-vfd.md#try-a-page-buffer-for-page-files). Each case
matched the original's 100 values and dump after normalizing the filename and
reference ID. Counts are per loopback invocation, including metadata reads.

| Read-only plug-in | HDF5 page buffer | HEAD | GET | Response body (B) |
|---|---:|---:|---:|---:|
| With pack HEAD requests | off | 3,503 | 376 | 12,109,024 |
| Without redundant pack HEAD requests | off | 3,322 | 376 | 12,109,024 |
| Without redundant pack HEAD requests | 8, 16 or 32 MiB (each) | 11 | 58 | 25,217,024 |

**Plug-in default:** The run without redundant pack HEAD requests issued 3,322 HEADs against 3,503 with them (181 fewer). Both runs show 376 GETs and 12,109,024 body bytes.
For a cold run with a decoded header, the S3 plug-in derives the expected pack
size from that header. Both payload and checksum GETs must return HTTP 206 with
the exact interval, byte count and expected total in `Content-Range`. In this comparison a header
miss still needed a HEAD. The current direct S3 reader can instead check the
[header range response](readonly-vfd.md#partial-pack-reads-and-bounded-prefix-probing).
A warm strict run has no GET, so it retains a fresh HEAD to
validate pack size before serving cached bytes.

**Explicit HDF5 buffer:** `--page-buffer-size=8388608` held one 8 MiB file page
above the plug-in's 16 native page slots. Reading whole pages reduced repeated
metadata requests but transferred about 2.08 times as many body bytes. Larger
buffers saved no more requests here.

## Standalone engine benchmark

The following sections describe the engine without the plug-in's optimization.
For a 64-byte selection on a cold page with a known header, the cached reader
sends one HEAD and two range GETs instead of three HEADs and two range GETs.
A second read of that page needs only one HEAD to check that the pack still
exists and has the expected size. Within one multi-page read, adjacent pages in
the same pack that are all warm or all cold share one pack stat per bounded run.
These are loopback counts, not live S3 latency measurements. The
[live S3 measurements](history/m79d-s3.md) used the uncached driver.

### Opt in

Pass `max_pages` to `os_begin_read_cached(store, mode, selector, name, verify,
max_pages, &txn)`. Use `OS_COMMIT` for a commit or `OS_BRANCH` for a local branch.
S3 still requires an exact commit. The engine setting is `engine_config_t::page_cache_max`.
Zero disables the cache. `os_begin` and `os_begin_with_map` retain their old behavior.
Writers never use the cache, including when they read inherited or staged data.

[Shared index nodes](history/shared-index-nodes.md) are a separate C++ opt-in. Enabling
the page cache does not share decoded nodes across readers.

Each reader starts empty and owns its pages until eviction, abort or destruction.
A branch reader keeps the commit it opened even if the branch advances. The cache
allocates slots on demand. It retains at most `max_pages` complete pages plus bookkeeping;
a miss needs a temporary buffer. Logical page `p` uses direct-mapped slot `p % max_pages`,
so strides that are multiples of the capacity can cause repeated eviction even at low
occupancy.

The reader resolves the mapping before lookup. A hit requires the same pack identifier
and the same byte offset after resolving any native extent. Page size, store and commit
are fixed for the session. Only a full native page that passed range and CRC32C checks
can enter the cache. External bases and Onion sidecars do not enter it.

Every hit checks pack size and the range for the remaining extent before returning
bytes. A pack read or validation error drops that pack's cached pages and header.
The cache assumes immutable packs: a same-size overwrite in storage cannot be detected
by a size check. Hits return the bytes verified on fill. Do not use this mode to audit
stored data for later changes.

### Experimental: skip the stat on warm hits

`engine_config_t::page_validation` is `strict` by default. Setting it to
`page_validation_t::reuse` (read-only plug-in option `validation=reuse`, see
[read-only plug-in](readonly-vfd.md#experimental-reuse-validation-of-warm-pages))
lets a verified warm native page hit, single page or coalesced run, skip the
pack existence and size stat. The cached header still bounds the page and the
remaining extent locally. Cold pages, headers that are missing, and writers are
unchanged. A pack deleted, truncated or enlarged after warming is not seen until
a cold page of that pack is read. The setting does nothing when `page_cache_max`
is zero.

### Budget and prefix locality

`engine_config_t::page_cache_bytes` (read-only plug-in option `cache_bytes=`, see
[read-only plug-in](readonly-vfd.md#experimental-page-cache-budget-and-locality)) sets `page_cache_max` to the byte
budget divided by the page size when it is nonzero. The plug-in sets `page_cache_max` to 16 when the option is
omitted and to zero for an explicit `cache_bytes=0`. `engine_config_t::page_locality` selects the eviction.
`page_locality_t::prefix` keys the cache by logical page and holds the lowest pages read on demand. It never reads
more than `normal` does, and it only changes which verified pages stay.
`page_locality_t::adaptive` also keys by logical page and always admits a demanded page, so it never records a
rejection. A full cache evicts an unused prefetched page first (the highest logical page), then the least
recently used page. A warm demand hit, single page or coalesced run, that passed its pack check promotes the
page to most recently used and, for a prefetched page, counts it as used. A failed check drops the pages of the
pack from both orderings before any promotion. The extra state is one list and one set of keys, each at most
`page_cache_max` entries, and every operation is logarithmic or constant time. The pack check, the CRC checks and
`validation=strict` or `validation=reuse` are not affected. Statistics are counted whether or not they are printed.

### Prefix prefetch

The read-only plug-in option `prefetch_bytes=` (see [read-only plug-in](readonly-vfd.md#experimental-prefetch-the-logical-prefix))
reads the logical prefix through `session_t::read` in chunks of at most 8 MiB. The default is no
prefetch. `page_locality_t::probe` uses adaptive eviction, but lets the driver defer or cancel
prefix growth. The driver restores EOA after each stage and propagates failures to the open or
triggering read. See the [partial read policy](readonly-vfd.md#partial-pack-reads-and-bounded-prefix-probing).

### Reuse the pack size and coalesce runs within one read

When the page cache is enabled, one fresh pack size check covers the header (if
needed), payload range and checksum range of one page access or one coalesced run.
Each S3 range GET must return status 206, the requested interval, the exact byte
count and the same total size in `Content-Range`. The reader also compares the size
with the decoded pack geometry. A mismatch fails the read. The decoded header can
survive between accesses. Direct S3 can use the checked header GET itself to learn the
size without HEAD. A warm strict hit still needs a fresh stat. Reuse allows local warm
checks and up to 128 checksum tables per pinned direct S3 reader, limited to
4 KiB per table and 64 KiB total (see [cache limits](../include/objstore/store_io.hpp)).

Coalescing operates strictly inside one `session_t::read` call over the logical pages
that call touches, clipped to `eof`. There is no speculative read-ahead beyond the
requested byte span, except the opt-in `readahead=hot` of the read-only plug-in (see
[read-only plug-in](readonly-vfd.md#experimental-read-ahead-on-nearby-demands)), and no coalescing
across separate `read` calls. Partial start and
end pages are still verified as full native pages before copying the requested slice.

Within one call, consecutive logical pages form a run when they occupy consecutive
physical pages (`byte_offset` advancing by `page_size`) in one native pack, share one
mapping kind (plain leaf `page` slots or one `native_extent` slot) and are homogeneous
in cache state (either all warm hits or all cold misses):

* **Cap and extent boundaries**: each ordinary run covers at most `1 MiB` (`max(1, (1 << 20) /
  page_size)`, or 256 pages at 4 KiB). Explicit probe prefetch can coalesce up to 8 MiB. A run inside a `native_extent` reuses the
  resolved 256-page slot without repeating radix lookups, stops at that extent boundary
  and still validates the pack range through the last page of the extent. Plain leaf
  slots do not merge with a `native_extent`, and two adjacent extents do not merge. The
  boundary lookup that stops a plain-slot scan is stashed so the next step does not look
  up that page twice.
* **Hit/miss splits**: any transition between a warm hit and a cold miss (or any pack
  change, non-contiguous offset, unmapped hole or external slot) terminates the current
  run and starts a new run with its own validation. In serial mode, a single-page run
  uses the established one-page path.
* **Warm and cold runs**: warm runs check the cached range and, under strict validation,
  stat the pack. Cold runs check the size and fetch contiguous payload and checksum ranges
  unless the checksum table is already available. Probe mode can combine a cold header and
  the first payload range on direct S3. Neither optimization skips CRC32C validation.
* **Per-page CRC and direct-map fill**: `read_pack_pages` checks every page's individual
  CRC32C against its 4-byte checksum entry before admitting any page. When `count` exceeds
  `max_pages`, all `count` verified pages satisfy the caller's output, and only the last
  `max_pages` pages are inserted into `p % max_pages` because earlier pages in the run map
  to the same slots.
* **Failure isolation**: multi-page cold reads stage into a private buffer, and
  `session_t::read` copies into the caller's buffer only after the whole read succeeds.
  Any stat, header, range, `Content-Range` or per-page CRC failure leaves the caller's
  buffer untouched, admits no pages from the failed run and evicts all cached pages and
  the cached header for that pack.

The default store implementation falls back to ordinary range reads. The S3
backend uses the supplied size, and the native test hooks forward it. Raw range
reads and external object reads are unchanged. Rebuild C++ store implementations
against the updated `object_store_t` interface. The C API is unchanged.

For the C++ option to overlap cold runs from distinct packs in one call, see
[Concurrent cold pack reads](history/concurrent-cold-pack-reads.md). The comparisons below
use the serial default.

### Compare identical reads on loopback

Use the offline build from the [live S3 measurements](history/m79d-s3.md). Run the binary directly. `--cache`
is a loopback option only. The live binary and report runner retain the original
uncached experiments, and none of the `--cache` figures below measure or claim
live S3 latency, throughput or cost.

```sh
"$off/bench_s3_loopback"
"$off/bench_s3_loopback" --cache
"$off/bench_s3_loopback" --sweep
"$off/bench_s3_loopback" --sweep --cache
```

The cache holds all nine 4 KiB native pages (36 KiB of payload). Counts are per session,
including open and close in each total. Response bytes exclude headers. Each pair uses
the same file offsets, call order and value checks, with a fresh reader for each trial.

`Pages only` records the page cache alone at `81553f89035`. `Pages and size` records
per-page stat reuse prior to run coalescing at `ea1e01dab49`. `Coalesced runs` records
the current `--cache` behavior. `Bytes off` and `Bytes on` show response body bytes
without caching and with any of the three cache implementations, respectively.

| Workload | Requests off | Pages only | Pages and size | Coalesced runs | Bytes off | Bytes on |
|---|---:|---:|---:|---:|---:|---:|
| Open (both workloads) | 26 | 14 | 11 | 11 | 28,979 | 16,679 |
| First 64 B selection | 5 | 5 | 3 | 3 | 4,100 | 4,100 |
| Repeat that selection | 5 | 1 | 1 | 1 | 4,100 | 0 |
| Baseline scan | 45 | 37 | 23 | 8 | 36,900 | 28,700 |
| **Baseline total** | **81** | **57** | **38** | **23** | **74,079** | **49,479** |
| Sixteen adjacent 64 B reads in the sweep | 80 | 20 | 18 | 18 | 65,600 | 4,100 |
| Sweep scan | 45 | 9 | 9 | 1 | 36,900 | 0 |
| **Sweep total** | **186** | **78** | **59** | **45** | **160,179** | **49,479** |

Exact per-phase loopback counts for current `--cache` (`Coalesced runs`), identical across
all trials (4 baseline trials and 8 sweep trials; `GET` is `GET 200 + GET 206`):

| Workload and phase | Logical bytes | HEAD 200 | GET 200 | GET 206 | Total requests | Response bytes |
|---|---:|---:|---:|---:|---:|---:|
| `open` (both) | 0 | 6 | 2 | 3 | 11 | 16,679 |
| `slab_cold` | 64 | 1 | 0 | 2 | 3 | 4,100 |
| `slab_repeat` | 64 | 1 | 0 | 0 | 1 | 0 |
| `full` | 32,768 | 4 | 0 | 4 | 8 | 28,700 |
| `close` (both) | 0 | 0 | 0 | 0 | 0 | 0 |
| **Baseline `--cache` session** | **32,896** | **12** | **2** | **9** | **23** | **49,479** |
| `within64` | 64 | 1 | 0 | 2 | 3 | 4,100 |
| `straddle64` | 64 | 1 | 0 | 2 | 3 | 8,200 |
| `aligned4k` | 4,096 | 1 | 0 | 2 | 3 | 4,100 |
| `shifted4k` | 4,096 | 1 | 0 | 2 | 3 | 8,200 |
| `small16x64` | 1,024 | 16 | 0 | 2 | 18 | 4,100 |
| `contig1024` | 1,024 | 1 | 0 | 2 | 3 | 4,100 |
| `full32k` | 32,768 | 1 | 0 | 0 | 1 | 0 |
| **Sweep `--cache` session** | **43,136** | **28** | **2** | **15** | **45** | **49,479** |

Both workloads fill nine pages in one pack and transfer 49,479 body bytes. Relative to
`ea1e01dab49`, baseline `--cache` drops from 38 requests (17 HEAD and 21 GET) to 23
(12 HEAD and 11 GET: 2 GET 200 and 9 GET 206). During `full`, warm pages 0 and 4 split
pages 0..8 into four homogeneous runs: warm page 0 (1 HEAD), cold pages 1..3 (1 HEAD and
2 range GETs for 12,300 bytes), warm page 4 (1 HEAD) and cold pages 5..8 (1 HEAD and 2
range GETs for 16,400 bytes).

In the sweep, `--cache` drops from 59 requests at `ea1e01dab49` (38 HEAD and 21 GET) to 45
(28 HEAD and 17 GET: 2 GET 200 and 15 GET 206). Each two-page cold read (`straddle64` and
`shifted4k`) coalesces into one cold run (1 HEAD and 2 range GETs for 8,200 bytes instead
of 2 HEAD and 4 range GETs), while the three single-page cold reads (`within64`,
`aligned4k` and `contig1024`) remain at 3 requests and 4,100 bytes each.

The sixteen `small16x64` calls still execute separately with no read-ahead or cross-call
coalescing: the first uses three requests and each of the other fifteen uses one HEAD
(18 requests, saving 77.5% vs 80 uncached, compared with 93.75% when the live S3 run replaced sixteen
calls with one `contig1024` read). In `full32k`, all nine pages are already warm, so the
entire 32 KiB scan executes as one warm run with a single HEAD and zero response bytes
(down from 9 HEADs at `ea1e01dab49`). Neither workload predicts the cost of a cold scan on
a larger file.
