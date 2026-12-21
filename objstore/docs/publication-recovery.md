# M5 design review: publication and recovery

Proposal, not implementation evidence. Scope: [DRAFT-3 publication](https://github.com/gheber/object-store-vfd-rfc/blob/75f9752/sections/publication.tex),
[charter R4 and R6](https://github.com/gheber/object-store-vfd-rfc/blob/75f9752/poc/CHARTER.md)
and [evaluation tests 6–10](https://github.com/gheber/object-store-vfd-rfc/blob/75f9752/sections/evaluation.tex).
Use a local journal and a deterministic object store emulator. No changes to
HDF5 core, object formats, remote ref permissions or garbage collection.

## Review decisions

Only the conditional write of one branch reference publishes. A pack, commit,
clean close or durable intent is not evidence that the branch changed.

* Split preparation from submission in [engine publication](../src/engine/publication.cpp)
  and the [typed store interface](../include/objstore/store_io.hpp). Calling
  `create_ref` or `advance_ref` again would generate a different head. Prepare
  once, freeze bytes and condition, and give the sender no identity generator.
  Route genesis publication, metadata-only forks and updates through this gate.
  Import alone remains immutable-only. No unjournaled fallback for writers.
* Put the protocol below the [native adapter](native-vfd.md). The engine owns
  preparation and outcomes; the caller supplies the journal and store binding
  before publishing. The adapter adds eligibility checks and exposes detach,
  scan, reconcile, retry and retirement without needing a live file on restart.
  Keep the existing close, decision and explicit publish calls distinct.
* Require strongly consistent head reads (body and token together), atomic
  conditional create and replace, and permanent invalidation of old tokens.
  Branches never rewind, disappear or reuse names. Reject unknown or reusable
  token semantics for writes, including retry. Immutable pins remain readable.
  Fresh generations cannot compensate for a store that accepts stale tokens.

## Prepare and freeze

One owner serializes operations per transaction. Pin `(H0,E0)` once at open
for advance. Never refresh the opaque token E0. A head H contains commit C,
generation g and incarnation i. Creation has no prior head.

1. For HDF5 writes require a successful checked final close under
   `H5F_CLOSE_SEMI`, no other file identifiers or children, zero attachments,
   no sticky error, final logical EOF equal to EOA and explicit application
   approval. Flush and close never publish. A fork needs approval but no file.
2. Finish staging. Keep a ledger from the first flush through final commit.
   For each uploaded pack, node and commit compare receipt key, SHA-256 digest
   against the intended key, byte count and exact version where available.
   Verify existing objects before reuse. Preserve M2 damage checks; an alias
   or later good flush cannot clear a failure. Missing evidence vetoes intent.
3. For advance, write a fresh commit with parent C0, unique operation id `op`
   and target branch `b`. Keep i, mint g and use `If-Match: E0`. For creation
   mint both i and g and use `If-None-Match: *`. Genesis uses its new root;
   a fork validates a retained commit (including an Onion import) and uses a
   fresh journal op, not the source commit's op. It uploads no new commit.
4. Serialize H1 once with the existing codec. Save the exact request below.
   No automatic retries in any layer. Mark the transaction unresolved before
   entering the sender so exceptions cannot reopen the preparation path.

## Caller-owned journal

Use a pre-existing durable private directory outside the store. One owner
holds an exclusive directory lock across scan and all live operations; reject
another owner. Competing writers can use independent directories. The caller
must retain and rediscover every directory. Detach transfers responsibility
within this journal, not by copying or moving the file.

One immutable record per `(lineage, op)` with a safe canonical filename:

* magic, format version, bounded length-prefixed fields and whole payload
  checksum; reject truncation, overflow, trailing bytes and unknown versions;
* stable store namespace and lineage, op, branch and operation kind, exact H1
  bytes and condition, plus H0 and opaque E0 only for advance; no credentials;
* pending commit id and deduplicated staged keys including verified reuses,
  with lengths, digests and versions. A conservative superset is acceptable.
  Protect the target graph as well as this list. Retain all pins, ancestors,
  bases and sidecars externally; the list alone cannot authorize collection.

Write a unique temporary file, check all writes, `fsync` the file, check close,
install under the final name atomically without replacement, then `fsync` the
directory. Only then send. Never overwrite a collision. A temporary name alone
is never actionable. Before installation, failure means no send and abort is
safe. If installation succeeded but directory sync failed, send nothing;
remove only this attempt's entry and sync the directory before acknowledging
abort. If rollback cannot be proved durable, block cleanup and report journal
uncertainty, not a successful abort. This double fault is a limit on the
charter's abort guarantee: a surviving final record looks just like a crash
before send. Never tell the caller it was cancelled if recovery can replay it.

At startup scan final names under lock. Validate filename, checksum, binding,
head encoding, operation kind and condition before use. Report unreadable,
corrupt or inconsistent records; preserve them, prohibit replay and mark the
retention inventory incomplete. Never treat a scan error as an empty journal.
Re-establish file and directory durability before replay of a surviving entry.
Discovery itself never sends. A crash after install, before send, during send
or after a reply leaves the same recovery question. Never infer first send
from an absent response or a local counter.

## Lifetime and outcomes

| State | Allowed actions |
| --- | --- |
| Open or closing | Stage as permitted; abort vetoes publication but cannot force close. |
| Failed before intent | Finish cleanup, abort and free. No later success clears a veto. |
| Eligible | Explicit publish or abort. Preparation failure before install can be abandoned. |
| Intent recorded or unresolved | No abort, ordinary publish or destructive release. Free is busy. Serialize send, reconciliation and detach. |
| Detached | After validating durable ownership, release live resources only. Failed transfer leaves the handle busy. Journal owns the fence. |
| Published, lost or aborted | No further mutation. Free still requires all FAPL and VFD borrows and retained file identifiers released. |

A confirmed write returns `OK`. Only a proven first transmission with an
unambiguous HTTP 412 returns immediate `LOST`. Any 409, timeout, lost reply,
5xx, ambiguous exception or 412 after possible retransmission returns
`UNKNOWN`. A retry can lose against its own successful first send. A terminal
reply resolves the live handle, not the journal cleanup obligation.

## Recovery decision table

Before reading the branch, `reconcile` validates the frozen request against
its retained target using the same rules as `retry_exact`. A missing or
inconsistent target gives `UNKNOWN` without retry. This target read does
not count against the ancestry walk limit.

Read the named branch once per `reconcile`, without mutation. Validate the
head and token together. Apply the first matching rule. No cached head,
object listing or journal timestamp is proof.

| Evidence | Result | Exact retry permitted? |
| --- | --- | --- |
| Read failure, malformed data, or absent advance ref | `UNKNOWN` | No |
| Create and ref absent | `UNKNOWN` | Yes |
| Create and ref present | Same incarnation: `OK`; different: `LOST` | No |
| Advance and E equals E0 with unchanged H0 | `UNKNOWN` | Yes |
| Advance with inconsistent token/body or changed incarnation | `UNKNOWN`, flag backend violation | No |
| Advance with changed token | Walk retained parents from current tip | No |

Validate each commit before using it. Stop at the first `(op,b)` match
(`OK`) or C0 (`LOST`). A missing or damaged commit, cycle, unrelated root or
configured walk limit without proof gives `UNKNOWN`. Count the tip against
the limit and test the last permitted commit. Never infer loss from elapsed
time. The proof depends on forward-only history and permanent expiry of E0.
Two creators can name the same source; only incarnation distinguishes them.
A later writer can hide our tip but not remove our operation from its ancestry.

`retry_exact` requires explicit caller authorization and a fresh retryable
observation above. Validate the frozen request against the retained target,
including parent, branch and op for advance. Submit identical H1, key and
condition once, with no new uploads, identity, token or rebase. A delayed
original and a retry cannot both satisfy the same condition. Return `OK` on
success, otherwise `UNKNOWN` for ambiguous delivery including any retry 412.

Retire explicitly only after `reconcile` proves `OK` or `LOST`, including after
successful retry. Unlink under lock and sync the directory. Report cleanup
failure separately from publication; repeat reconciliation if the file returns
after restart. Never expire unresolved entries or drop their retention fences.

## Store checkpoint

[Recovery API](../include/objstore/publication_recovery.hpp) callers supply the
store namespace and lineage independently of the locked journal. The backend
cannot discover that binding. Each call loads the named record from disk and
syncs the validated file and directory. A failed check leaves the outcome
unknown. `retryable` describes the observed ref, not a reusable authorization.
`retry_exact` reads again, validates the target commit, and sets `attempted`
when entering the sender. A refusal is unknown, not a loss. Use `reconcile`
for ancestry proofs. Neither operation retires records. The caller still
retains the full graph; the store does not audit every page or external base.
`retire` runs `reconcile` again, never sends, and reports cleanup separately:
`refused` without proof, `retired` after durable removal, or `failed` with the
original verdict intact. An ambiguous unlink or failed directory sync fences
this owner. Reopen and scan before releasing retention; retire any surviving
record only after fresh proof. Engine and adapter integration remain design work.

## Implementation checkpoints and acceptance

1. Add a scripted emulator behind [object store I/O](../include/objstore/object_store.hpp).
   Keep authoritative state outside the crashing client. Record request bytes,
   condition, delivery, actual mutation and client observation independently.
   Hold and release requests at barriers, not with sleeps. First test: apply an
   advance, drop its reply, advance again, restart and prove the earlier win
   without another write. Control: a competing sibling won instead.
2. Add frozen requests, receipt ledger and local journal. Kill the writer at
   each persistence and send boundary, including retirement. Inject partial
   writes, sync errors, failed rollback, collisions, wrong bindings, malformed
   files and concurrent recovery. Compare scanned keys with an independent
   traversal of the pending snapshot after detach and fresh process startup.
3. Integrate engine and native lifecycle. Exercise this matrix on the emulator
   and rerun the existing byte, native and Onion suites. These are exit gates,
   not results.

| RFC test | Required observations |
| --- | --- |
| 6, publication | Fail each upload, digest, length and journal step; no pre-intent ref write. Script every response and recovery row for creation and advance where applicable. Race two creators on one source and two writers on one token. Verify one winner, complete reopened snapshots, unchanged pins, identical retry bytes, late delivery and dropped retry success. |
| 7, teardown | Sticky write, flush and truncate failures despite later success, teardown flush failure and application veto after clean close all prevent submission and allow abort. |
| 8, sizes | Logical EOF reported independently; reject superblock EOA above EOF at open. Isolate final inequality with a synthetic trace and no sticky error. |
| 9, ownership | With an open child, failed close retains one attachment; release cannot detach. Close child, finish retained ID cleanup, observe one to zero, at most three release calls, abort and free without publication. Test borrows, post-intent refusal, busy free, failed and successful detach and restart. |
| 10, tokens | In an isolated backend probe change A to B and back to A. Attempt replacement using the first token. Reject writable admission if it can succeed. Run a nonreusing control; a passing probe alone is not a guarantee. |
