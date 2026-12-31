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
| `session` | `sid`, `addr`, `pin`, `scoped` | A session was constructed. |
| `scope_b` / `scope_e` | `cls`, `name`, `scope`, `sid`, `call`, `run`, `obj`, `expected`, `addr`, `len` | Brackets an operation on one thread. `cls=call` (`name=read`): public read, new `call`. `cls=stat`: size check; `name` is the reason `warm_strict` or `cold_stat`; `obj` is the pack, `expected` the size from the index. `cls=run`: work for a run (`name` is `run` or `wave_fetch`). |
| `run` | `sid`, `call`, `run`, `obj`, `kind`, `pages` | A run starts; `kind` is `warm` or `cold`. |
| `expect` | `src`, `obj`, `expected`, `observed` | Index size versus the size a stat observed. |
| `head` | `via`, `key`, `ok`, `len_ok`, `size` | One logical HEAD in the S3 store. |
| `get` | `via`, `key`, `total`, `offset`, `len` | A fully successful GET that proved the object total (`fetch_range`, `fetch_full`, `pack_prefix`). |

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
