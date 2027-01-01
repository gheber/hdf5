# Pack HEAD trace (diagnostic)

Opt-in, offline instrumentation that attributes every HEAD to a session, read call, run, pack,
expected size and reason. It never changes validation, ordering or errors. Without the macro
`OBJSTORE_HEAD_TRACE` all hooks compile to nothing (`session_impl_t` always carries three ids).

Enable: add `-DCMAKE_CXX_FLAGS=-DOBJSTORE_HEAD_TRACE` to the normal Release configure.
Output: one `write(2)` per record on stderr, `OBJSTORE_HEAD_TRACE {json}`. Filter with
`grep '^OBJSTORE_HEAD_TRACE '`. Every record has `v`(=1), `ev`, `seq`, `t_ns` (monotonic), `boot`
(wall ns at first record), `pid`, `tid`. `sid`, `call`, `run` are process-wide counters; 0 = none.

| `ev` | Fields | Meaning |
| --- | --- | --- |
| `session` | `sid`, `pin`, `scoped` | A session was constructed. |
| `scope_b` / `scope_e` | `cls`, `name`, `scope`, `sid`, `call`, `run`, `obj`, `expected`, `len` (`addr` only on `cls=call`) | Brackets an operation on one thread. `cls=call` (`name` is `read`, `write`, `truncate`, `flush` or `publish`): public session operation, new `call`; publication ledger HEADs run inside `flush` or `publish`. `cls=stat`: size check; `name` is the reason: `warm_strict` or `cold_stat` (engine, with ids), `ledger_before` or `ledger_after` (publication ledger HEAD of a pack before / after its verifying GET; no ids), `sizing` (S3 store HEAD that sizes a pack GET; no ids), `prefetch_stat`, `reuse_stat`, `post_header_stat` (store_io pack stats; no ids; `post_header_stat` is the `!reuse` path) or `node_revalidate` (cached node stat; `obj` omitted); `obj` is the pack, `expected` the size from the index. `cls=run`: work for a run (`name` is `run` or `wave_fetch`). |
| `run` | `sid`, `call`, `run`, `obj`, `kind`, `pages` | A run starts; `kind` is `warm` or `cold`. |
| `expect` | `src`, `obj`, `expected`, `observed` | Index size versus the size a stat observed. |
| `head` | `via`, `key`, `ok`, `len_ok`, `size` | One logical HEAD in the S3 store. |
| `get` | `via`, `key`, `total`, `offset`, `len` | A fully successful GET that proved the object total (`fetch_range`, `fetch_full`, `pack_prefix`). |

A scoped writer reports pack ranges in `read` and paired partial `write` edges as `cold`
runs. Each run stays within one call, one pack and one checksum source (staged trailer or
inherited claims). `pages` counts the physical span, at most 16 pages (64 KiB), including
partial edges. Only scoped S3 slot writers opt in to bridging one interior gap of 4096
bytes. Local writers split at gaps. Checking the pack size on GET does not enable bridging.
The gap must be a dirty page on read or a fully replaced page on write. The writer
discards its old bytes without a checksum lookup and never caches them. All other pages
are checked in full before use. Holes and masked
pages break runs. Pinned readers keep their own limits.

Replay: sort by (`pid`,`boot`,`seq`). A `head`/`get` belongs to the innermost open `scope_b` with the
same `pid`,`boot`,`tid`; its `sid/call/run` are on that scope. A HEAD is a candidate redundant check
when an earlier `get` for the same `key` with a `total` equal to the scope `expected` exists in the
same `sid` and the stat reason is `warm_strict`. Count HEADs per (`sid`,`call`,`run`) to find runs
with several checks.

Limitations: a `head` outside any engine scope (publication journal, commit/node reads, raw store
use) has no ids and is joined by `tid` only. `wave_fetch` helper threads run under their own `run`
scope, not the caller's thread. Counters are per process. Lines can interleave only between records,
never inside one for sizes below PIPE_BUF; stderr loss or redirection loses records.
Failed GETs are not recorded.

## Privacy

Records never contain the session address or a raw object key. `obj` and `key` appear only for packs and
only as the suffix `packs/<64 lowercase hex>` (a bare 64-hex pack id is normalised to the same form).
For any other key (nodes, commits, refs, external data, bucket or prefix text) the field is omitted.
`pin` (a hex id) is still emitted. Redaction is tested by `test_head_trace_redaction`.

## Joining several boots

One stderr stream can hold several processes or restarts. `seq` is unique only within one boot
(`pid`,`boot`), so never sort by `seq` across boots. Join serially by stderr order: read lines in file
order, key all state by (`pid`,`boot`,`tid`), and use `seq` only to check order inside one boot.
Records from different boots interleave at line granularity only.

## Concurrency limits

Scope state is per thread (`pid`,`boot`,`tid`). A helper thread has no inherited ids except `ptid` on its
first scope; heads issued on other threads (sibling node HEADs, wave fetches) join by `ptid`/`run` only
when a scope exists. Records of concurrent threads interleave in `seq` order, which is the order of
counter increments, not of the `write(2)` calls, so adjacent `seq` values can appear out of order in the
stream. Replay must not assume that a `head` follows its `scope_b` immediately.
