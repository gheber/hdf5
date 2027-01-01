# Transactional HDF5 virtual file driver: technical reference

> The original, longer design text is archived in [archived transactional VFD design](history/native-vfd.md).
> It is not maintained. This page is the current reference. The authority for signatures is the
> [installed header](../include/objstore_vfd.h). The authority for behavior is `src/native/`
> (`transaction.cpp`, `vfd.cpp`, `native.hpp`).
>
> **Naming.** This driver was formerly called the "native" VFD. The name was dropped because "native"
> already means the default native VOL connector and, to some, the sec2 (POSIX) driver. Source
> directories, files, CTest names (`native_*`), environment variables (`OBJSTORE_NATIVE_*`) and
> archived texts keep the old word. The native VOL connector, which `os_open` requires, is unchanged.

For the end-to-end workflow, see [Transactions](transactions.md). This reference specifies the
C interface, ownership, driver callbacks and test contracts. **Close never publishes.**

## 1. Scope and boundaries

- One local store per lineage per process. Never use a store across `fork`. Serialize calls
  across live transactions. Finish every transaction before `H5close`.
- The driver opens existing, self-contained, nonzero-length files only. A file is bound by an
  immutable external key, exact size and independent SHA-256 (see [store format](store-format.md) and
  [storage engine](storage-engine.md)). `create_genesis` publishes at once, so it cannot back `H5Fcreate`.
  Create, exclusive and truncating opens are rejected.
- Out of scope: private HDF5 APIs, library patches, a stable ABI, MPI, SWMR, async or reentrant
  use, cross-file features, file images, merging, signing and garbage collection. No format
  changes. No backend qualification.
- Durable intent and recovery are specified in [publication and recovery](publication-recovery.md).
  The transactional layer has no restart or retirement interface.
- Read-only access with stock tools is in [read-only plug-in](readonly-vfd.md).

## 2. C interface

The functions belong to the adapter `objstore_vfd`, not to HDF5. The implementation is C++23 on
the shared HDF5 C library and public `H5FDdevelop.h`. It links the [storage engine](../include/objstore/engine.hpp)
privately.

### 2.1 Types

| Type | Values |
| --- | --- |
| `os_mode_t` | `OS_COMMIT`, `OS_BRANCH`, `OS_UPDATE`, `OS_FORK` |
| `os_result_t` | `OS_OK`, `OS_INVALID`, `OS_BUSY`, `OS_ERROR`, `OS_REFUSED`, `OS_LOST`, `OS_UNKNOWN` |
| `os_state_t` | `READY OPENING ACTIVE CLOSING CLOSED ELIGIBLE FAILED RELEASED ABORTED PUBLISHED DEFEATED UNRESOLVED DETACHED` |
| `os_proof_t` | `OS_PROOF_UNKNOWN`, `OS_PROOF_OK`, `OS_PROOF_LOST`; only OK and LOST resolve |
| `os_map_policy_t` | `OS_MAP_FIXED` (default of `os_begin`), `OS_MAP_HYBRID`, `OS_MAP_SCOPED`, `OS_MAP_SCOPED_ADAPTIVE` |
| `os_recovery_t` | `outcome`, `retryable` (a read, not permission to resend), `backend_violation` (stop), `attempted` (the retry sender was entered) |
| `os_info_t` | state, serial, borrows, attachments, eoa, eof, first_failure, owns_file, veto, pin, attempted, callback, code, reason, operation |

Result meanings: OK success; INVALID bad input or state; BUSY outstanding ownership; ERROR
operational failure; REFUSED a gate or capability refusal; LOST definite first loss of the ref
race; UNKNOWN delivery or evidence is uncertain. `H5Pset_fapl_objstore` returns negative on failure.

### 2.2 Functions

