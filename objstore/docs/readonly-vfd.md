# Read an object-store commit with stock HDF5 tools

For help choosing cache, validation and read-ahead settings, see the
[performance guide](performance.md#s3-validation-and-read-ahead). The
[benchmark results](benchmark-results.md) distinguish loopback traffic from live S3 measurements.

Build `h5objstore` and `objstore_vfd_plugin` from `objstore` against shared HDF5
**2.4.0** (`-DOBJSTORE_WITH_HDF5=ON`). Use `h5dump` and `h5stat` from that same
HDF5 installation. To read Deflate-filtered datasets, build the host HDF5 with
`HDF5_ENABLE_ZLIB_SUPPORT=ON` and check that the tools and plug-in load the same
HDF5 shared library (for example, with `ldd` on Linux). The experimental module
is in the build's `plugins` directory.
Set `HDF5_PLUGIN_PATH` to that directory. The `objstore` driver takes the store
location as its filename and selects an exact, nonzero, lowercase 64-digit hex
commit ID. It does not look up a branch or a latest version.

```sh
b=/absolute/path/to/objstore-build
export HDF5_PLUGIN_PATH="$b/plugins"
work=$(mktemp -d)
store="$work/store"
id=$("$b/h5objstore" import tools/test/testfiles/twithub.h5 "$store") &&
h5dump --vfd-name=objstore --vfd-info="commit=$id" -H "$store" &&
h5dump --vfd-name=objstore --vfd-info="commit=$id" -d /g1/g1.1/dset1.1.1 \
  -s 2,3 -c 2,3 "$store" &&
h5stat --vfd-name=objstore --vfd-info="commit=$id" "$store"
```

For S3, build with `-DOBJSTORE_WITH_S3=ON` and point the tool at an existing
`s3://bucket/prefix` with `--vfd-info="commit=$id;region=us-east-2"` (use the
bucket's region). Ordinary S3 reads use HTTPS and the default AWS CRT credential
chain; the reader needs access to the referenced objects. `;loopback-port=PORT`
selects anonymous HTTP at `127.0.0.1` for tests only. Do not use S3 options for
local paths. See [h5objstore](h5objstore.md) for how to prepare a store.

## Trusted HTTPS origin for read-only S3-compatible stores

Use this option only for an **existing**, trusted store. For example, the driver
configuration is `commit=ID;region=auto;endpoint=https://account.example.org`
with the filename `s3://test-bucket/images`. Replace `ID` with the exact commit.
This is not a reader for a single uploaded HDF5 file. The endpoint is part of
file identity. It must be a lowercase `https://` origin with a lowercase ASCII
DNS name with multiple labels and a letters-only final label other than `localhost`.
Use a bucket name of 3–63 characters with lowercase letters, digits, dots and
hyphens. Host and bucket labels must be 1–63 characters and cannot start or
end with a hyphen. The host is limited to 253 characters. No user info,
port (even `:443`), trailing dot, slash, path, query, fragment, IP literal or
escaping is accepted. Use `region=auto` only with this option. Do not combine
it with `loopback-port` or a local path. The full configuration must fit in
511 bytes.

Before opening, use a private process environment to set:

- `HDF5_OBJSTORE_TRUSTED_ENDPOINT` to the **exact** HTTPS origin approved by
  the operator, independently of the driver string. This pin alone does not
  select the endpoint. Do not copy it from untrusted input.
- `HDF5_OBJSTORE_ENDPOINT_ACCESS_KEY_ID` and `HDF5_OBJSTORE_ENDPOINT_SECRET_ACCESS_KEY`
  to a dedicated, bucket-scoped, read-only pair for that origin. Use a secret
  manager, not command arguments, the filename or the driver string. The ID
  accepts 1–128 ASCII letters, digits, `-` or `_`; the secret accepts 1–256
  printable non-space ASCII characters. No session token or refresh is supported.
  Keep the environment fixed for the process lifetime. Never reuse AWS keys.

The reader uses port 443, certificate and hostname verification, the endpoint
host for TLS and `Host`, and path-style requests such as
`/test-bucket/images/commits/ID`. It signs HEAD and GET with SigV4 scope
`DATE/auto/s3/aws4_request`. It disables environment proxies, never constructs
the AWS credential chain in this mode and never falls back to anonymous or
AWS requests. Missing trust or credentials, signing or TLS errors, redirects
and unexpected HTTP responses fail the operation. The transport does not retry;
a new call by HDF5 or a tool is a separate operation. This does not enable
an alternate endpoint for uploads, transactional writers or ROS3.

## Experimental: reuse validation of warm pages

The configuration string accepts one more field, `validation=strict` or
`validation=reuse`. The default is `strict`, which is the behavior documented in
[Verified pages in a pinned reader](verified-page-cache.md): every warm page hit
still stats the pack (on S3, a HEAD) before it returns cached bytes.

```sh
h5dump --vfd-name=objstore --vfd-info="commit=$id;validation=reuse" -H "$store"
```

Syntax is strict. The value is exactly the lowercase word `strict` or `reuse`,
with no spaces, no quotes and no other spelling (`Reuse`, `on`, `1` and an empty
value are rejected). The key may appear at most once, even with the same value
twice, and may be placed anywhere among the `;`-separated fields. Any other
unknown, empty or repeated field is still an open error. `validation` is not a
global setting: it belongs to the file access property list that carries it.
Two opens of the same store and commit with different policies are different
files to HDF5 (`H5FDcmp` compares the policy), so they never share one reader.

With `reuse`, a hit skips the pack stat only when all of these hold: the read
is a native `page` or `native_extent` page that already passed range and CRC32C
checks on fill in this reader, and the decoded pack header is still cached. The
reader still checks the pack geometry, page size, offset alignment and the whole
remaining extent against the cached header, locally. A cold page, a page that
was evicted, an external base page, a missing header and every writer path use
the ordinary checks for that path.

**Risk.** Under `reuse`, a pack that is deleted, truncated or enlarged after a
page was warmed is not noticed for that page: the reader returns the bytes it
verified when it filled the cache. A cold page of the same damaged pack still
fails and evicts the pack. A same-size overwrite is not detected by either
policy. Do not use `reuse` to audit a store. Use it only when you can promise
that the packs of the pinned commit stay unchanged and in place for the whole
life of the open file, for example an immutable S3 prefix with versioning or
retention (no lifecycle expiry, no manual deletion or compaction) for as long as
a reader may be open. The size check that `strict` runs is a defense against
accidental damage, not a guarantee of integrity. This option is experimental and
may change or be removed.

## Experimental: page cache budget and locality

Two more fields tune the verified page cache of one open file. Both belong to the file access property list
that carries them, and both are part of the file comparison, so opens that differ in either one never share a
reader (as with `validation`). Each key may appear at most once, in any position.

- `cache_bytes=N`: the budget for retained native page payload, in bytes. Plain decimal digits only (no sign,
  space, hex, leading zero or unit). It must be a multiple of 65536 and at most 134217728 (128 MiB). When the key is
  omitted the cache keeps exactly 16 native pages, whatever the page size (as before this option existed).
  `cache_bytes=0` disables the page cache. The reader keeps `N / page size` pages, so the
  retained payload never exceeds `N`. A budget below one page keeps nothing. Anything else, including a number
  that overflows 64 bits, is an open error.
- `locality=normal` (default), `locality=prefix`, `locality=adaptive` or `locality=probe`. `normal` keeps the direct-mapped eviction: a page replaces
  whatever shares its slot. `prefix` favors the lowest logical offsets: a full cache never admits a page above all
  cached pages, and a lower page evicts the highest cached one. A hot prefix such as the superblock and root
  metadata therefore survives a scan of the rest of the file. Pages are still filled only by the read that needs
  them: neither mode reads ahead or speculates. `adaptive` (opt in) keeps recently used pages and treats
  prefetched pages as disposable until they are used. It always admits a demanded page. A full cache evicts
  the unused prefetched page with the highest logical offset first. Once no unused prefetched page remains it
  evicts the least recently used page. A validated demand hit makes a page most recently used and counts a
  prefetched page as used, so it is no longer a first victim. `probe` uses the same eviction rules but can stop prefetch early.

```sh
h5dump --vfd-name=objstore --vfd-info="commit=$id;cache_bytes=4194304;locality=prefix" -H "$store"
```

Neither field changes any integrity check. A page is still range and CRC32C checked on fill, a hit is still
stat checked under `validation=strict`, and `validation=reuse` keeps the risks described above. An omitted
`cache_bytes` is not the same as an explicit one: omitted keeps 16 pages, while `cache_bytes=1048576` keeps
1 MiB, which is 16 pages only for 64 KiB pages. The two never share a reader. A page larger than an explicit
budget leaves nothing cached.

## Experimental: prefetch the logical prefix

Except with `locality=probe`, `prefetch_bytes=N` warms the first `N` logical bytes of the commit. The warm-up is deferred: it runs on
the first valid nonempty read, not in `H5FDopen`. The reader works in chunks of at most 8 MiB, clipped to the end of the
file. The default is `0`: nothing is prefetched.

Failure timing: `H5FDopen` (and so `H5Fopen`) reads and verifies only the commit and the nodes it needs. Option errors, a missing
or damaged commit, and an EOF above the address limit fail the open. It makes no pack request, so `H5FDopen` followed by
`H5FDclose` with no read costs no pack GET. A transfer or checksum error in the warm-up fails the first read instead.
`H5Fis_accessible` does read (the superblock signature), so it triggers the warm-up as well.
The value follows the `cache_bytes` syntax: plain decimal digits, a multiple of 65536, at most 134217728, at most once per string.

The value must not exceed the page payload the cache can keep: 16 native pages when `cache_bytes` is omitted, or
`cache_bytes` rounded down to whole pages when it is given. So `cache_bytes=0` allows only `prefetch_bytes=0`. A
larger value is an open error. `prefetch_bytes` is part of the file comparison, so opens that differ in it never
share a reader.

<a id="m810-bounded-metadata-get-and-complete-packs"></a>

### Bounded metadata GET and complete packs

The direct S3 reader fetches each commit or node with one GET and no preliminary HEAD,
even without prefetch. It enforces the object type and caller size limits and checks
that the body length matches `Content-Length`.

Complete pack prefetch requires cold native pages mapped consecutively from the start of
one pack's payload. Each remaining extent must fit. A page-aligned 8 MiB chunk of whole
pages qualifies. A shorter request qualifies only if it covers the entire nonempty snapshot
from byte zero through EOF and all pages fit in cache, including the padded last page.

- **Padded payload below 8 MiB:** S3 uses one ranged GET without HEAD. If `Content-Range`
  reports a larger pack, the reader falls back to verified ranges only if the pack header
  confirms that size.
- **Payload of 8 MiB, even after rounding up:** S3 uses HEAD first, then one ranged GET
  if the size matches. A HEAD size mismatch or an ineligible mapping uses verified ranges.

The reader checks the header, geometry, SHA-256 object ID and every page's CRC32C before
caching a complete pack. Transfer or verification errors fail the triggering first read (the warm-up is deferred) without a smaller
retry. Demand reads never trigger complete pack prefetch. Warm hits still use HEAD under `strict`.

For example, the UConn snapshot (80 × 64 KiB pages) takes **3 GETs and 0 HEADs**: one GET
for the commit, one for the node and one for the pack, with
`validation=reuse;prefetch_bytes=8388608;cache_bytes=8388608;locality=adaptive`.

`cache_bytes` limits retained payload, not temporary memory. The driver uses up to 8 MiB of scratch space
for the current chunk. A partial final page can require another buffer for the entire padded payload.
The pack buffer holds up to 8 MiB plus a 64-byte header and four bytes
per page (576 bytes of overhead for 128 pages). The reader sizes this buffer from the expected geometry,
not the reported object size. These limits exclude transport buffers and cache metadata.

The warm-up restores the end of allocation (EOA) whether it succeeds or not. A read error during the warm-up is not
ignored: after the EOA is restored, the triggering read fails and reports that error. The warm-up stays pending, so the next valid
read tries it again and whole-snapshot verification cannot be skipped by a retry. A read that is empty or outside the EOA does not
start it. The prefix is transferred even if the caller reads little of it, and with `locality=normal` later reads can still evict warmed pages.
Writers are unchanged.

```sh
h5dump --vfd-name=objstore --vfd-info="commit=$id;cache_bytes=8388608;locality=adaptive;prefetch_bytes=8388608" -H "$store"
```

<a id="m811-partial-pack-reads-and-bounded-prefix-probing"></a>

### Partial pack reads and bounded prefix probing

With the page cache enabled, a direct S3 reader can check a cold header without a
preliminary HEAD. The exact 206 response must report the requested interval and a
canonical total that matches the decoded pack geometry. Subsequent range GETs must
agree with that size. An invalid response fails the operation without a HEAD retry.
This applies under both validation policies. It does not remove strict warm checks.

With `validation=reuse`, the reader also fetches a pack's complete CRC32C table
instead of just the requested entries if it fits in 4 KiB. It keeps at most 128 such
tables per open (64 KiB of checksum bytes total, separate from `cache_bytes`), evicting
the least recently used table first. A parallel worker can hold one private table.
Every cold payload still needs a checked GET and every page must match its entry.
Unused entries are checked only when their pages are read. As with warm hits, this
assumes immutable packs: a later change to the stored checksum alone can go unseen.
`strict` and larger tables use fresh checksum ranges. A pack error discards that
pack's cached pages, header and table.

For scattered partial reads, try this opt-in configuration:

```sh
HDF5_OBJSTORE_STATS=1 h5dump --vfd-name=objstore \
  --vfd-info="commit=$id;region=us-east-2;validation=reuse;locality=probe;cache_bytes=8388608;prefetch_bytes=8388608;concurrency=2" \
  -H "$store"
```

`probe` treats `prefetch_bytes` as a ceiling, capped at 8 MiB. Zero still disables
prefetch. A snapshot within that ceiling is warmed in full as before. Otherwise the
reader warms at most the first 1 MiB on the first valid nonempty read (at least one native page for larger pages),
limited by the ceiling. The first valid nonempty read extending past that initial
range decides once: if the read ends within the ceiling, warm the remaining prefix
before serving it. Otherwise cancel growth, even if later reads return to the prefix.
There is no further speculation by default. The reader restores the end of
allocation after each stage. A transfer or checksum error in either stage fails the triggering
read, not the open. Bytes never fetched are not verified. A split prefix uses
page checksums, not the complete pack digest. Use `adaptive` when whole-prefix
verification on the first read matters. A single nearby read can still cause overfetch, and an early
jump can suppress useful prefetch. Compare `prefetch_used` and `prefetch_unused`.

In this mode a cold direct S3 slice starting at the first pack page can include the
header in the payload GET, even with prefetch disabled. By default only explicit prefetch can
coalesce up to 8 MiB per run; ordinary demand keeps its 1 MiB limit. The joined
response can require an extra temporary buffer of one run plus the header.

## Experimental: read ahead on nearby demands

Add `;readahead=hot` to `locality=probe` on direct S3. The default is
`readahead=off`. The field is part of file identity. It requires direct
S3 and `locality=probe`; any other store or locality is an open error. It does not
enable a cache, change the prefix probe or relax either validation policy.

The mapping always comes from the ordinary radix tree and the pack geometry. A
pack header this reader already verified only supplies the page count of a pack.
Without one, an unseen pack gets no prediction and costs no
extra node or header I/O; the read-ahead check never loads a node that the demand
itself would not need, apart from the next page's leaf lookup, which stays inside
the same leaf.

The reader can combine consecutive cold native page slots in a single demand up to
the larger of 1 MiB and the cache capacity capped at 8 MiB. It may append extra
pages to the final run if a demanded page one or two pages behind the start is still
cached at the corresponding offset in the same pack, and the pack is known to hold
those pages. An isolated access does not trigger speculation. The reader decides how
many pages to append, per pack, as follows. The window is synchronous, so the extra pages
arrive in the same GET as the demand. There is no background read.

* A pack starts at **4** pages. The first extra page of a round that a later demand uses
  doubles the window, up to a cap of **16** pages.
* A round where fewer than half of the added pages are used halves the window, down to
  one page. The round is judged when an unused page leaves the cache or when the next
  round is added, whichever comes first.
* A demand that jumps more than two pages behind or ahead of the pages seen so far in
  that pack resets its window to 4.
* A parallel batch of cold runs is demand only: it issues nothing speculative. Once validated, the caller records
  the runs in demand order, so a jump inside a batch resets the window as above.
* The reader keeps this state for at most 64 packs and drops the least recently used first.
  The state uses no clock and no random source.

Every extra page must be cold, fit with the demand in the available cache budget, and lie
entirely below both EOF and EOA. Its radix slot must prove physical adjacency in the same
pack and leaf. The window stops at the first page that fails any of these checks. No
extension crosses a hole, an extent, an external mapping or a pack boundary. Pages of one
round never evict each other. If the cache has no other victim, the page is not admitted
and counts as a rejection. Parallel waves do not speculate. The exact range (with the
Content-Range total check) and **all** page checksums must pass before admission; damage in
an added page fails the read.

Validated hits in the first cache window (at most 8 MiB) receive eviction
protection in groups of four cache slots: up to three slots per group. Older
protected hits return to normal replacement when that limit is reached. This
reduces repeated prefix GETs during scans but leaves less space for other data.
The added pages count as prefetch, not demand misses. A later demand still
validates a hit and counts first use. Compare `http_get`, `http_body_bytes` and
`prefetch_unused`: even a nearby read can fetch a page that is never used.

## Experimental: overlap S3 requests

`concurrency=1` (the default) reads the payload and its CRC32C entries in sequence.
With `concurrency=2` or higher, a direct S3 range read can issue both GETs at once, but only
after the reader has checked the pack header and geometry. The reader checks both
responses and verifies the page checksums before it returns or caches the data.
A failure in either range fails the read. This option does not change warm page
validation or local reads. Concurrency does not change complete pack prefetch.

```sh
HDF5_OBJSTORE_STATS=1 h5dump --vfd-name=objstore \
  --vfd-info="commit=$id;region=us-east-2;concurrency=2" -H "s3://bucket/prefix"
```

The driver partitions HTTP request slots statically. At `1` and `2` it reads one pack
at a time. At `3` it gives the first pack two slots and the second one slot, so the
second pack's GETs run in sequence. At `4` each pack gets two slots. Idle slots are
not reassigned. A single pack can use at most two slots.

Two packs can overlap only within one direct S3 read with the page cache enabled.
The reader pairs consecutive cold runs of plain native `page` slots from distinct
packs. A hit, repeated pack, extent, hole or external mapping ends the group.
An inherited thread-local HTTP hook disables overlap; the driver's own statistics do not.

Specify `concurrency` at most once, as one ASCII digit from `1` through `4`. Other values, including
`0`, `02` and values with spaces, fail the open. Opens with different concurrency
settings do not share a reader. Overlap changes when the requests run, not how they
are counted: both GETs and both response bodies contribute to the totals below.

## Opt-in reader statistics

Set `HDF5_OBJSTORE_STATS=1` before opening the file. Only the exact value `1` enables reporting.
The driver writes one JSON object on a single line to standard error when each reader closes.
The tool's standard output is unchanged.

```sh
HDF5_OBJSTORE_STATS=1 h5dump --vfd-name=objstore --vfd-info="commit=$id" -H "$store"
```

- `read_calls` counts successful VFD read calls and `read_bytes` sums their requested sizes. Neither
  includes the driver's initial prefetch.
- `page_hits` and `page_misses` count native pages served from the cache and filled on demand,
  respectively. A partial page counts as one page. The driver counts pages for each successfully
  processed cache run, even if a later run in the same read fails.
- `admissions` counts verified pages stored in the cache, including prefetch. `evictions` counts pages
  replaced or displaced by admissions. `rejections` counts verified pages not retained because of the
  cache policy, including pages skipped at the start of an oversized run. `invalidations` counts pages
  removed after a pack read or validation failure.
- `prefetch_pages` counts native pages fetched during prefetch. `prefetch_admitted` counts those admitted
  to the cache. `prefetch_used` counts each admission once, on its first demand hit. `prefetch_unused`
  is a gauge: `prefetch_admitted` minus `prefetch_used`. It can decrease and includes pages dropped
  before use, not just pages still in the cache.
- `warm_check_reused` counts warm pack checks attempted with a cached header. `warm_check_fresh` counts
  attempts that request the pack size from the store. Both include failed attempts, not cold fills.
- `coalesced_runs` counts processed runs of two or more pages. `coalesced_pages` counts all pages in
  those runs. Both include warm and cold runs, including prefetch.
- `http_head` and `http_get` count S3 HEAD and GET attempts during open and reads, including prefetch.
  `http_body_bytes` counts response body bytes, excluding headers. `http_peak` is the largest number
  of requests outstanding at once for this reader, from admission until completion is recorded.
  It can be below the configured limit. All four HTTP fields are `null` for local stores.

## Try a page buffer for PAGE files

Stock HDF5 2.4 `h5dump -d` normally traverses the object tree even for a small
selection. If many small metadata reads dominate, try buffering one HDF5 file
page. First run `h5stat -S` on the **original** file. Use this option only for
`H5F_FSPACE_STRATEGY_PAGE`. The buffer size is in bytes: this ATL03 example
assumes `File space page size: 8388608 bytes` (8 MiB), not the native store
page size. Use the build and plugin path above and set `original` to your file.

```sh
original=PAGE8MiB_ATL03.h5
h5stat -S "$original"
store="$(mktemp -d)/atl03"
id=$("$b/h5objstore" import "$original" "$store") &&
h5dump --vfd-name=objstore --vfd-info="commit=$id" --page-buffer-size=8388608 \
  -d /gt1l/heights/h_ph -s 0 -c 100 --format=%.9g "$store"
```

Repeat without `--page-buffer-size` for comparison. The plug-in does not enable
this HDF5 buffer by default. Hits never reach the VFD, but filling whole file
pages can transfer more data. Compare [ATL03 loopback results](verified-page-cache.md#atl03-loopback).

## Reader limits and diagnostics

Use a self-contained image, such as a commit made by `h5objstore import`. The
local reader uses only immutable `commits`, `nodes`, and `packs`; it does not
create directories or a lock file. The plug-in cannot update or create files
and does not support SWMR. Import does not collect HDF5 external files, and the
plug-in does not bundle or resolve them as part of the snapshot. Reads are on
demand, so a header listing does not verify every data page. Use
`--enable-error-stack=2` for diagnostics, including failures during file open.

In C, set the driver and commit string with `H5Pset_driver_by_name` on a file
access property list. You can copy that list with `H5Pcopy`. Keep it for future
opens: `H5Fget_access_plist` does not return the commit string.

Run the offline checks with `ctest --test-dir "$b" -R '^readonly_vfd_'`; the
stock-tool tests are registered only if the matching tools are available. The
S3 tests use loopback only. On Linux with S3 support and the OpenSSL command
available, `readonly_vfd_endpoint` uses a separate test plug-in, a temporary
certificate and dummy keys. It checks the TLS name and trust chain, recomputes
signatures from the received requests and checks that redirects and errors do
not cause a second request. Use only `plugins` for normal reads, never
`endpoint-test-plugins`. These checks do not establish provider compatibility.
