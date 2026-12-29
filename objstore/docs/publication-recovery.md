# Publication and recovery

Current technical reference for publication, the caller-owned journal, outcomes, recovery and
limits. The original design review is archived in
[archived publication and recovery design](history/publication-recovery.md). It is not maintained.

Only the conditional write of one branch reference publishes. A pack, a commit, a clean close or a
durable intent is not evidence that the branch changed. The design uses a local journal and a
deterministic object store emulator. It changes no HDF5 core, object format, remote ref permission
or garbage collection.

Sources: [engine publication](../src/engine/publication.cpp),
[typed store interface](../include/objstore/store_io.hpp),
[journal](../include/objstore/publication_journal.hpp),
[recovery API](../include/objstore/publication_recovery.hpp),
[engine API](../include/objstore/engine.hpp), [transactional C header](../include/objstore_vfd.h) and
[transactional adapter](transactional-vfd.md).

## Store requirements

* Head reads are strongly consistent: body and token are read together.
* Conditional create and replace are atomic. Old tokens expire permanently.
* Branches never rewind, disappear or reuse names. A store with unknown or reusable token
  semantics is rejected for writes, including retry. Immutable pins stay readable.
* Fresh generations cannot compensate for a store that accepts stale tokens.

## Prepare and freeze

One owner serializes operations per transaction. For advance, `(H0,E0)` is pinned once at open and
the opaque token E0 is never refreshed. A head H holds commit C, generation g and incarnation i.

1. Eligibility for HDF5 writes: a successful checked final close under `H5F_CLOSE_SEMI`, no other
   file identifiers or children, zero attachments, no sticky error, final logical EOF equal to EOA,
   and explicit application approval. Flush and close never publish. A fork needs approval but no
   file.
2. Staging keeps a ledger from the first flush. For each pack, node and commit the receipt key,
   SHA-256 digest, byte count and exact version (where available) are compared with the intended
   values. Existing objects are verified before reuse. Missing evidence vetoes intent, and a later
   good flush cannot clear a failure.
3. Advance writes a fresh commit (parent C0, unique operation id `op`, branch `b`), keeps i, mints
   g and uses `If-Match: E0`. Creation mints i and g and uses `If-None-Match: *`. Genesis uses its
   new root. A fork validates a retained commit (including an Onion import), uploads no commit and
   uses a fresh journal op, not the source commit's op.
4. H1 is serialized once with the existing codec. The exact request is frozen. No layer retries
   automatically. The transaction is marked unresolved before the sender is entered.

Genesis, fork and update all go through this gate. Import alone is immutable-only. Writers have no
unjournaled fallback.

## Journal

The journal is a pre-existing durable private directory outside the store. One owner holds an
exclusive lock across scan and all live operations. Competing writers use separate directories.
The caller retains and rediscovers every directory.

Each record is immutable, one per `(lineage, op)`, with a safe canonical filename (`intent-` prefix).
It holds: magic `OSJOURNL`, format version, length-prefixed fields, a whole-payload checksum, the
store namespace and lineage, op, branch, kind, exact H1 bytes and condition, H0 and E0 (advance
only), the pending commit id, and deduplicated staged keys with length, digest and version. No
credentials. The staged list may be a conservative superset. It does not authorize collection: the
caller retains all pins, ancestors, bases and sidecars.

Installation order: write a unique temporary file, check every write, `fsync`, check close, install
atomically without replacement, `fsync` the directory. Only then send. A collision is never
overwritten. A temporary name is never actionable.

Failure during installation:

* Proven absence and no send: abort is allowed (`journal_failed`).
* Installed but the directory sync failed: send nothing, remove only this entry, sync the
  directory. If rollback cannot be proved durable, report `journal_uncertain`.

Startup scan reads final names under lock. It validates filename, checksum, binding, head encoding,
kind and condition. Unreadable, corrupt or inconsistent records are preserved, replay is
prohibited, and the retention inventory is marked incomplete. A scan error is never an empty
journal. Discovery never sends. File and directory durability are re-established before replay.

### Limits

| Limit | Value | Source |
| --- | --- | --- |
| Journal record size | 4 MiB | `max_record` in `src/store/publication_journal.cpp` |
| Staged objects per record | 4096 | `max_objects` |
| Text field (namespace, version, token) | 4096 bytes | `max_text` |
| Pack and commit sizes | `k_max_pack_bytes`, `k_max_commit_bytes` | same file |
| Ancestry walk | caller `walk_limit`; tip counts; last permitted commit is tested; zero is invalid in the transactional API | `observe` in `src/store/publication_recovery.cpp` |

Truncation, overflow, trailing bytes and unknown versions are rejected.

## Lifetime and outcomes