| Function | Purpose |
| --- | --- |
| `os_store_open(lineage, external, &s)` | Open existing, disjoint local lineage and external roots. Never creates them. |
| `os_store_open_s3(cfg, lineage, external, &s)` | Read-only S3 view of exact commits (section 2.4). |
| `os_store_open_s3_slots(cfg, &s)` | Qualification only (section 2.4). |
| `os_store_bind_journal(s, dir, namespace, lineage_id)` | Required before `OS_UPDATE` or `OS_FORK`. |
| `os_store_free(&s)` | BUSY while any transaction exists. Nulls the handle. |
| `os_begin`, `os_begin_with_map`, `os_begin_read_cached` | Pin and create a transaction. |
| `H5Pset_fapl_objstore(fapl, t)`, `os_open`, `os_close` | Checked open and close of the one file. |
| `os_decide(t, app_ok)` | Approve (1) or veto (0). |
| `os_publish`, `os_detach`, `os_reconcile`, `os_retry_exact` | Publication and recovery. |
| `os_release`, `os_abort`, `os_info`, `os_free` | Cleanup and diagnostics. |

Input rules: retained C strings are copied; output pointers are required; creation failure gives
a null handle or `H5I_INVALID_HID`. `mode` is an `int` and is checked before conversion;
negative values or values above `OS_FORK` return `OS_INVALID` with a null transaction.
`verify` must be 0 or 1. `policy` must be a valid `os_map_policy_t`.

