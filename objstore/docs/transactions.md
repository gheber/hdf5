# Transactions

**Only a successful conditional write of a branch reference publishes a snapshot.**
A flush can upload data. A clean close can make an update eligible for approval. A durable
journal entry makes a request recoverable. None of these tells a reader that the branch moved.

Follow one update of `left` below. For exact calls and ownership rules see the
[transactional VFD](transactional-vfd.md); for record layout, proof rules and retirement see
[publication and recovery](publication-recovery.md).

## Choose a backend

| Store | What a transaction can do |
| --- | --- |
| [Local](../src/store/local_store.cpp) | `os_store_open` uses existing, disjoint lineage and external roots. Local ref operations use a mutex and `flock`, not a lock held across the edit. Use one store per lineage per process. Never share it across `fork`. |
| [Ordinary S3](../src/store/s3_store.cpp) | `os_store_open_s3` accepts exact commit reads only, even when local lineage objects route external reads to S3. No branch lookup, journal binding or publication through this handle. |
| [S3 slots](../src/store/s3_slot_store.cpp) | `os_store_open_s3_slots` is a separate, gated qualification path with its own journal and loopback restriction. It does not grant ordinary S3 stores write access. See [S3 options](transactional-vfd.md#24-s3-backed-stores). |

Writers require atomic conditional writes, a consistent head and token from one read, and tokens
that never become valid again. Branches must not rewind, disappear or reuse names. Otherwise a
stale writer could overwrite a later change, and history could no longer prove which write won.
Keep immutable objects, ancestors, external bases and sidecars readable throughout recovery.

## Open and pin

For a local writer, bind a pre-existing private [journal](publication-recovery.md#journal) outside
the store with `os_store_bind_journal`. Keep its directory, namespace and lineage identity for
restart. One owner locks the directory; independent owners need separate journals. Serialize
adapter calls and finish all transactions before `H5close`.

`os_begin` with `OS_UPDATE` reads `left` once. Call that head `H0`, its commit `C0` and its opaque
version token `E0`. The writer keeps all three. A branch reader also pins once; an `OS_COMMIT`
reader selects an exact snapshot. Neither follows later advances. A reader closes, aborts and
frees its handle without approval or publication.

Bind the transaction to a caller-owned file access property list with `H5Pset_fapl_objstore`.
Use `os_open` on the existing nonempty file, not `H5Fcreate`. The helper owns the primary file
identifier. Close your property lists, children and extra references, not that identifier.
See the [C example](transactional-vfd.md#25-typical-update-sequence) and
[open checks](../src/native/transaction.cpp).

## Modify and stage

Writes affect a private view. For example, write a page, call `H5Fflush`, then overwrite it.
The writer reads the second value; another reader pinned to `C0` still reads the original.
The first pack may already exist in the store. Its receipt stays in the ledger even if the final
map no longer uses it. Aborting does not delete those objects.

The [driver](../src/native/vfd.cpp) and [session](../src/engine/session.cpp) distinguish the
address limit (EOA) from logical length (EOF). Truncate brings EOF to EOA. Shrink followed by
regrowth must not expose discarded bytes from the old map or base. Missing or damaged required
data is an error, not a hole. See the [staging and restart cases](transactional-vfd.md#8-acceptance-cases).

## Close and decide

Call `os_close` once after closing all children. HDF5 can still write after its closing flush.
Approval requires a clean first close under `H5F_CLOSE_SEMI`, unchanged access intent, no primary
identifier or attachment, no sticky error and equal EOA and EOF. Only then call `os_decide(t,1)`
if the application accepts the result. `os_publish` checks the gates again.

Before publication, veto a failed or unwanted edit with `os_decide(t,0)`. Remove blockers and use
`os_release` for cleanup, then `os_abort` and `os_free`. A later successful cleanup cannot undo a
veto. Never repeat a failed checked close. See the [open child](../tests/test_semi_close_release.cpp)
and [sticky error](../tests/test_sticky_errors.cpp) tests.

## Publish once

[Engine preparation and submission](../src/engine/publication.cpp) separate three operations:

| Operation | Target and condition |
| --- | --- |
| Update | Stage remaining pages, rebuild the map and write a commit with parent `C0`, branch and fresh operation ID. Keep the branch incarnation, change generation and require `If-Match: E0`. |
| Fork | `OS_FORK` needs approval but no file. Validate a retained commit and point a new branch at it without uploading another commit. Use a distinct operation ID, fresh incarnation and generation, and `If-None-Match: *`. |
| Genesis | Engine `create_genesis` writes a new root and immediately attempts conditional creation with a fresh incarnation and generation. Import alone does not create a branch. |

Check the [ledger](publication-recovery.md#ledger) against expected object keys, digests, lengths
and versions. Freeze the exact new head bytes and condition. Install and sync the immutable intent
and its directory **before** entering the sender. No layer automatically sends again.
[Preparation tests](../tests/engine/test_engine_preparation.cpp) check all three request types.

## Handle conflicts and uncertainty

| Evidence at publication | Action |
| --- | --- |
| Confirmed success (`OS_OK`) | Free the published handle after releasing borrows. New branch opens can see this snapshot or a successor. |
| Definite first precondition failure (`OS_LOST`) | Free the defeated handle. To apply the edit again, start a new transaction and reconsider the changes against the new pin. Never refresh `E0` on the old edit. |
| Preparation refused or intent proven absent (`journal_failed`) | No ref submission. Clean up and abort the failed transaction. A premature publish refusal alone does not change state. |
| Installation uncertain (`journal_uncertain`) | Nothing was sent, but an intent may survive. Preserve the journal for restart. No live retry, reconciliation or detach. |
| Installed intent but sender failed, timed out or lost its reply | Treat delivery as unknown, even if the sender failed before the write. Recover the original operation. |

If two writers start at `E0`, only one can advance `left`. A proven first HTTP 412 means loss.
A 409, server error or ambiguous reply does not. **A retry 412 is unknown**: the delayed original
may have won before the retry arrived. The [race tests](../tests/engine/test_engine_qualification.cpp)
cover this distinction. [Publication faults](../tests/engine/test_engine_publication.cpp) cover
installation and rollback failures.

## Recover without changing the edit

`OS_UNKNOWN` leaves the transaction `OS_UNRESOLVED`. Save `os_info` diagnostics. Neither an
operation ID nor an attempted head proves delivery. Do not publish again, release, abort or free.

1. With a verified installed intent, call `os_reconcile` with a positive walk limit. It reads
   without sending. Creation is decided by branch incarnation, not by the source commit. For an
   advance, a later tip can hide success: walk parents for the recorded operation and branch at
   the exact target commit. Reaching `C0` first proves loss. Missing evidence or an exhausted
   limit leaves the result unknown. Stop on `backend_violation`. See the
   [decision table](publication-recovery.md#recovery-decision-table).
2. If the original condition still holds, `retryable` describes that read only. Explicit
   `os_retry_exact` checks again and can submit **once per call** with the same branch, bytes and
   condition. Creation requires absence; advance requires both `H0` and `E0`. Never restage,
   rebase or mint a new operation for a retry. If still unknown, reconcile again.
3. To stop live recovery, close outstanding borrows and use [detach](publication-recovery.md#e3-detach-unknown-delivery).
   Only a successful transfer to the original journal permits freeing an unresolved handle.
   Detach neither cancels nor proves the write.
4. After restart, reopen the same journal under lock and scan. Discovery never sends. Preserve
   unreadable records; a failed scan is not an empty journal. Use the [store API](publication-recovery.md#store-level-recovery-and-retirement)
   for recovery and retirement. Even a terminal live reply leaves the record. `retire` requires
   fresh proof of success or loss and reports cleanup separately. Never expire an unresolved intent.

See [recovery implementation](../src/store/publication_recovery.cpp) and the
[restart test](../tests/engine/test_engine_restart.cpp) for exit before send, lost replies and
recovery without uploading the objects again. Emulator tests do not establish remote guarantees
or power-loss durability.