| State | Allowed actions |
| --- | --- |
| Open or closing | Stage. Abort vetoes publication but cannot force close. |
| Failed before intent | Cleanup, abort, free. A later success does not clear the veto. |
| Eligible | Explicit publish or abort. Preparation failure before install can be abandoned. |
| Intent recorded or unresolved | No abort, ordinary publish or destructive release. Free is busy. Send, reconcile and detach are serialized. |
| Detached | Live resources are released. Journal owns the fence. A failed transfer leaves the handle busy. |
| Published, lost or aborted | No mutation. Free needs all FAPL, VFD borrows and retained file identifiers released. |

Write results:

| Evidence | Result |
| --- | --- |
| Confirmed write | `OK` |
| First transmission, proven, unambiguous HTTP 412 | `LOST` immediately |
| 409, timeout, lost reply, 5xx, ambiguous exception, or 412 after possible retransmission | `UNKNOWN` |

A terminal reply resolves the live handle, not the journal cleanup obligation.

Engine results (`create_genesis`, `fork_branch`, `session_t::open_branch_write` need a caller-owned
`local_journal_t` with a stable namespace and lineage, outliving the call or session):

* `refused` with `journal_failed`: nothing sent, abort allowed.
* `journal_uncertain`: nothing sent, an intent may survive. Session stays `unknown`. Do not abort
  or republish. Reopen and scan the journal.
* Installed, then a sender failure before the conditional write: `unknown`, replayable.
* `publish_result_t::op` carries the operation id. The engine never retires a record.

Transactional VFD: bind the journal with `os_store_bind_journal` before update or fork. `os_info` reports
`operation` and `reason`. Uncertain installation and unknown delivery both return `OS_UNKNOWN` and
leave the handle `OS_UNRESOLVED`. Publish, release, abort and free stay busy.

## Recovery decision table

`retryable` is set only when the store reports writable refs. Reconcile and retry both require non-reusable tokens in the store capabilities; without them the result is `UNKNOWN`, not retryable, with no send. The token check applies to the walk row as well: "same token" must agree with "head equals H0", else backend violation.

`reconcile` first validates the frozen request against its retained target with the same rules as
`retry_exact`. A missing or inconsistent target gives `UNKNOWN` without retry. This read does not
count against the walk limit. It then reads the branch once, without mutation, validates head and
token together, and applies the first matching row. Cached heads, listings and timestamps are not
proof.

| Evidence | Result | Exact retry permitted? |
| --- | --- | --- |
| Read failure, malformed data, or absent advance ref | `UNKNOWN` | No |
| Create and ref absent | `UNKNOWN` | Yes |
| Create and ref present | Same incarnation `OK`; different `LOST` | No |
| Advance, E equals E0, H0 unchanged | `UNKNOWN` | Yes |
| Advance, inconsistent token/body or changed incarnation | `UNKNOWN`, backend violation | No |
| Advance, changed token, and generation or tip commit equal to H0's | `UNKNOWN`, backend violation, no walk | No |
| Advance, changed token, generation and tip both differ from H0's | Walk retained parents from the current tip | No |

Ancestry walk: validate each commit. Stop at the first `(op,b)` match (`OK`, and the commit must
equal our H1 tip or it is a backend violation) or at C0 (`LOST`). A missing or damaged commit, a
cycle, an unrelated root, or reaching the walk limit gives `UNKNOWN`. A match whose commit is not our H1 tip is `UNKNOWN` with backend violation. Loss is never inferred from
elapsed time. The proof relies on forward-only history and permanent expiry of E0. Two creators of
one source are told apart only by incarnation. A later writer can hide our tip but not remove our
operation from its ancestry.

## E3: detach unknown delivery

After an unknown outcome (including a caught exception), `session_t::detach()` or `os_detach`
transfers responsibility to the original locked journal. Close file identifiers, attachments and
FAPL borrows first. An in-flight publication and `journal_uncertain` do not qualify. Detach rereads
and syncs the record under the same binding and compares the checksum saved at install, including
the request and every staged entry. A fenced owner, or a missing, corrupt or substituted record, or
a sync failure, leaves the handle unresolved and busy. Detach never sends, resolves, retires or
aborts.

Success marks the session `detached` or the transaction `OS_DETACHED` and permits free. Read
`os_info` first. Keep the journal and target graph. Reopen with the same binding for store recovery.

## E4: live recovery

After an unknown delivery, use `session_t::reconcile(limit)` (writer) or `os_reconcile` (transactional VFD
update or fork). A positive limit bounds the read-only walk. Apply the decision table. Only proof
of success or loss changes state. Transactional callers get `OS_OK` (now `OS_PUBLISHED`) or `OS_LOST` (now
`OS_DEFEATED`). Otherwise `OS_UNKNOWN` keeps the diagnostics and permits later reconciliation or E3
detach if the evidence still matches.