Use `os_begin_with_map` to select the writer policy. Version 3 requires `OS_MAP_SCOPED`
or `OS_MAP_SCOPED_ADAPTIVE` for updates. Version 4 requires `OS_MAP_SCOPED_ADAPTIVE`.
See [writer map compatibility](performance.md#choose-the-writer-map-before-creating-history)
and the [format compatibility rules](store-format.md#compatibility).

### 2.3 Begin modes

| Mode | Selector; engine operation | File access | `new_branch` / `name` |
| --- | --- | --- | --- |
| `OS_COMMIT` | 64 lowercase hex digits; `open_commit` | `H5F_ACC_RDONLY` | NULL / required |
| `OS_BRANCH` | branch name; `open_branch_read` | `H5F_ACC_RDONLY` | NULL / required |
| `OS_UPDATE` | branch name; `open_branch_write` | `H5F_ACC_RDWR` | NULL / required |
| `OS_FORK` | exact commit id, checked with `read_commit` | none; no session, no FAPL | required valid branch / NULL |

`name` is one nonempty logical name bound at begin, never a path lookup. `verify=1` turns on storage-engine
base checks. Begin pins once. Writers save the head and the opaque token from that same read and
never refresh them. `OS_UPDATE` and `OS_FORK` need a bound, unfenced journal and a backend with
writable refs and non-reusable tokens; otherwise they return `OS_REFUSED`. A cached read
(`os_begin_read_cached`) accepts only `OS_COMMIT` and `OS_BRANCH`: capacity 0 is the uncached
path; otherwise logical page `p` uses slot `p % max_pages`, collisions replace, and a hit
rechecks pack size only (packs must stay immutable).

### 2.4 S3-backed stores

- `os_store_open_s3`: bucket and region must be nonempty and `loopback_port <= 65535`; else
  `OS_INVALID`. Without `OBJSTORE_WITH_S3` it returns `OS_REFUSED` after those checks.
  `lineage` and `external` both NULL select an all-S3 store. Both set select a routed store: lineage
  objects of an already imported commit come from those existing local directories (never
  created), and only external files come from the bucket. There is no copy and no fallback.
  `immutable_keys` need no S3 version pin. A nonzero port selects anonymous HTTP on 127.0.0.1.
- Such a store is read-only: it accepts only `OS_COMMIT` transactions. Other modes and
  `os_store_bind_journal` return `OS_REFUSED`. The store owns the S3 client. Free it after every
  transaction.
- `os_store_open_s3_slots`: qualification only, loopback port 1..65535, binds the private journal
  itself, needs `experiments/publish/<nanoseconds>` with a timestamp within the last five minutes.
  Without `OBJSTORE_LIVE_S3_SLOTS` it returns `OS_REFUSED`.

### 2.5 Typical update sequence

```c
os_txn_t *t = NULL;
hid_t f;
CHECK(os_begin(s, OS_UPDATE, "left", NULL, "data.h5", 0, &t) == OS_OK);
CHECK(H5Pset_fapl_objstore(p,t) >= 0 && os_open(t,p,&f) == OS_OK);
CHECK(H5Pclose(p) >= 0);
CHECK(edit_and_close_children(f));
CHECK(os_close(t) == OS_OK && application_accepts());
CHECK(os_decide(t,1) == OS_OK);
os_result_t r = os_publish(t);
```

Check every result. For [cleanup before publication](transactions.md#close-and-decide) and
[handling the result `r`](transactions.md#handle-conflicts-and-uncertainty), distinguish a
failed edit from unresolved delivery.

## 3. Lifetimes and ownership

| Resource | Rule |
| --- | --- |
| Store | Counts users; `os_store_free` is BUSY until all transactions are freed. |
| Transaction | Caller owns it until `os_free`. It holds the store, configuration, pin and one session (none for forks). Serials are process-unique and nonzero; counter exhaustion is `OS_ERROR`. |
| FAPL | One borrow per info copy. `H5Pset_driver` calls `fapl_copy`; `fapl_get` also acquires; `fapl_free` drops one. Balance internal copies, `H5Pcopy`, `H5Fget_access_plist` and replacements. |
| Attachment | Each returned `H5FD_t` counts alone. Only its close drops it, after saving sizes and status. |
| Primary file id | The helper owns the `H5Fopen` reference. The caller borrows `file`, must not close it, and owns all children, extra ids and extra references. |

Distinct transactions never share file state, even for the same name and commit. Hold no lock
over HDF5 calls. Each driver class clears its cached id in `terminate`.

### 3.1 State transitions

| From | Event | To |
| --- | --- | --- |
| begin | successful pin | READY |
| READY (file modes) | checked open | OPENING, then ACTIVE; otherwise FAILED |
| ACTIVE | checked close | CLOSING, then CLOSED; otherwise FAILED |
| CLOSED (update), READY (fork) | `os_decide(t,1)` | ELIGIBLE if every gate holds |
| READY, ACTIVE, CLOSED, FAILED or ELIGIBLE (not OPENING, CLOSING or RELEASED) | `os_decide(t,0)` | FAILED, returns OK; the veto is irrevocable, even after approval. Other states return INVALID. |
| ELIGIBLE | `os_publish` | PUBLISHED, DEFEATED, FAILED or UNRESOLVED |
| UNRESOLVED | `os_reconcile` or `os_retry_exact` | PUBLISHED on OK, DEFEATED on proven loss, else UNRESOLVED |
| UNRESOLVED | `os_detach` (no borrows or attachments) | DETACHED, after verifying the installed intent |
| READY, ACTIVE, CLOSED, FAILED or ELIGIBLE | `os_release` | FAILED while cleanup is pending, RELEASED when done |
| the same states, or RELEASED, with no attachment or primary id | `os_abort` | ABORTED |

Readers never publish; they abort after close. Any application or HDF5 error vetoes, even before
callback dispatch. Unlisted transitions are rejected without I/O. `os_free` succeeds only in
ABORTED, PUBLISHED, DEFEATED or DETACHED with no borrow, attachment or primary id; otherwise BUSY. It has no
separate test for a running recovery call. RELEASED is not freeable: abort first.
Freed handles become null and a repeated null free succeeds.

## 4. Admission, close and release

`os_open` admits one real open.

- The FAPL must be caller-owned: reject `H5P_DEFAULT` and `H5P_FILE_ACCESS_DEFAULT` before
  `H5Pset_driver`. The helper sets `H5F_CLOSE_SEMI` explicitly and closes failed FAPLs.
- Checks: state READY, native VOL, `H5Pget_driver` before `H5Pget_driver_info`, matching
  transaction and serial, `H5Pget_fclose_degree`, and `H5Pget_alignment` (`H5FD_open` reads both
  after the driver open).
- Reject a pinned logical EOF of zero in every mode, before arming admission, because RDWR with
  zero EOA can write a new superblock. This returns REFUSED.
- Once `os_open` passes the READY check it sets OPENING. A NULL `file` pointer, a bad FAPL, a zero
  EOF, a failed `H5Fopen` and a failed intent check each end in FAILED with the veto latched, so
  none can be retried. Only a wrong state, a NULL transaction or a fork returns INVALID with no
  change. A NULL `file` returns INVALID but the transaction is still FAILED.
- Admission is armed only around the synchronous `H5Fopen(name, flags, fapl)` and disarmed on
  every exit. The callback needs the admission, matching info, name, exact flags, SEMI, valid
  limits and zero attachments. Nested, second and direct opens, SWMR, CREAT, EXCL, TRUNC and
  unknown bits are rejected.
- `H5Fcreate` (including the tentative RDWR retry) has no admission and is rejected with no
  change to session, pin or eligibility.
- The id is exposed only after one matching instance and `H5Fget_intent` equal to the flags. A
  failed checked open cannot be retried.

`os_close` requirements before `H5Fclose`: the primary exists, one matching attachment,
`H5Iget_ref==1`, `H5Fget_obj_count(f,H5F_OBJ_FILE)==1` and `H5F_OBJ_ALL` count 1 (no
`H5F_OBJ_LOCAL`, so `H5Freopen` is caught). Id counts do not see `H5Iinc_ref` or `H5Iget_file_id`
references. A failed query fails permanently (FAILED, ERROR) and keeps the primary for
cleanup. An extra reference or file id fails permanently with BUSY (FAILED) and issues no `H5Fclose`.
With only open children it fails permanently, issues one SEMI `H5Fclose` to see the actual refusal,
and returns BUSY. `os_release` then returns BUSY while the blockers remain; `os_close` is never
repeated. Immediately before closing, `H5Fget_intent` must equal `H5F_ACC_RDWR` for
UPDATE or `H5F_ACC_RDONLY` for readers; `H5Fstart_swmr_write` can add a bit after admission. A
mismatch or query failure latches a veto and enters FAILED.

After the first `H5Fclose`: save its result. On success forget the id and never query or close it
again, and require a matching driver close and zero attachments. A negative result fails
permanently; only then use `H5Iis_valid`.

`os_release` makes at most one cleanup close per call. While attached it checks blockers first and
returns BUSY; it never forces a detach. After detach it retries only `H5Fclose`. Once id and
attachment are gone it discards the session and stages and keeps diagnostics. Repeat release
succeeds. Two reference cases need at most three release calls:
[open group](../tests/test_semi_close_release.cpp) and
[failing flush or truncate on close](../tests/test_sticky_errors.cpp).

`os_abort` is BUSY while an attachment or primary exists; otherwise it discards once (engine abort if
usable). Repeat abort or release afterwards succeeds.

## 5. Publication gates and errors

- A veto bars both approval and publication, forks included. No recorded exception or sticky
  error may exist in either layer.
- Update gates (checked at approval and at publish): completed real open, clean first close with
  matching intent, zero attachments, no retained primary id, and `EOA == EOF`. A size mismatch
  returns REFUSED, enters FAILED and does no upload or ref attempt. Forks need approval but no file.
- Only `os_publish` and explicit `os_retry_exact` write refs after setup. Callbacks and cleanup
  never publish. The driver close callback neither flushes nor truncates.
- Update publishes through `session_t::publish` once. Fork calls `fork_branch` once with
  `If-None-Match: *` and a fresh incarnation. Premature publish returns REFUSED unchanged. An engine
  refusal returns REFUSED and FAILED. Success is OK. A definite first loss is LOST. There is no
  automatic retry, rebase or rollback.
- The first failed write, flush or truncate callback is latched before it returns, in fixed
  storage independent of tracing. Later errors never replace it. Plain read errors are not sticky.
  Callbacks return negative, NULL or `HADDR_UNDEF` and make a best-effort `H5Epush2`.
- Exception: during the adapter's own `H5Fclose` only, a failed validated write is acknowledged to
  HDF5 after the error is latched, so Debug `H5close` can finish. `os_close` still fails and
  neither approval nor publication can succeed.
- All exceptions are caught at C entries and callbacks. A damaged session is destroyed without
  further engine calls by release and abort. Exceptions: `os_detach` does not test the damaged flag
  and still calls the engine detach (an exception there returns BUSY), and `os_reconcile` and
  `os_retry_exact` return BUSY for a damaged transaction.
- `os_info` works in any live state and keeps pin, last sizes, first sticky callback and sequence,
  and the error code and reason. `attempted` is the engine head that was tried; it is not proof of
  publication. `operation` is not proof of a send.

### 5.1 Unknown delivery and recovery

If a ref write is possible (including an exception escaping publish) or the engine reports unknown,
`os_publish` returns `OS_UNKNOWN` and the state is UNRESOLVED. The transaction and store stay
alive. Release, abort, free and publish return BUSY. A reason of `journal_uncertain` means nothing
was sent but an intent may survive; do not discard it, and it cannot be detached or recovered live.

- [`os_detach`](publication-recovery.md#e3-detach-unknown-delivery) (all borrows closed) allows
  `os_free`. It checks BUSY (recovery running, attachment, primary id or borrow) before REFUSED
  (state not UNRESOLVED), so a non-UNRESOLVED transaction with a borrow returns BUSY.
  A missing fork digest or failed engine detach is also BUSY. It does not resolve publication or retire the intent.
- [Live recovery](publication-recovery.md#e4-live-recovery): `os_reconcile(t, walk_limit, out)`
  needs a nonzero `walk_limit` that fits `size_t` and never writes. `os_retry_exact` is the
  caller's explicit authority for one identical submission, only when a fresh read shows the
  original condition. A 412 on retry is UNKNOWN, never LOST; call reconcile. Both need non-null
  arguments (INVALID otherwise), return REFUSED outside UNRESOLVED, BUSY during another
  operation or without an installed checksum, and UNKNOWN when evidence cannot be checked. Only OK
  and LOST change state. Neither removes the record or replaces `os_info`. FAPL borrows may remain
  but block detach and free.

## 6. Driver contract

- Registered with `H5FDregister`, `H5FD_CLASS_VERSION`, a distinct experimental name and value,
  SEMI default, `H5FD_t` first in a standard-layout instance and `H5FD_FLMAP_SINGLE`. HDF5
  allocates and frees instances. Deletion is rejected.
- `query` returns zero feature bits, including for a class query.
- `lock` and `unlock` are both NULL, not no-op callbacks. HDF5 then treats them as successful with
  no dispatch (`src/H5FD.c`), and there is no writer exclusion. The presence of `lock` would set
  the superblock write status and add tagged flushes, so NULL keeps that block out. Rely on
  private views and conditional publication.
- NULL locks do not remove close traffic. Last RDWR close truncates and flushes; later HDF5 steps
  may dirty the superblock through `H5F_eoa_dirty` and write it after the closing flush. Engine
  publish stages any remaining dirty pages. Never assume a flush follows the last write.
- Addressing: absolute offsets. Maximum endpoint is `min(HADDR_MAX, INT64_MAX)`; require
  `0 < maxaddr <= class maximum` and pinned EOF within it. Reject undefined addresses, lossy
  conversions, null buffers for nonempty I/O and overflow. Check `a <= EOA <= maxaddr` and
  `n <= EOA-a`. Zero length at EOA succeeds without growth.
- One address space for all `H5FD_mem_t`. `get_eoa` starts at zero; `set_eoa` only sets the limit
  (also on read-only probes); `get_eof` is the logical length.
- Reads and writes go to the storage engine. Below EOF the order is: dirty or staged bytes, shrink mask, committed
  map, base below `base_limit`, zeros. `[EOF,EOA)` reads as zeros. A required object error never
  falls through, and a failed read keeps the caller's buffer. Writes may extend EOF. Flush only
  stages. Truncate reconciles EOF to EOA. Repeated callbacks run in order regardless of `closing`.
  Readers reject writes. Reader flush and truncate call no engine operation, but they still run
  the shared callback wrapper first: sequence overflow, the damaged flag and (in test-hook
  builds) injected faults can fail them, and such a failure is sticky.

## 7. Evidence model (test-hook builds)

Tests record ordered events per transaction (serial, instance, sequence, operation, flags, type,
address, length, closing flag, EOA and EOF before and after, result) and decorate the backend to
record requests, ranges, ids, conditions, receipts and outcomes. Counters start before `os_begin`
and stop after `os_publish` returns. Trace loss fails evidence and never changes state. Test-hook builds also have an exception: an
UPDATE transaction with zero EOF and the `creating` flag admits an open with
`H5F_ACC_RDWR | H5F_ACC_CREAT | H5F_ACC_TRUNC`; `os_open` rejects zero EOF first, so only the test callback
harness uses it. Production builds have no such path.

- **Byte oracle**: replay successful callbacks on an independent `sec2` copy of the parent
  (`H5FDopen` with `H5Pset_fapl_sec2`) and compare every byte with `export_commit` of the published
  id.
- **Page oracle**: for page size `S` and final EOF `F`, the touched set `T` has the pages of every
  successful nonempty write, the page of each unaligned truncate end, restricted to pages below
  `F`. Strict runs (no application `H5Fflush`) require zero submitted slices outside `T`, at most
  one per index in `T`, total page payload at most `|T| * S`, one commit and one ref advance.
  Each fork makes one ref creation and no immutable PUT.
- **General replay** (separate from `T`) models the boundary copies the engine makes
  ([`prepare_boundary`](../src/engine/session.cpp)); these explain engine fixups and never extend
  the N1 allowance. Runs with intermediate `H5Fflush` report superseded bytes separately.

## 8. Acceptance cases

| ID | Subject | Core requirement |
| --- | --- | --- |
| N1 | Restart and isolation | Fork `left` and `right`; update the same element in each; root and a fresh process still read the original value while writers live; traffic obeys the page oracle bound; stale and duplicate writers lose once. |
| N2 | Reuse in both directions | Freed-space reuse proven by typed overlapping writes ([recipes](../tests/test_reuse.cpp)); a DICHOTOMY control shows no overlap; a published parent mapping stays intact after a child publishes. |
| N3 | Staging and regrowth | `H5Fflush` stages without ref writes; uncached read returns the latest value from a store range fetch; exit without publish leaves the old commit; synthetic shrink and regrowth zero the discarded bytes in session and after restart. |
| N4 | Corruption | Missing, short or corrupt commit, node, pack or base fails begin, open or read and export without fallback. A same-size base flip is detected only with verification on. |
| N5 | Addressing | Probes, limits, zero length, overflow, and a file shortened after binding must fail open. |
| N6 | Admission and intent | Zero-length commits fail checked open; a SWMR start vetoes at close; FAPL balance, wrong name or mode, direct opens, both create variants, extra references and the late veto are all negative cases. |
| N7 | Faults | One-shot write, flush and truncate faults, size mismatch in both directions, upload and receipt faults, thrown exceptions and ref ambiguity. Each prepublication gate: zero ref attempts, head and token unchanged. UNKNOWN: no second attempt, no destructive cleanup. |

Use a test-only callback harness for byte sequences HDF5 filters out. Isolate hazardous cases in
subprocesses and check status, counts and traces. Evidence order: build adapter and C consumer;
registration, ownership, readers and N4 to N6 negatives; writer I/O, gates, N3, N7; N1 and N2 with
clean external Debug builds (`OBJSTORE_WITH_HDF5` OFF and ON), fault runs with hooks, smoke runs
without, Valgrind and descriptor checks. Record revisions, platform, flags, backend, digests,
seeds, caches, commands and logs; mark each ID passed, failed or untested.

### Instrumented restart tests

`test_native_restart` (N1 and N3, HDF5 and hooks ON) gives all child roles together
15 seconds by default. For direct instrumented runs only, set
`OBJSTORE_NATIVE_RESTART_INSTRUMENTED=1` on the command to allow 120 seconds instead.
The N1 writer inherits the same limit for its resume message. The coordinator never
resets its deadline between roles. Leave the variable unset for normal CTest runs;
other values fail the test. The coordinator polls Linux process descriptors (`pidfd_open`).

From the build directory, run each case serially with separate process logs:

```sh
logs=$(mktemp -d "$PWD/restart-vg.XXXXXXXX") || exit 1
for case_name in n1_strict n1_flush n3_staged n3_exit n3_shrink_mapped n3_shrink_base \
                 n3_slack_truncate n3_slack_write; do
    dir="$logs/native_$case_name"
    mkdir "$dir" || exit 1
    OBJSTORE_NATIVE_RESTART_INSTRUMENTED=1 valgrind --trace-children=yes --track-fds=yes \
        --leak-check=full --errors-for-leak-kinds=definite,indirect --error-exitcode=77 \
        --default-suppressions=no --log-file="$dir/vg.%p.log" \
        ./test_native_restart "$case_name" || exit $?
done
```
