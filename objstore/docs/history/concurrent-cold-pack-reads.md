# Concurrent cold pack reads

On anonymous CRT loopback, width 4 reduced the median time to read four cold packs
in each of four runs, both with and without added delay. It did not reduce requests
or response bytes. This measures one C++ `session_t::read`, not the C API,
`H5Dread` or AWS performance. It gives no worst-case latency or cost estimate.

## Opt in from C++

Pass `engine_config_t{.page_cache_max = 32, .pack_read_concurrency = 4}` to
`session_t::open_commit` on a direct `s3_store_t`. Width defaults to 1; 0 is serial
and values above 4 clamp to 4. Writers, uncached readers, other stores (including
wrappers) and callers with a thread-local HTTP test sink stay serial. The C API
has no width setting.

The [reader](../../src/engine/session.cpp) groups consecutive cold runs of plain
native `page` slots from distinct packs within one call. A repeated pack, hit,
extent, hole or external mapping ends the group. A lone run stays serial. The
caller resolves mappings and fetches one run alongside up to three workers;
if launch fails it fetches the unlaunched runs itself.

Each run has private header state and a payload buffer of at most
`max(1, floor(1 MiB / page_size))` pages. At 4 KiB per page that is at most
4 MiB of group payload at width 4, separate from checksums, transport buffers,
worker overhead, the full read staging buffer and the [verified page cache](../verified-page-cache.md).
After all fetches finish and pass verification, the caller merges headers and
fills the same direct-mapped cache in logical order. On fetch failure it admits
nothing from that group, evicts every failed pack's header and pages, and leaves
the caller's output untouched. Earlier successful groups can remain cached.

## Read-only VFD: request slots versus pack width

The [read-only VFD](../readonly-vfd.md#experimental-overlap-s3-requests) counts HTTP
request slots, not packs. `concurrency=1` (default) is serial. At `2`, one pack can
fetch its payload and CRC32C entries together after header and geometry checks.
At `3` and `4`, the driver sets the S3 pack width to **two**, subject to the same
cache and cold run requirements above. The partition is static: `3` assigns two
slots to the first logical run and one to the second; `4` assigns two to each.
The second run at `3` issues its GETs in sequence even if the first finishes early.
A single run can use at most two slots. Separate reads never form a group.

An inherited HTTP hook disables VFD overlap. With `HDF5_OBJSTORE_STATS=1`, the
VFD measures `http_peak` across workers. It counts the maximum number of outstanding
requests per reader from admission to recording, not distinct packs in service
(`peak_packs` below). Timing can keep the peak below the slot limit.
The following results measure C++ pack width, not VFD concurrency.

## Loopback results

Each cell gives **median / p95 / observed maximum** in milliseconds. Pool the
36 `elapsed_ns` values per setting across all four runs, average ranks 18 and 19
for the median and use nearest rank 35 of 36 for p95. Wins count strictly shorter
times paired by run and trial within each row. No samples were discarded.

| Pack objects | Delay per pack request (ms) | Width 1 | Width 2 | Width 4 | Wins (1 : 4) |
|---:|---:|---:|---:|---:|---:|
| 1 | 0 | 11.801 / 32.945 / 106.376 | 13.105 / 33.122 / 39.756 | 8.782 / 28.400 / 29.080 | 15 : 21 |
| 1 | 5 | 40.707 / 88.898 / 138.735 | 40.385 / 134.359 / 155.367 | 40.532 / 74.202 / 166.525 | 15 : 21 |
| 4 | 0 | 39.627 / 82.867 / 97.914 | 30.699 / 87.002 / 105.506 | 27.012 / 61.721 / 391.547 | 8 : 28 |
| 4 | 5 | 136.051 / 202.104 / 205.422 | 72.170 / 118.478 / 122.316 | 54.468 / 116.105 / 230.759 | 1 : 35 |

With four packs and 5 ms delay, `peak_packs` reached the configured width on
every read. It counts distinct packs in service from responder admission until
reply preparation ends, before socket send. Without added delay, only 1/36 reads
at width 2 and 6/36 at width 4 reached a peak of two; none exceeded two. The
one-pack control never overlapped. Its timings also varied, and the four-pack
width-4 maximum exceeded serial at both delays. The repeated median improvement
does not imply a faster tail or sustained four-way service.

Each pack required one HEAD and three range GETs (64-byte header, eight 4 KiB
pages and 32 checksum bytes). Including the leaf node, every one-pack read used
2 HEADs and 4 GETs for 45,184 body bytes; every four-pack read used 5 HEADs and
13 GETs for 143,776 body bytes, independent of delay and width.

## Reproduce

From the repository root, set `off` to an external Release build directory and
`crt` to the installed CRT prefix. The [benchmark](../../bench/s3_pack_reads.cpp)
uses a local responder only.

```sh
cmake -S objstore -B "$off" -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$crt" -DOBJSTORE_WITH_S3=ON
cmake --build "$off" --target bench_s3_pack_reads
for run in 1 2 3 4; do
  "$off/bench_s3_pack_reads" --measure > "$off/pack-reads-$run.csv" || exit 1
done
```

Each invocation shares a store, excludes trial 0 for transport warmup and rotates
width order over trials 1–9. Each sample starts with a fresh pinned reader and
empty 32-page cache. The steady clock brackets only `read(0, out)` (32 or 128 KiB),
including node lookup, pack verification and copying. Setup, commit open, setting
the end of address space, output allocation, counter reset, result checks and
teardown are outside. Only pack HEADs and GETs incur the synthetic delay. The
regression rendezvous and corruption checks run separately, outside measurement.

The [432 raw samples](concurrent-cold-pack-reads.csv) retain source order and add
`run` 1–4 for `bench_s3_pack_reads-20261223T<time>Z.csv` at `214407`, `214545`,
`214603` and `214618`, respectively.
