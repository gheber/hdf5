# objperf: paired reads, local workloads and opt-in S3 writes

> **Tool reference.** This page describes how to run `objperf` and read its output. It retains
> loopback measurements for [map experiments](#map-experiments). For the main comparisons see
> [benchmark results](benchmark-results.md); for method see
> [performance](performance.md). The S3 write path is opt-in and live runs need explicit approval.

`objperf` is a standalone CLI with seven modes: `read` (default, also selectable as `--mode=read`) and the six write modes `write`, `update`, `commit`, `append`, `history` and `mixed`. All six run locally by default. The first three also support S3. Read mode reads one fixed-size integer or float
dataset selection from two sources, one after the other, and compares the bytes.

Each repeat opens source A and B in alternating order (A first on even repeats), reads the
selection, closes, then compares the buffers. Timers cover only the open (`H5Fopen`, `H5Dopen2`,
dataset metadata) and the `H5Dread` calls, reported apart. Close, comparison and printing are not
timed. Logical throughput is selected bytes divided by read time. The selection is `--blocks`
hyperslabs of `--rows` rows of dimension 0, starting at `--start`, spaced `--stride` rows apart
(default contiguous). Any HDF5 error, or any shape or byte difference, makes the exit code 1.

## Build

```sh
P=<workspace>/build/objstore/release/feature/object-store-vfd/hdf5-prefix
O=<workspace>/build/objstore/release/objperf-120000
cmake -S objstore -B $O/native -DCMAKE_BUILD_TYPE=Release -DHDF5_ROOT=$P \
  -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_WITH_S3=OFF -DOBJSTORE_ENABLE_TEST_HOOKS=OFF
cmake --build $O/native --target objstore_vfd -j4
g++ -std=c++23 -O2 -Wall -Wextra -I$P/include -Iobjstore/include \
  objstore/tools/objperf.cpp objstore/tools/objperf_write.cpp -o $O/objperf \
  -L$O/native -L$P/lib -Wl,-rpath,$O/native:$P/lib \
  -lobjstore_vfd -lobjstore_engine -lhdf5 -lobjstore_store -lcrypto -pthread
```

## Write locally

```sh
$O/objperf --mode=write --store=$O/run1 --elements=1048576 --updates=3 --update-elements=1024
```

Put `--mode=write|update|commit|append|history|mixed` first. Defaults: `--elements=1048576`, `--update-elements=1024`, `--updates=0` for `write`, `--updates=1` for the other five (at least 1 is required there). `write` times every version, including version 0.
`update` and `commit` seed version 0 untimed. `commit` runs the same sequence as `update` but keeps only `publish` and `free` timers. The parent must exist.
The command creates a new local directory exclusively, refuses even an empty existing directory,
and leaves it in place on success or failure. Keep the external base, store and journal together.
No remote backend or plugin is needed for writes.

An empty sec2 base seeds `main`. In `write`, `update` and `commit`, version 0 writes `/data` through the transactional driver as a
one-dimensional array of little-endian unsigned 32-bit integers, initially equal to their indices.

Each update writes a contiguous range of `--update-elements` values, starting at zero and
advancing by that width modulo the number of valid starts. Version v sets index i to i + v
modulo 2^32. The dataset has at most 16,777,216 elements. The width must be positive and smaller
than `--elements`, but it is checked only when `--updates` is at least 1 or `--update-elements` is
given. A small dataset with no updates (for example `--elements=4096 --updates=0`) is therefore valid.

The series modes (`append`, `history`, `mixed`) grow the dataset to `--elements + --updates * --update-elements`
values. That final size must not exceed 2^26 (67,108,864). A larger request is refused with exit code 2
before any store is created or any data is allocated. `write`, `update` and `commit` do not grow the
dataset and are not subject to this bound.
Zero updates writes only version 0.

### Append, history and mixed

These three modes use a chunked dataset with maximum extent unlimited and chunk size equal to
`--update-elements` (the small width). Publication of version 0 (`--elements` values) is always untimed.
Version v grows `/data` by `--update-elements` through `H5Dset_extent` and writes only the new tail
(`start` = `elements + (v-1)*width`, index i holds i + v modulo 2^32), so snapshot v holds
`elements + v*width` values. The `write` timer includes `H5Dset_extent`.

| Mode | Timed publications | Timed whole-snapshot reads |
|---|---|---|
| `append` | versions 1..N | none |
| `history` | none (publication runs untimed) | every version 0..N, after all publications |
| `mixed` | versions 1..N | after each publication v, the previous version v-1 |

A read row is a `transaction` record with `start` 0, `elements` equal to the snapshot size, only
`timers_s.read` set (one `H5Dread`; comparison is outside the timer) and only
`counters.logical_bytes` set. It opens the exact commit through the verified page cache (`verify=1`,
256 pages). In the final verification pass, `history` emits a timed read row followed by `verified`
for each version. Other modes emit only `verified` per version in that pass. `mixed` times reads
of versions 0..N-1 immediately after publishing versions 1..N, respectively.

Each version reports its distinct commit ID and logical bytes. Text output `write_ms` covers
`H5Dwrite` only (`n/a` in `commit` mode; in the series modes it includes `H5Dset_extent`). The legacy text
`publication_ms` is `close` + `decide` + `publish`: from the end of `H5Dwrite` to the end of `os_publish`
(handle closure, `os_close`, approval, publication). In `commit` mode it is `publish` only, because the
other phases are not timed. Earlier versions of this document and tool omitted `close`. Setup and
value comparisons are not timed. History and mixed read lines print `read version=V commit=ID bytes=N read_ms=X`.
After the last publication the tool reopens every dataset version by exact commit ID through the
cached reader (`os_begin_read_cached` with `verify=1` and 256 pages, see
[verified page cache](verified-page-cache.md)) and checks the shape, type and all elements,
including unchanged ranges. Writers do not use the cache. A failure returns nonzero.

## Write to S3 (experimental, opt-in)

Use the Linux CMake `objperf` target with shared HDF5 and a compatible ROS3 driver, not the
manual local build above. Enable `OBJSTORE_WITH_HDF5`, `OBJSTORE_WITH_S3`,
`OBJSTORE_ENABLE_TEST_HOOKS`, `OBJSTORE_LIVE_S3_WRITE` and `OBJSTORE_LIVE_S3_SLOTS`.
These gates apply even to loopback. They do not authorize a live run.

For an existing anonymous S3 emulator on `127.0.0.1`, for example:

```sh
objperf --mode=update --store=/tmp/objperf-new --format=jsonl \
  --s3-bucket=test-bucket --s3-region=us-east-1 --s3-loopback-port=9000 \
  --elements=4096 --updates=1 --update-elements=64
```

Put `--mode` first. Supply each option at most once. JSONL, a new **local** directory for the
base image and journal, a bucket name (not a URL) and a region are required. Any S3 option
or request price selects this path. Choose exactly one target:

- **Loopback:** `--s3-loopback-port=1..65535`, with neither live flag. The tool does not start a server.
- **Live S3:** omit the port. Only bucket `gheber-hdf5-objstore-test` in region `us-east-2` is accepted, and
  the run uses a fresh prefix `experiments/objperf/<epoch nanoseconds>`. Supply all of:
  `--allow-live-s3-write` and `--retain-s3-objects` (explicit acknowledgment; the tool never deletes
  objects, even on failure), `--cleanup-scheduled-by=YYYY-MM-DDTHH:MM:SSZ` (a cleanup deadline in the
  future and at most seven days away), `--read-usd-per-1000=R`, `--put-usd-per-1000=P` and
  `--campaign-remaining-usd=B`, `--transfer-usd-per-gb=T`, `--storage-usd-per-gb-month=S` and
  `--reserve-usd=X` (cleanup and other costs). Each of these USD values must be positive, finite and `<= 10`, and
  you supply them explicitly as conservative upper rates. Preflight requires
  `max_requests * max(R, P) / 1000 + G * T + G * S * 7/28 + X <= B`, where `G` is `--max-s3-bytes` in decimal GB.
  It is conservative: every request is priced at the higher rate, and the whole byte cap counts both as
  transfer and as stored for seven days.
  Optional caps: `--max-s3-requests=1..2048` (default 512) and `--max-s3-bytes=1..268435456` (default 64 MiB).
  The default AWS credential chain is used. Loopback rejects every live-only option.
- **Preflight:** add `--preflight-only` to run all gates offline. It prints one `preflight` JSON line, and
  creates no directory and uses no network or credentials.
- **Limits:** the whole run, reservation and verification included, shares one request and one
  request-plus-response body byte budget. Each exchange reserves its worst case before it is sent, and the
  transport refuses it when the budget cannot cover it. Retries are off, and the run has a 300 s deadline.

Before attempting to reserve `experiments/objperf/<epoch nanoseconds>`, the writer creates
`<store>/s3-destination.json` exclusively (mode `0600`) and syncs the file and its parent
directory. If saving fails, it does not attempt reservation. The file records `s3_bucket`,
`s3_region`, `s3_prefix`, `s3_loopback`, `s3_loopback_port` (zero for live S3), `s3_max_requests`, `s3_max_bytes`,
`s3_cleanup_by_unix` (zero for loopback) and `lineage_id`.
It identifies the intended destination even if the reservation reply is lost and no `run` line
appears. It does not prove that reservation succeeded. You cannot supply a prefix or resume a run.
The `run` line adds `backend`=`s3` and the first four destination fields to the usual metadata.

If a publication outcome is unknown, including during setup, the writer reports `OS_UNKNOWN`
on stderr with the operation ID, attempted commit ID (when available), journal path and reason.
It exits with status 1 without aborting or automatically retrying the unresolved publication.
**Preserve `<store>/journal` and `s3-destination.json`.** The publication may have succeeded.

Only **one measured publication** is supported. Keep the default update count: `write` takes
`--updates=0` (version 0); `update` and `commit` take `--updates=1` (version 1 after an untimed
seed). The local size and width limits apply. There is no S3 `append`, `history` or `mixed`.
The writer publishes the empty HDF5 image as native pages and checks every dataset version
by exact commit ID. It then reads the `main` ref and requires its tip to match the final commit ID.
Only after both checks pass does it emit `transaction`, one `verified` per version and a `summary`.
If a snapshot check fails or `main` is unreadable or points elsewhere, published objects may remain.

### Map experiments

```sh
objperf --mode=update --store=/tmp/objperf-bundle --format=jsonl \
  --s3-bucket=test-bucket --s3-region=us-east-2 --s3-loopback-port=9000 \
  --elements=1048576 --update-elements=1024 --map=bundle
```

Use a fresh directory for each run. Omit `--map=bundle` for the fixed baseline.
`--page-log2=12..16` sets the initial page size (default 12, or 4 KiB). `--map=fixed|hybrid|bundle`
defaults to fixed. Hybrid and bundle require 4 KiB pages. Live S3 accepts just one
of `--map=hybrid`, `--map=bundle` or `--page-log2=15`, only at the default
`--elements=1048576` and `--update-elements=1024`, and only through the full live path below (both
acknowledgements, cleanup deadline, prices and campaign budget, request and byte caps, `write`, `update` or
`commit`, JSONL). Live `--map=fixed`, other page sizes, both options together, other
sizes, local stores, duplicate options and invalid values fail with exit 2 before directory or network use.
Use `--preflight-only` to check a live command line offline.

Bundle is a private format for this run, including the base and seed. It keeps fixed page mappings
but stores the root and up to eight compact leaves in one compressed node (`OSBNDL01`). The slot
build needs zlib 1.2.9 or later. Ordinary readers cannot follow these embedded leaves. The CLI caps
bundle runs at 1,048,576 elements. If the compressed map cannot fit in one node, publication fails
rather than switching layouts. The writer reads the entire new node back from the same key before
writing the branch slot. A mismatch prevents the slot write.

Bundle verification requires a fresh Linux process. After publication the writer spawns
`/proc/self/exe` with a private socket. The reader attaches read-only with a GET of `_reserved`.
It receives the exact commit IDs and workload dimensions, reconstructs the expected values,
reads every dataset snapshot through the bundle decoder and checks the final `main` tip.
The reader has no journal. It uses only the remaining requests, body bytes and time. Its traffic
counts in `verify`. A missing result, abnormal exit or failed check suppresses all success rows.
There is no fallback to the writer. Offline preflight checks the gates, not remote objects.
 The prototype does not support resuming a run or recovering
a bundled snapshot with ordinary readers. Preserve the journal and destination file on `OS_UNKNOWN`
as described above; do not retry automatically.

Example loopback measurements from `tests/tools/test_objperf_nodepack.py` for 4 MiB of data and a
4 KiB edit, in **write / update / commit** order. Whole runs include setup and snapshot verification.
PUT bytes include prepare and publish only. Compressed sizes vary between runs.

| Map | Node PUTs | Publish requests | Whole requests | Node PUT bytes | Pack PUT bytes |
|---|---|---|---|---|---|
| Fixed | 6 / 2 / 2 | 21 / 19 / 19 | 94 / 177 / 177 | 29428 / 6620 / 6620 | 4206728 / 12428 / 12428 |
| Bundle | 1 / 1 / 1 | 11 / 12 / 12 | 80 / 150 / 150 | 8380 / 8432 / 8428 | 4206728 / 12428 / 12428 |

Bundle reduces requests without increasing pack bytes, but even a small edit rewrites the entire
map and uploads more node bytes than fixed. Hybrid uses 3 / 2 / 2 node PUTs and 15 / 19 / 19 publish
requests, with 12428 pack bytes for the update. Larger pages (`--page-log2=15`) use 1 / 1 / 1 node
PUTs and 11 / 16 / 16 publish requests but increase update pack bytes to 65672. These counts do not
predict live S3 latency.

## Paired reads

Sources: `--a-vfd`/`--b-vfd` is `sec2`, `ros3` (anonymous access, `--region`) or `objstore`.
`--*-file` is the path or URL. For `objstore`, `--*-info` is the VFD string `commit=ID;options`,
and `HDF5_PLUGIN_PATH` must name the directory with `libh5fd_objstore.so`.
Other options: `--repeats` (default 3), `--max-bytes` (selection limit, default 64 MiB), `--label`.

For this example, set `plugins` to the plug-in directory and `id` to the snapshot's nonzero
64-digit lowercase hexadecimal commit ID. Substitute your bucket, file key and store prefix.

```sh
HDF5_PLUGIN_PATH="$plugins" "$O/objperf" --dataset=/gt1l/heights/h_ph --rows=100 --blocks=4 --stride=1000 \
  --a-label=ros3 --a-vfd=ros3 --a-file=https://BUCKET.s3.us-east-2.amazonaws.com/KEY.h5 \
  --b-label=objstore --b-vfd=objstore --b-file=s3://BUCKET/PREFIX \
  --b-info="commit=$id;region=us-east-2"
```

## JSONL output

Add `--format=jsonl` (default `text`) to any mode. Stdout then holds one JSON object per line,
flushed per line; stderr keeps diagnostics. Validate each line against
[objperf.schema.json](objperf.schema.json) (JSON Schema 2020-12, `schema` is `objperf.result`,
`schema_version` is `1`). Every record has `schema`, `schema_version`, `record` and `run_id`
(`<epoch nanoseconds>-<pid>`, from `system_clock`; digits, a hyphen, digits). Records are closed objects. Older `objperf.result` v1 `sample` and `transaction` records may omit `http`.
Treat an omitted field like `null`: telemetry is unavailable, not zero.

| `record` | Mode | Fields beyond the envelope |
|---|---|---|
| `run` | all | `metadata`; S3 writers add the five target fields above; read mode adds `mode`="read", `dataset`, `rows`, `blocks`, `start`, `stride`, `repeats` |
| `sample` | read | `repeat`, `label`, `vfd`, `file`, `info`, `verified`=true, `timers_s`, `http`, `counters` |
| `mismatch` | read | `repeat`, `shape_equal`, `first_diff_byte` |
| `error` | read | `repeat`, `message`, `a_ok`, `b_ok` |
| `summary` | read | `label`, `median_open_s`, `median_read_s`, `bytes`, `median_mib_s` |
| `result` | read | `errors`, `mismatches`, `status` (`ok` or `FAILED`) |
| `transaction` | write modes | `mode`, `version`, `commit`, `start`, `elements`, `timers_s`, `http`, `counters` |
| `verified` | write modes | `version`, `commit`, `elements`, `ok` |
| `summary` | write modes | `verified` (count), `ok` |

`summary` has two shapes: read mode has `label`, write modes have `verified`. `sample` is the read per-repeat record; write modes emit `transaction` instead. `transaction.mode` is one of the six write modes. `metadata` holds `tool`,
`started_utc`, `host`, `pid`, `hdf5_version`, `compiler`, `build_type` (null if not defined at
build), `timer`=`steady_clock`, `time_unit`=`seconds` and the redacted `argv`.

Units: all `timers_s` values are seconds (wall time, `steady_clock`), printed with nine decimals;
`null` means the phase does not exist for that record. Byte counters are bytes. `median_mib_s` is
MiB (2^20 bytes) per second of read time. Counters: `logical_bytes` (bytes selected or written
through HDF5), `eoa_bytes`/`eof_bytes` (`os_info` after publish), `store_dir_bytes` (regular file
bytes under `<store>/store` after the version) and `store_dir_bytes_delta` (growth caused by that
version). Read samples and `history`/`mixed` read rows leave these four publication counters
`null`. Every timer and counter key is present. `null` means unmeasured, not zero.

Redaction: query strings are cut from `file` and argv values; values of `*-info` items whose key
contains secret, token, password, session, credential or key become `REDACTED`.

### Cache and HTTP telemetry

For paired JSONL reads, use the matching Linux CMake `objperf` and `objstore_vfd_plugin`
targets. The manual link above does not export the telemetry hook. With the hook, local and
S3 `objstore` samples report page `cache_hits` and `cache_misses` in `counters`. Only an
instrumented `s3://` source reports `http` as an object. For local sources, `sec2`, `ros3`,
plugins without the hook and all local `transaction` records, `http` and the four HTTP counters
are `null`. Without cache observations the two cache counters are also `null`.

`http` holds totals for one source and repeat. `http.phases.open`, `.read` and `.close`
each repeat the same fields for setup, the block loop and cleanup, respectively. These are
activity counts and durations, not `timers_s`: close can report activity even though its
wall time is not timed. Do not add the phase values to the sample totals.

| Fields in each total or phase | Meaning |
|---|---|
| `requests`, `head`, `get`, `put` | HTTP attempts, including retries. `requests` is the sum of the three methods. |
| `ranged_get`, `retries` | GETs with a range and attempts marked as retries. Both are already counted in `requests`. |
| `objects` | Attempts by object class: `pack`, `node`, `commit`, `ref`, `slot`, `external`, `other`. No object keys. |
| `request_body_bytes`, `response_body_bytes` | Payload supplied to or received from the transport, not wire traffic or HDF5 logical bytes. |
| `acquire_total_ns`, `stream_total_ns` | Sums of connection acquisition and stream durations in nanoseconds. Concurrent attempts can overlap. |
| `ttfb_samples`, `ttfb_total_ns` | Count and sum of nonzero time-to-first-byte measurements. The sum is `null` without samples. |
| `peak_in_flight`, `busy_ns`, `overlap_ns` | Maximum simultaneous attempts and elapsed nanoseconds with at least one or at least two attempts in flight, respectively. |
| `cache_hits`, `cache_misses` | Page cache events during VFD reads, not HTTP attempts. |
| `estimated_request_usd` | Estimated request charges in US dollars, or `null` without sufficient pricing. |

`counters.requests` and `counters.retries` mirror the HTTP totals. `counters.bytes_read`
counts response bodies and `counters.bytes_written` counts request bodies.

For an S3 `transaction`, `http` covers the **whole run through verification**, not just the
measured publication. Its `phases` object has exactly these four entries:

| Phase | Activity |
|---|---|
| `setup` | Store reservation, genesis, base image publication and any untimed version 0 seed |
| `prepare` | Measured transaction from open through close and approval, even in `commit` mode |
| `publish` | Publication, status inspection and writer release |
| `verify` | Checks of all pinned dataset versions, including the seed, and the final `main` ref lookup |

Exchanges count in the phase where they finish. Busy time splits at phase boundaries.
`timers_s.publish` measures only `os_publish`; `logical_bytes` counts only the measured write.
Both directory counters are null. `cache_hits` and `cache_misses` are required and null in
`counters`, the HTTP total and every writer phase: the transport cannot observe the verification
cache. Paired read HTTP objects still require numeric cache counts.

Read mode and S3 writers accept `--read-usd-per-1000=N` for HEAD and GET and `--put-usd-per-1000=N`
for PUT, each at most once with a finite rate from 0 through 1e12. For each total or phase,
the estimate is `((head + get) * read_rate + put * put_rate) / 1000`. Supply at least one
rate and a rate for every method group used in that scope. With a rate supplied, an idle
phase costs zero. The estimate excludes storage and data transfer.

### Timing boundaries

| Timer | Read sample | Write transaction |
|---|---|---|
| `open` | `H5Fopen`, `H5Dopen2`, dataspace and type queries (file access property setup excluded) | `os_begin` and `os_open` |
| `read` | sum of the `H5Dread` calls only (hyperslab selection excluded) | null for publications; the one `H5Dread` of a history or mixed read row |
| `write` | null | `H5Dwrite`, including the preceding `H5Dset_extent` for timed appends in `append` and `mixed` |
| `close` | null (not timed) | end of write to end of `os_close`, including dataset and dataspace handle closure; null in `commit` |
| `decide` | null | `os_decide` approval |
| `publish` | null | `os_publish` |
| `free` | null | `os_free` of the writer |

In `commit` mode `open`, `write`, `close` and `decide` are null; the work still runs untimed
before `publish`, and the legacy text `publication_ms` is `publish` alone. Directory sizing, JSON output and buffer comparisons
are never timed. Only `history` times `H5Dread` during final verification. `mixed` times its
interleaved reads, not the final pass.

### Behaviour and limitations

- Read `sample` records are emitted only when both sources of a repeat succeeded and matched.
  A failed repeat gives `error`; a differing repeat gives `mismatch` and no samples. Read `summary`
  lines are omitted when any error or mismatch occurred. Exit code is 1 then.
- Read `summary` and `result` come at the end; a crash leaves only the completed lines. A write
  failure prints to stderr, exits 1, and leaves no `summary` or `result`.
- In write modes `run` lacks `mode`; take it from `transaction`. `verified` records come after all
  publications (in `mixed`, after the interleaved read rows; in `history`, interleaved with its read rows). No `verified` or `summary` record is written for an unverified run.
- One process reads the sources sequentially. The VFD can issue concurrent requests.
  There is no warm-up or cache control: the first repeat includes cold effects.
  Medians use the repeats of one run only. Times are not corrected for clock or I/O noise.
- Directory counters walk the store after each version and are local-filesystem figures only.
- Series modes grow one dataset and read whole snapshots, so read cost rises with version.
  The seed publication is untimed, but `history` and `mixed` both time a read of version 0.
- Read rows go through the verified page cache; they are not cold-cache numbers.

### Examples

```sh
$O/objperf --mode=append  --store=/tmp/a --elements=1048576 --updates=8 --update-elements=1024
$O/objperf --mode=history --store=/tmp/h --elements=1048576 --updates=8 --update-elements=1024 --format=jsonl
$O/objperf --mode=mixed   --store=/tmp/m --elements=4096 --updates=4 --update-elements=64 --format=jsonl
$O/objperf --mode=commit  --store=/tmp/c --elements=4096 --updates=2 --update-elements=64
$O/objperf --mode=read --dataset=/data --a-vfd=sec2 --a-file=a.h5 --b-vfd=sec2 --b-file=b.h5 --format=jsonl
```

### Engine loopback control: objperf_slots

`bench/objperf_slots.cpp` (CMake: `bench/objperf_slots.cmake`, built only with `OBJSTORE_LIVE_S3_SLOTS=ON`,
which also needs `OBJSTORE_ENABLE_TEST_HOOKS`, `OBJSTORE_WITH_S3` and `OBJSTORE_LIVE_S3_WRITE`; no `add_test`)
is a separate executable, not an `objperf` mode. It is an offline engine-level writer control on a
127.0.0.1 S3 emulator. It makes no HDF5 data calls; HDF5 is linked only for the shared serializer and metadata.
It writes disjoint pages into `--leaves` sibling radix leaves (`--pages` per leaf, 1 to 256), publishes once,
and compares `concurrent_sibling_heads=false` (arm A, serial) with `true` (arm B, concurrent) in ABBA order
(`--rounds`, `--warmup` unmeasured pairs).

Its output is **distinct**: schema name `objperf.engine_slots` (not `objperf.result`), same `schema_version` 1,
same run id format and the shared `timers_s`/`counters` shape, but with extra records (`comparison`) and extra fields
(`arm`, `client`, `server`, ...). It fills `counters.requests`, `bytes_read` and `bytes_written`
from its own client HTTP sink. Its `close` timer is `flush()` and `decide` is unused. The schema file in this
directory does **not** validate it. The result is one control on one machine, with no confidence interval, and says
nothing about real S3 latency.

### Validation

```sh
$O/objperf --mode=update --store=/tmp/x --updates=2 --format=jsonl > out.jsonl   # any of the six local modes
python3 -c 'import json,jsonschema,sys
v=jsonschema.Draft202012Validator(json.load(open("objstore/docs/objperf.schema.json")))
[v.validate(json.loads(l)) for l in open(sys.argv[1])]' out.jsonl
```

The schema was checked against output of all six local modes (`write`, `update`, `commit`, `append`,
`history`, `mixed`) with `--elements=4096 --updates=2 --update-elements=64`, and `tests/tools/test_objperf.py` covers a paired `sec2` read and a failed read (`error`, `result` with `FAILED`).
