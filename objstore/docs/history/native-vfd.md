# M3: Native HDF5 virtual file driver

> **Historical archive.** This is the original `native-vfd.md` as it stood before the
> documentation was rewritten. It is kept for the record and is not maintained.
> For current information, read [the current transactional-vfd.md](../transactional-vfd.md).
> Links to the other archived guides stay inside this `history/` directory.

**Close never publishes.** The caller must approve a clean final close and publish explicitly.
This specifies the native [charter and RFC](../../README.md#reproducibility-record) subset, not results.
Keep [M1](store-format.md) and [M2](storage-engine.md) (`799e7e93b93`) independent
of HDF5. No format changes.

## 1. Scope

Use one local store per lineage per process, never across `fork` in either process. Serialize
calls across live transactions. Retain all objects. Support existing self-contained files only.

Setup: create and close an ordinary `sec2` file. Bind immutable external key, exact size and
independent SHA-256 in `genesis_spec_t`; a digest cannot pin a mutable path. Explicit M2
`create_genesis` publishes a root and ref immediately (4096-byte pages, no base upload).
Thus it cannot serve `H5Fcreate`: new files need unpublished empty sessions and conditional
creation only after approved close. Reject create, exclusive and truncating opens.

Exclude private APIs, library patches, stable ABI, MPI, SWMR, async or reentrant use, cross-file
features, file images, merging, signing and collection. Defer sidecars to M4, durable intent and
recovery to M5, adaptive maps to M6 and remote stores to M7. No backend qualification.

## 2. Experimental C interface

The [installed header](../../include/objstore_vfd.h) declares the C interface implemented by
`objstore_vfd`. These functions belong to the adapter, not HDF5. The C++23 implementation
uses the baseline shared HDF5 C library and public `H5FDdevelop.h`. It links
[M2](../../include/objstore/engine.hpp) privately.

```c
typedef struct os_store os_store_t;
typedef struct os_txn os_txn_t;
typedef enum { OS_COMMIT, OS_BRANCH, OS_UPDATE, OS_FORK } os_mode_t;
typedef enum { OS_OK, OS_INVALID, OS_BUSY, OS_ERROR, OS_REFUSED,
               OS_LOST, OS_UNKNOWN } os_result_t;
typedef enum { OS_READY, OS_OPENING, OS_ACTIVE, OS_CLOSING, OS_CLOSED,
               OS_ELIGIBLE, OS_FAILED, OS_RELEASED, OS_ABORTED, OS_PUBLISHED,
               OS_DEFEATED, OS_UNRESOLVED, OS_DETACHED } os_state_t;
typedef enum { OS_PROOF_UNKNOWN, OS_PROOF_OK, OS_PROOF_LOST } os_proof_t;
typedef struct {
    os_proof_t outcome;
    int retryable, backend_violation, attempted;
} os_recovery_t;
typedef struct {
    os_state_t state;
    uint64_t serial, borrows, attachments, eoa, eof, first_failure;
    int owns_file, veto;
    char pin[65], attempted[65], callback[16], code[32], reason[32];
    char operation[33];
} os_info_t;

os_result_t os_store_open(const char *lineage, const char *external, os_store_t **out);
os_result_t os_store_bind_journal(os_store_t *store, const char *directory,
                                  const char *store_namespace, const char *lineage_id);
os_result_t os_store_free(os_store_t **store);
os_result_t os_begin(os_store_t *store, int mode, const char *selector,
                     const char *new_branch, const char *name, int verify, os_txn_t **out);
herr_t H5Pset_fapl_objstore(hid_t fapl, os_txn_t *t);
os_result_t os_open(os_txn_t *t, hid_t fapl, hid_t *file);
os_result_t os_close(os_txn_t *t);
os_result_t os_decide(os_txn_t *t, int app_ok);
os_result_t os_publish(os_txn_t *t);
os_result_t os_detach(os_txn_t *t);
os_result_t os_reconcile(os_txn_t *t, uint64_t walk_limit, os_recovery_t *out);
os_result_t os_retry_exact(os_txn_t *t, os_recovery_t *out);
os_result_t os_release(os_txn_t *t);
os_result_t os_abort(os_txn_t *t);
os_result_t os_info(const os_txn_t *t, os_info_t *out);
os_result_t os_free(os_txn_t **t);
```

Open existing disjoint lineage and external roots. Copy retained C strings; require outputs,
return null handles or `H5I_INVALID_HID` on creation failure. Results (omit `OS_`): OK success,
INVALID bad input/state, BUSY outstanding ownership, ERROR operational failure. Setter fails negative.

| Mode | Selector and M2 operation at begin | File access |
| --- | --- | --- |
| `OS_COMMIT` | 64 lowercase hex digits, `open_commit` | `H5F_ACC_RDONLY` |
| `OS_BRANCH` | M1 branch name, `open_branch_read` | `H5F_ACC_RDONLY` |
| `OS_UPDATE` | M1 branch name, `open_branch_write` | `H5F_ACC_RDWR` |
| `OS_FORK` | Exact id, validate with `read_commit`; require valid `new_branch` | None; no session or FAPL |

`mode` accepts only the four `os_mode_t` constants above. Check the integer before converting to
an enum; negative values and values above `OS_FORK` return `OS_INVALID` with a null transaction.
Only forks take `new_branch`; pass NULL otherwise. Bind one nonempty logical name exactly at begin
(NULL for forks), never a path lookup. `verify` enables M2 base checks (0 default, 1 on).
Begin pins once. Writers save head and opaque token from that same read, never refresh. Updates
and forks require a bound journal and writable refs with non-reusable tokens. Missing inputs fail.

`os_info` snapshots any live state: preserve pin, last sizes, first sticky callback and sequence
(0 absent), terminated error code and reason through cleanup. Save M2 attempted head if returned;
its id is not proof of publication. Empty means unavailable.

Example (C sketch; `s` open, `p` a fresh file access property list, `CHECK` abandons on failure):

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

On abandonment veto first, close outstanding children and lists, release, abort and free. Check each
result. Free on success or loss; retain UNKNOWN as specified below.

## 3. Ownership and transitions

| Resource | Lifetime and invariant |
| --- | --- |
| Transaction | Caller owns until free. Retains store (store free BUSY), configuration, pin and one session except forks. |
| FAPL | One borrow per info copy. `H5Pset_driver` invokes `fapl_copy`; `fapl_get` also acquires, `fapl_free` drops one. Balance internal copies, `H5Pcopy`, `H5Fget_access_plist` and replacements. |
| Attachment | Count each returned `H5FD_t` independently. Only its close drops one after saving sizes and status. Unwind partial acquisitions locally. |
| Primary id | Helper owns the `H5Fopen` reference. Caller borrows `file`, must not close it, and owns all children, additional ids and extra references. |

Reject counter exhaustion. `cmp` orders process-unique nonzero transaction serials without
subtraction. Distinct pins or transactions never share file state even for identical names and
commits. Hold no lock over HDF5 calls. Finish before `H5close`.

| From | Event | To and effect |
| --- | --- | --- |
| Begin | Successful pin | READY; no attachment, no approval |
| READY (file) | Checked open | OPENING, then ACTIVE on complete success; otherwise FAILED |
| ACTIVE | Checked close | CLOSING, then CLOSED on clean completion; otherwise FAILED |
| CLOSED (update), READY (fork) | `os_decide(t,1)` | ELIGIBLE if all gates hold |
| Any prepublication state outside an operation | `os_decide(t,0)` | FAILED; irrevocable veto, including after approval |
| ELIGIBLE | Explicit publish | PUBLISHED, DEFEATED, FAILED or UNRESOLVED |
| UNRESOLVED after unknown delivery | `os_reconcile` or `os_retry_exact` | PUBLISHED on OK, DEFEATED on proven loss, otherwise UNRESOLVED |
| UNRESOLVED after unknown delivery | `os_detach` with no borrows or attachments | DETACHED only after verifying the installed intent |
| Prepublication, including FAILED | Release | Veto first; FAILED while cleanup pending, RELEASED when complete |
| Detached prepublication, including RELEASED | Abort | ABORTED; discard private state |

Readers abort after close, never publish. Veto any application or HDF5 error, even before
callback dispatch. Sticky errors block approval immediately; allow teardown I/O but enter FAILED
on detach. Failure is irreversible. Reject unlisted transitions without I/O.

### Admit one real open

Use a caller-owned file access list. Reject both `H5P_DEFAULT` and `H5P_FILE_ACCESS_DEFAULT`
before `H5Pset_driver`: a later setter failure cannot undo a change to the predefined list.
Register and install counted info; explicitly set `H5F_CLOSE_SEMI`. Close failed FAPLs.
Each class clears its cached id in `terminate`: after `H5close` a valid id can name another driver.
`os_open` checks READY, native VOL, `H5Pget_driver` before casting `H5Pget_driver_info`, matching
transaction and serial, and `H5Pget_fclose_degree`. Preflight both values with `H5Pget_alignment`:
`H5FD_open` reads them after driver open and can strand an attachment if either is missing.
Reject a zero logical EOF on the pin in **every**
file mode, including UPDATE, before arming admission or calling `H5Fopen`. With initial EOA zero,
RDWR alone can initialize a new superblock (`src/H5Fint.c:2091–2105`); filtering creation bits
is insufficient. Arm one admission only around synchronous
`H5Fopen(name,mode_flags,fapl)`; disarm on every exit. Callback requires that admission, matching
info, name, exact flags, SEMI (not DEFAULT), valid limits and zero attachments. Reject nested,
second and direct opens, SWMR, CREAT, EXCL, TRUNC and unknown bits.

`H5Fcreate` may try RDWR with creation bits stripped. Neither tentative nor full call has admission:
reject both without changing session, pin or eligibility. Save any returned id for cleanup; expose
only after successful checked open with one matching instance and `H5Fget_intent` exactly equal to
`mode_flags`. Failed checked opens cannot retry; their driver close never qualifies.

### Close and release

Before `H5Fclose(f)` require the primary, one matching attachment, `H5Iget_ref(f)==1`,
`H5Fget_obj_count(f,H5F_OBJ_FILE)==1` and `H5Fget_obj_count(f,H5F_OBJ_ALL)==1`. Omit
`H5F_OBJ_LOCAL` to catch `H5Freopen`. Id counts miss `H5Iinc_ref` and `H5Iget_file_id` references.
On query failure or extra ids/references fail permanently and retain the primary for cleanup.
For children alone fail permanently **then attempt** SEMI close to observe the actual refusal.

Immediately before a qualifying close, repeat `H5Fget_intent` on the live primary. Require exactly
`H5F_ACC_RDWR` for UPDATE or `H5F_ACC_RDONLY` for readers. `H5Fstart_swmr_write` can add
`H5F_ACC_SWMR_WRITE` after admission (`src/H5Fint.c:3983`, `src/H5VLnative_file.c:191–213`).
On mismatch or query failure, latch a permanent veto, enter FAILED and retain the id for release.
Cleanup checks ownership and blockers, not eligibility; even a successful cleanup close cannot qualify.

Save the first `H5Fclose` result. On success forget the id; **never query or close it again**.
Require matching successful driver close during that call and zero attachments. Negative return
permanently fails. Only then use `H5Iis_valid`; forget invalid ids, defer on query error.

`os_release` attempts at most one cleanup close per call under the same ownership rules.
While attached check blockers first; return BUSY until removed. Never force detach. For a
retained id after detach retry only `H5Fclose`, never object queries. Once both id and attachment
are gone discard session and stages, keeping diagnostics. Repeat release succeeds.

| First close | Required cleanup in at most three release calls total per case |
| --- | --- |
| [Open group](../../tests/test_semi_close_release.cpp) | Negative, one attachment, no VFD close. Release while blocked returns BUSY. Close group; attachment still one. Release closes retained id, exactly one VFD close, count zero. |
| [Closing flush or truncate fails](../../tests/test_sticky_errors.cpp) | Negative, sticky, one VFD close, count zero but id still valid. Release closes retained id successfully without a second VFD close. |

Test repeat release and publish refusal, then abort and free. Abort is BUSY with attachment or
primary; otherwise discard once (M2 abort if usable). Repeat abort or release after abort succeeds.
Free only ABORTED, PUBLISHED, DEFEATED or DETACHED with no borrow, attachment, id or operation; else BUSY.
Null freed handles; repeated null free succeeds. Stale aliases invalid.

### Publication and errors

Any veto permanently bars both approval and publication, including for forks. Neither layer may
have a recorded exception or sticky error. For updates check at both gates: a real completed open,
clean first close with matching intent, zero attachments, no retained primary id and `EOA == EOF`.
A size mismatch returns REFUSED and enters FAILED before any further uploads or ref attempts;
never repair it. Forks need approval but no file. Only `os_publish` and explicit `os_retry_exact` can write refs after setup.
Never publish from callbacks or cleanup; the driver close callback neither flushes nor truncates.

- Update: `session_t::publish` once, retaining M2 receipts, suspect slice and edited path checks
  (not a full scan). Advance to one child with original token and unchanged incarnation.
- Fork: `fork_branch` once at pin with `If-None-Match: *` and fresh incarnation. Edit separately
  only after success.

Premature publish returns REFUSED unchanged. M2 refusal returns REFUSED and enters FAILED;
success returns OK, definite first loss LOST. Never retry automatically, rebase or roll back.

Latch first failed write, flush or truncate callback before returning, including validation,
nonsticky M2 range errors, injection and exceptions. Use fixed storage independent of tracing;
later results never replace it. Plain read errors are nonsticky. Return negative status, NULL or
`HADDR_UNDEF` with best-effort `H5Epush2`. Comparison and ownership cleanup must not throw.

One exception to the negative callback return is needed on this HDF5 baseline. During the
adapter's own `H5Fclose` only, a failed **validated write** can strand the metadata cache and
abort Debug `H5close` in `H5SL_term_package`. Latch the actual error or exception and veto
first, then acknowledge the discarded write to HDF5 so destruction can finish. This includes
the first failure on the late superblock write. Never reenter an exception-damaged session.
This does not mask validation errors, reads, flushes, truncates or writes outside that close.
Even if `H5Fclose` succeeds, `os_close` fails and neither approval nor publication can succeed.

Catch all exceptions at C entries and callbacks. Fail, allow teardown and destroy damaged sessions
without further engine calls. If a ref write is possible (including exceptions escaping either
publication call) or M2 reports unknown, return UNKNOWN, state UNRESOLVED. Retain store and handle;
release, abort, free and publish return BUSY. After unknown delivery,
[detach](publication-recovery.md#e3-detach-unknown-delivery) permits free without resolving
publication or retiring evidence. Uncertain installation cannot detach or recover live.

For [live recovery](publication-recovery.md#e4-live-recovery), pass a non-null transaction
and output. `os_reconcile` requires a positive walk limit that fits `size_t`. Invalid inputs
return INVALID. Both calls return REFUSED outside UNRESOLVED and BUSY during another
operation or without an installed checksum. A failed evidence check returns UNKNOWN.
`retryable` describes a read, not permission to resend. `attempted` records entry into
the retry sender. Stop on `backend_violation`. Only OK and LOST change state. Neither
call replaces `os_info` diagnostics or removes the record. FAPL borrows can remain during
recovery but block detach and free. There is no native restart or retirement interface.

## 4. Driver contract

Use `H5FDregister`, `H5FD_CLASS_VERSION`, a distinct experimental name and value, SEMI class default,
`H5FD_t` first in a standard-layout instance and `H5FD_FLMAP_SINGLE`. Leave allocation and free
to HDF5. `query` reports zero feature bits even for a class query: no accumulator, aggregators,
sieving, POSIX handle or SWMR. Use scalar callbacks only, no driver superblock data or handle.
Reject deletion. Leave **both `lock` and `unlock` NULL**, not successful no-op callbacks.

On the baseline, `H5FD_lock` and `H5FD_unlock` return success without dispatch when absent
(`src/H5FD.c:2611–2635,2677–2701`). There is no writer exclusion. On first open the **presence**
of `lock`, not whether locking is enabled, sets `set_flag` (`src/H5Fint.c:2005–2007`). With it,
RDWR sets write status, dirties the superblock and flushes tagged superblock and extension metadata
(`2196–2218`); each tagged flush calls `H5FD_flush(...,false)` (`src/H5Fio.c:442`). With NULL,
HDF5 skips that block, including its version 3 consistency checks for writers and readers. Require
clean closed inputs; rely on private views and conditional publication, not status bits.

This does **not** remove close traffic. On normal last RDWR close with a superblock and flushing
requested, phase 2 truncates and calls `H5FD_flush(...,true)` (`src/H5Fint.c:1441–1442,2363–2394`).
After free-space manager shutdown, even without `lock`, HDF5 clears both write bits, calls
`H5F_eoa_dirty` even if they were clear, frees aggregators and truncates again (`1488–1525`).
`H5F_eoa_dirty` dirties the superblock (`src/H5Fsuper.c:1509–1511`); cache destruction can write it
**after** the closing flush (`src/H5Fint.c:1561–1566`). M2 publish stages any remaining dirty pages.
Do not assume a final flush follows the last write.

- Use absolute callback offsets. Maximum endpoint
  `min(HADDR_MAX, INT64_MAX)`; require `0 < maxaddr <= class maximum` and pinned EOF within it.
  Reject undefined addresses, lossy conversions, null nonempty buffers and overflow. Check
  `a <= EOA <= maxaddr` and `n <= EOA-a` before access. Zero length at EOA succeeds without growth.
- One address space for every `H5FD_mem_t`. `get_eoa` starts at zero. `set_eoa` only sets the limit,
  even on read-only probes. `get_eof` returns logical length. HDF5 must reject a stored end beyond EOF.
- Delegate reads and writes to M2. Below EOF resolve latest dirty/staged bytes, shrink mask,
  committed map, base below `base_limit`, then zeros. Zero-fill `[EOF,EOA)` even within a page.
  Never fall through on a required object error; failed reads preserve the callback buffer.
  Writes may extend EOF. Flush stages only. Truncate reconciles EOF to EOA, including shrink masks
  and boundary slack. Honor repeated callbacks in order regardless of `closing`. Readers reject
  writes; reader flush and truncate are harmless no-ops, never writer calls into M2.

## 5. Independent observations

Under test hooks, capture ordered events with process, transaction serial, instance, sequence,
operation, flags, memory type, absolute address, length, closing flag, EOA and EOF before and after,
result, counter changes and application phase. Copy actual write payloads before return and successful
read bytes for comparison. Capture through final close. Trace loss fails evidence, never alters state.
Use a separate `object_store_t` decorator for requests, ranges, object ids, bytes, conditions,
receipts, creation versus reuse and outcomes. Separate setup, fork, edit, verification and export.
Start each edit's counters before `os_begin` (in particular before open) and stop only after
`os_publish` returns. Include all implicit open and close I/O, every flush and final M2 staging.
Attribute interleaved operations by transaction. Do not infer backend traffic from callbacks or
trace-touched pages from the overlay.

**Byte oracle.** Copy the independent parent bytes to scratch. Use `H5FDopen` with
`H5Pset_fapl_sec2`, not `H5Fopen`. From EOA zero replay successful callbacks in order:
`H5FDset_eoa`, `H5FDwrite` with captured bytes, `H5FDflush` and `H5FDtruncate` with captured
closing flags. Only nonempty writes (max of length and end) and truncate (current EOA) change
length. Compare `H5FDread` bytes and every size transition. `H5FDclose` without added operations;
compare length and every byte to `export_commit` of the published id. Report first difference
and trace prefix. Independently repeat application edits with HDF5 `sec2`; compare reopened
objects, types, extents, values and attributes, not layout or timestamps.

**Page oracle.** For page size `S` and final logical EOF `F`, independently form the union `T`:

- For every successful nonempty write `[a,b)`, include indices `floor(a/S)` through `floor((b-1)/S)`.
- For each successful truncate to unaligned `e`, include `floor(e/S)`. Retain only pages starting
  below `F`. No EOA changes or gaps. This is the charter set; never enlarge it for engine fixups.

**General replay, separate from `T`.** Start with decoded parent mappings, not base pages. Track
successful writes as mapped versions, keep them mapped through staging, and discard whole suffix
pages on shrink, masking inherited slots even after regrowth. Derive boundary copies from this
model **before** each successful operation ([M2 `prepare_boundary`](../../src/engine/session.cpp)):

- For a size-changing truncate use `min(old EOF, new EOA)`: the new end on shrink, the **old**
  end on growth, even when the target is aligned. Equal sizes require no copy.
- For a nonempty write starting on a later page than the old EOF page, use the old EOF. A write
  touching that boundary handles it in the written page itself.
- At an unaligned boundary with a visible mapping (including a prior write or stage), preserve
  the prefix and zero the suffix in a new dirty version. Do not copy base-only or zero holes.
  For example, with `S=4096` and mapped EOF 100, growing to 4096 or writing at 4096 can copy
  page 0 outside `T`. Test both from independent parents with nonzero pack slack.

Compare child slots and actual slices with replay bytes. Only surviving writes and predicted
boundary versions may supply new mappings; distinguish inherited slots. Correlate each submission
with logical indices and physical `(pack id, offset)` via test instrumentation. Check every payload,
including duplicates and later discards, against the version at submission. Report fixups separately;
they explain general replay, never extra allowance for N1.

Report application bytes, callback bytes by type (including rewrites), and distinct pages. Classify
DRAW as raw, specific non-DRAW types as metadata and DEFAULT as unknown. Partition touched pages by
observed class set: raw only, metadata only, mixed, unknown-bearing and boundary only. Show raw and
metadata memberships separately but count a mixed page once in `T`. Report full page payloads by
partition, not just changed bytes. For each pack of `k` pages separate `k*S`, 64 header bytes and
`4*k` integrity bytes. Count nodes, commits and refs separately by requests and bytes. Report both
submitted and newly stored bytes; deduplication must not hide redundant uploads.

Each fork must issue one ref creation and zero immutable PUTs. For each N1 edit without application
`H5Fflush`, tabulate submitted slices per logical page across **all** pack requests. Require zero
outside `T`, at most one per index in `T`, and total submitted page payload **at most `|T| * S`**.
Include all metadata, no untouched base copy, only changed radix paths, one commit and one ref
advance. A duplicate fails even for identical bytes, spare capacity in the bound or implicit open
or close staging. Never skip or defer a required flush to pass. Record the offending trace if this
fails. In a separate run with intermediate `H5Fflush`, identify superseded and close-trimmed slices
by stage and later event; report extra bytes separately and map only surviving touched versions.
Reconcile all uploads; this run cannot substitute for the strict run.

## 6. Acceptance cases

**N1 — Restart and isolation.** Create a fixed-size dataset with several unfiltered chunks of
1024 four-byte integers. Disable object time tracking on the dataset, write all chunks and attributes
at setup, and close `sec2` cleanly. Use `H5Pset_alignment(p,1,4096)` at creation, no user block,
no persistent free space or cache image. Verify the selected interior chunk is page-aligned and
separate from page 0 and metadata. The external root has no page mappings or mapped EOF slack.

Pin root by id in the writer. Fork `left` and `right`; keep both updates and reader open together
under one name. In each update overwrite just the same existing element in place with a distinct
non-root value. Do not resize, change attributes or request intermediate flushes. Check the trace
for unchanged EOF, no boundary growth, and disjoint submissions: expect raw data staged on flush
and the late superblock page at publish, not page 0 staged twice. Prove the section 5 bound from
requests, not the recipe. Close and publish each writer explicitly. Check both parents and unchanged
root ref.

Read the element before and after through the **same** root handle with `H5Pset_cache(p,0,0,0,0.0)`
before open and page buffering off. Evict any VFD payload cache before rereading (M2 has none).
Require a fresh raw callback and external range read covering the element, not just a cache setting.
While the writer remains alive, run a fresh executable reading the root id with empty HDF5 and VFD
caches. Both must see the original value. Use an independent coordinator with no open store to launch
processes and synchronize by messages, not sleeps. After writer exit launch a fresh verifier for
root by id and both branches by name. Check complete datasets and attributes, exports, base size
and SHA-256. Apply both oracles and the intermediate staging variant above.

**N2 — Reuse in both directions.** Adapt [the M0 recipes](../../tests/test_reuse.cpp) to separate
closed, nonzero `sec2` files with only a root group. At creation use `H5Pset_file_space_strategy`
with `H5F_FSPACE_STRATEGY_FSM_AGGR`, persistence false and threshold 1. Set `H5Pset_meta_block_size`
and `H5Pset_small_data_block_size` to zero for edits. Use four-byte integers, SINGLE and the features
in section 4.

1. Write unlimited `c` with 128 values `0..127`, chunks of 64. Flush, locate the second chunk with
   `H5Dget_chunk_info_by_coord`, create a sentinel group, shrink to 64, create group `g` and its
   attribute `a=4711`, flush. Require a typed metadata write inside the freed chunk range.
2. Create and close `g1`, flush its header, create late-allocated contiguous `d` of 36 integers and
   a sentinel group, delete `g1`, write `1000..1035` and flush. Require raw data at `H5Dget_offset(d)`
   overlapping the earlier `g1` header write. Locate it before deletion via `H5Oget_info3`
   and `H5VLnative_token_to_addr` on a zero-user-block fixture.

Record free markers, both write sequences, types and nonempty byte intersection, not merely a common
page. DEFAULT cannot prove reuse. Repeat with a test-only DICHOTOMY class as negative control.
Check both oracles, sentinel, remaining links, values and attributes. Reread superseded stages by
pack id and offset after publication. Also pin each published SINGLE result as a parent reader.
Save its export and a full pack slice from its committed slot covering `c[0]` or `d[0]`. In a new
native update on that branch change that value, close, approve and publish a child while the parent
stays pinned. Require a changed mapping for that index and the new value on child reopen. Check the
old value through the pin, re-export the parent byte for byte and fetch the original slice again by
saved pack id and offset from storage. Compare all `S` bytes. A superseded private stage is not proof
of preservation of a published mapping.

**N3 — Staging and regrowth.** With the N1 cache settings on a native update, overwrite one element
twice with distinct values and call `H5Fflush(f,H5F_SCOPE_GLOBAL)` on the open file. Require a
successful stage, then an uncached `H5Dread` returning the latest value before close or publication.
Correlate that read's raw callback with a store range fetch covering the staged payload at its recorded
pack id and offset, not a header fetch or a read during staging. Check unchanged branch head and token
after flush and read, and zero ref writes. In a separate run exit after staging without publication;
a fresh process must see the old commit and bytes.

For synthetic byte images use the callback harness and M2 publication only, never native eligibility.
Test mid-page zero fill above EOF, then shrink inside a mapped page and separately inside base bytes.
Discard a nonzero committed mapping and other nonzero base bytes beyond the cut. Check prefix and
zeros after actual regrowth in session, then publish, exit and reopen the published id in a fresh
process, restore EOA and repeat the byte checks.

**N6 — Admission and intent negatives.** Use an M2 commit of logical length zero by id and by branch
(read and UPDATE). Require failed checked open, no `H5Fopen`, attachment, writes, uploads or ref
attempts, refused publication and unchanged head and token. Contrast a closed nonempty HDF5 file.
For a separate UPDATE use a version 3 superblock, latest format bounds at creation and open, no
cache image and no children. Require successful `H5Fstart_swmr_write` and observe the added intent
bit. A rejected start does not exercise the guard. Require `os_close` to veto without caller help,
refused approval and publication even after successful release, zero attachments after cleanup,
unchanged head and token, no ref attempt, then abort and free. Also inject an intent query failure.

| ID | Native requirement | RFC tests | Additional pass conditions |
| --- | --- | --- | --- |
| N1 | R1, R3b, R3c | 1, 4, 14 | Both isolation checks, restart and traffic bounds. Also hold a branch reader over an advance; only a new reader sees it. Duplicate fork and stale writer lose once. |
| N2 | R1, R3c | 1, 14 | Both proven overlaps, neither in control; earlier bytes intact. |
| N3 | R2 | 2, 3 | Native staged read and exit without publication; synthetic shrink and regrowth in session and after process restart. |
| N4 | R3a, R3b | 4, 15 | Cold missing, short and detectably corrupt commit, node, pack and base separately. Fail begin, open or affected read and export without fallback. Check intact controls. A same-size base flip is not detectable in trusted mode: expect the altered byte there and failure with recorded digest and verification on. |
| N5 | R4 | 8 | Read-only probes, allocation ahead of EOF, final growth and shrink, exact limit and one beyond, zero length, undefined and overflow. Bind an actually shortened file at its new size with intact superblock; open must fail. |
| N6 | R4 | 7, 9 | Admission and intent negatives above. FAPL copies, replacement and access plist balance, busy free on each owner alone, serial ordering, wrong name/mode, WEAK/STRONG/DEFAULT override, direct opens and both create variants including stripped flags. Test reopened id and extra reference separately, both close paths and late veto. |
| N7 | R4 | 7, 8, 9 | Sticky, exception, size and prepublication fault gates below; clean positive control advances once only after approval. |

Use a test-only callback harness for exact byte sequences the HDF5 layer filters out.
For N5/N7 isolate final size mismatch in both directions with a successful test-only `set_eoa`
after the last write and truncate, just before saving sizes on driver detachment during a real
checked close. Require a clean close, no sticky error and all other gates satisfied. Record prior
staging separately. Snapshot cumulative immutable upload counts and bytes by kind and conditional
ref attempt counts immediately before `os_decide(t,1)` and again immediately before `os_publish`.
Compare after each call: require refusal, zero additional uploads or ref attempts, unchanged sizes,
head and token. Do not reset counters or mistake earlier flush uploads for publication traffic.

For N7 inject one-shot adapter failures in write, flush and truncate separately, then succeed at
flush and inject a different error. Do not require a poisoned M2 writer to recover. Check the
original callback and sequence even with tracing disabled. Include a callback range failure,
a library rejection before dispatch with caller veto, and both closing faults. Inject pack, node and
commit upload errors and bad receipt length or digest. Test a thrown engine exception before publish
and ambiguity at ref submission. For each prepublication gate require zero ref attempts, unchanged
head **and token**, release as necessary, abort and free. For UNKNOWN require no automatic second attempt and
no destructive cleanup; do not assert an unchanged ref. Isolate hazardous cases in subprocesses; check status,
counts and traces, not merely absence of a crash. RFC 7–9 coverage stops before durable intent.

## 7. Work and evidence order

1. Build optional adapter and installed C consumer. Test registration, ownership, readers and N4–N6
   negatives. Record minimal public callback sequences for blockers.
2. Add writer I/O, teardown and replay. Test gates before enabling publication, then N3 and N7.
3. Run N1–N2. Require clean external Debug builds before full CTest (`OBJSTORE_WITH_HDF5` OFF/ON),
   faults with hooks, smoke without, Valgrind child and descriptor checks with per-process logs.
4. Record revisions, platform, tools, flags, backend, generators, digests, workload, seeds, caches,
   repetitions, commands, logs and replay inputs. Report deviations and contrary evidence in the
   experiment repository. Mark each ID, requirement and RFC case passed, failed or untested.
   Missing evidence or failure blocks success for that scope.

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
