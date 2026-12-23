# Verified pages in a pinned reader

A second read of the same 64 bytes needs one HEAD instead of three HEADs and two
range GETs. The reader still checks that the pack exists and has the expected size.
This is a loopback result, not a live S3 latency measurement. The [M7.9d live
measurements](m79d-s3.md) used the uncached driver.

## Opt in

Pass `max_pages` to `os_begin_read_cached(store, mode, selector, name, verify,
max_pages, &txn)`. Use `OS_COMMIT` for a commit or `OS_BRANCH` for a local branch.
S3 still requires an exact commit. The engine setting is `engine_config_t::page_cache_max`.
Zero disables the cache. `os_begin` and `os_begin_with_map` retain their old behavior.
Writers never use the cache, including when they read inherited or staged data.

Each reader starts empty and owns its pages until eviction, abort or destruction.
A branch reader keeps the commit it opened even if the branch advances. The cache
allocates slots on demand. It retains at most `max_pages` complete pages plus bookkeeping;
a miss needs a temporary page. Page `p` uses slot `p % max_pages`, so strides that are
multiples of the capacity can cause repeated eviction even at low occupancy.

The reader resolves the mapping before lookup. A hit requires the same pack identifier
and the same byte offset after resolving any native extent. Page size, store and commit
are fixed for the session. Only a full native page that passed range and CRC32C checks
can enter the cache. External bases and Onion sidecars do not enter it.

Every hit checks pack size and the range for the remaining extent before returning
bytes. A pack read or validation error drops that pack's cached pages and header.
The cache assumes immutable packs: a same-size overwrite in storage cannot be detected
by a size check. Hits return the bytes verified on fill. Do not use this mode to audit
stored data for later changes.

## Compare identical reads on loopback

Use the offline build from [M7.9d](m79d-s3.md). Run the binary directly. `--cache`
is a loopback option only. The live binary and report runner retain the original
uncached experiments.

```sh
"$off/bench_s3_loopback"
"$off/bench_s3_loopback" --cache
"$off/bench_s3_loopback" --sweep
"$off/bench_s3_loopback" --sweep --cache
```

The cache holds all nine 4 KiB file pages (36 KiB of payload). Counts are per session,
including open and close in each total. Response bytes exclude headers. Each pair uses
the same file offsets, call order and value checks, with a fresh reader for each trial.

| Workload | Requests off | Requests on | Response bytes off | Response bytes on |
|---|---:|---:|---:|---:|
| Open (both workloads) | 26 | 14 | 28,979 | 16,679 |
| First 64 B selection | 5 | 5 | 4,100 | 4,100 |
| Repeat that selection | 5 | 1 | 4,100 | 0 |
| Baseline scan | 45 | 37 | 36,900 | 28,700 |
| **Baseline total** | **81** | **57** | **74,079** | **49,479** |
| Sixteen adjacent 64 B reads in the sweep | 80 | 20 | 65,600 | 4,100 |
| Sweep scan | 45 | 9 | 36,900 | 0 |
| **Sweep total** | **186** | **78** | **160,179** | **49,479** |

The sixteen calls still execute separately. The first uses five requests and each
of the other fifteen uses one HEAD. This saves 75% of requests, not the 93.75%
that M7.9d measured by replacing sixteen calls with one. The other sweep selections
remain cold. The final scan benefits from the earlier reads: all nine pages are warm
in the sweep, but only two are warm in the baseline. Neither result predicts the
cost of a cold scan on a larger file.