`session_t::retry_exact()` and `os_retry_exact` authorize at most one send per call, only when a
fresh read shows the original condition. Neither relies on an earlier retryable observation. A
retry 412 is `UNKNOWN`, never `LOST`: reconcile again. A retry that gets a success reply with an empty token, or a token equal to E0 (advance), is `UNKNOWN` with backend violation, not `OK`. Retry refuses without a send unless the store has writable refs and non-reusable tokens; its fresh read must show the original condition (`retryable`), and a changed token or violation stops it before any send. Neither stages objects, changes the pin or
releases journal retention.

Both load the record once, freshly synced, and require the checksum saved at installation,
including the staged list. A changed or unreadable record gives no proof and no retry. Uncertain
installation never arms live recovery. Publication, recovery and detach are serialized, and
nested calls (for example from a callback during publication) cannot start another operation.
Transactional VFD results: `OS_BUSY` means not recoverable now (no intent digest) or recovery in progress;
`OS_REFUSED` means the handle is not `OS_UNRESOLVED`. Once detached or resolved, use the store
interface.

## Store-level recovery and retirement

Callers of the [recovery API](../include/objstore/publication_recovery.hpp) pass the store
namespace and lineage separately from the locked journal, because the backend cannot discover the
binding. `recovery_result_t` has `outcome`, `retryable` (an observation, not an authorization),
`backend_violation` and `attempted` (the sender was entered). Each call loads and syncs the record.

* `reconcile(store, binding, journal, op, walk_limit[, installed])`: no mutation.
* `retry_exact(store, binding, journal, op[, installed])`: reads again, validates the target, sends
  at most once. A refusal is `unknown`, not a loss.
* `retire(...)`: runs `reconcile` again, never sends. Cleanup is reported separately:
  `refused` without proof, `retired` after durable removal, `failed` with the verdict intact.

Retire only after `OK` or `LOST` (including after a successful retry). Unlink under lock and sync
the directory. An ambiguous unlink or failed directory sync fences the owner: reopen, scan, and
retire a surviving record only after fresh proof. Never expire unresolved entries or drop their
retention fences. Retiring does not audit every page or external base.

## Ledger

The ledger keeps distinct uploads from the first flush, even after a trim or overwrite. Size and
digest come from the encoding, not the receipt. Each PUT needs matching metadata. Reuse also needs a
full digest check between matching metadata reads, including unchanged and replaced nodes on edited
paths that needed no PUT. Inherited subtrees are not inventoried. The ledger does not replace graph
retention. [The preparation test](../tests/engine/test_engine_preparation.cpp) checks the request,
condition and evidence for all three kinds.

## Qualification

Rerun in an existing build `$b`:

```sh
ctest --test-dir "$b" -R '^engine_(qualification|restart|publication)$' --no-tests=error --output-on-failure
```

* [Engine qualification](../tests/engine/test_engine_qualification.cpp): two updates on one token
  and two forks from one commit each give one winner and one precondition failure. Reopened
  winner bytes are checked and the pinned reader and original stay unchanged. A retry repeats
  branch, body and token. A delayed original or a retry that loses its reply gives `UNKNOWN`, and
  reconciliation proves success with no third send.
* [Engine restart](../tests/engine/test_engine_restart.cpp): the scanned ledger matches four
  independent uploads, including a superseded pack. Writer exit before send recovers with one
  explicit retry. A lost success reply plus detach recovers by reconciliation. No objects are
  uploaded again. Frozen ref bytes, retirement, an empty scan and the reopened snapshot are checked.
* [Engine publication](../tests/engine/test_engine_publication.cpp): hook-injected installation and
  rollback faults give zero ref submissions, abort eligibility and surviving evidence after reopen.
  It also holds the E4 reentry regression: a callback during publication cannot start
  reconciliation or an exact retry.

These emulator and process checks do not establish remote store semantics or durability under power
loss.

## Acceptance matrix

Emulator rules: authoritative state lives outside the crashing client; request bytes, condition,
delivery, mutation and observation are recorded independently; barriers, not sleeps, hold requests.
These are exit gates, not results.

| RFC test | Required observations |
| --- | --- |
| 6, publication | Fail each upload, digest, length and journal step with no pre-intent ref write. Script every response and recovery row. Race two creators on one source and two writers on one token: one winner, complete reopened snapshots, unchanged pins, identical retry bytes. |
| 7, teardown | Sticky write, flush or truncate failures, teardown flush failure and application veto after clean close prevent submission and allow abort. |
| 8, sizes | Logical EOF reported independently. Superblock EOA above EOF rejected at open. Final inequality isolated with a synthetic trace. |
| 9, ownership | Failed close with an open child retains one attachment. After child close, attachments go one to zero within three release calls, then abort and free without publication. Test borrows, post-intent refusal, busy free, failed and successful detach, restart. |
| 10, tokens | Backend probe: change A to B to A, then replace using the first token. Reject writable admission if it succeeds. Run a nonreusing control. A passing probe alone is not a guarantee. |
