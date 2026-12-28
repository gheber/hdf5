# M7.6–M7.7b: offline qualification of S3 publication

These tests exercise conditional refs, immutable uploads and native HDF5 publication
against an **emulator on IPv4 loopback**. It does not qualify live S3. The production
[`s3_store_t`](../../include/objstore/s3_store.hpp) stays read-only: `put_ref`, `get_ref` and
`put_immutable` still return `unsupported` (`store_s3_writable_read_only` shows that no request reaches
the server). No live AWS endpoint, credentials, signing or TLS are used.

## What exists

| Piece | Where | Status |
| --- | --- | --- |
| Conditional ref exchange (`PUT` with `If-None-Match: *` or `If-Match`, `GET` with `ETag`) | `ref_request` in `src/store/s3_transport.cpp`, compiled only with `OBJSTORE_ENABLE_TEST_HOOKS` | Test-only. Ordinary AWS connections refuse it. The separate M7.8 option below enables a scoped qualification connection only. |
| Emulator | `tests/store/s3_ref_emulator.hpp` | Test-only. In ref mode it serves `GET`/`PUT` of `/bucket/lineage/refs/*`; counts any other method or path, any signed request and any unconditional ref write as a violation. |
| Writable ref store | `tests/store/s3_ref_store.hpp` | Test-only `object_store_t`. Refs go over the CRT client. M7.6 uses local immutables. M7.7b uses `s3_store_t` for reads and the verified uploader in `tests/store/s3_upload.hpp` for writes. |
| Qualification tests | `tests/store/test_store_s3_writable.cpp` | CTest `store_s3_writable_{create,compete,aba,protocol_counter,protocol_content,protocol_recycle,lost_reply,journal_restart,retry_race,negative,read_only}`. |

Everything on the wire is the real CRT HTTP client from M7. Everything above it is the real ref codec,
`create_ref`, `advance_ref`, `submit_ref` and `read_ref`.

## Outcome mapping used by the test store

One send per transport call, no automatic retry. HTTP 200 with an `ETag` is `ok`. A first-send 412 is `lost`. HTTP 409, 5xx, a
reply that never arrives and an unparsable reply are `unknown`. Malformed requests fail before any send
(`failed_pre_cas`). This follows charter R6.

## Evidence by scenario

| Scenario | Test | What is observed |
| --- | --- | --- |
| Conditional create | `create` | The first create returns ok. A second create returns 412 and the stored bytes and token are unchanged. The server log shows `If-None-Match: *`, no `If-Match`, and an 80-byte body. Readback returns the same body and token as the write reported and as the server holds. Missing ref is `not_found`. Malformed requests send nothing. |
| Competing replacement | `compete` | Two threads send `If-Match` with the same token, six rounds. Exactly one is ok and the other is a definite 412. Readback matches the winner. The incarnation is unchanged and the generation moves. The server applied exactly one of each pair. |
| Stale writer and ABA | `aba` | The raw replay of earlier ref bytes is a backend probe, not a legal publication. With non-reusable (counter) tokens the probe passes all five checks: exclusive create, read-after-write, stale token refused, rewritten bytes get a fresh token, and the pre-rewrite token is refused afterwards. With content-derived tokens (an ETag of the body) the rewritten bytes get the old token back, so the stale writer would win. The probe reports not qualified. |
| Lost reply, applied | `lost_reply` | The server applies and drops the reply. The client reports `unknown`. Readback shows the head and the ancestry walk (`oracle::decide`) proves ok, including after the ref advances to a descendant. A walk bound of 1 gives `unknown`. A blind resend of the landed request gets 412, which is reconciled to ok by readback and not treated as a loss. |
| Lost request, not applied | `lost_reply` | The request is dropped before apply. Readback shows the prior head and token. The verdict is `unknown` and an exact resend of the identical body and token succeeds. |
| HTTP 409 and 503 | `lost_reply` | Both are `unknown`. The server applied nothing and readback is unchanged. |
| Competing writer after a lost request | `lost_reply` | Reconciliation says `lost`. An exact retry then gets 412 and the ref still names the other writer. |
| Branch creation, lost reply | `lost_reply` | Readback by incarnation says ours is ok. A rival create gets 412 and its incarnation differs. Reconciliation writes nothing (`view.writes == 0`). |
| Negative controls | `negative` | A server that ignores `If-Match` fails the stale and ABA checks and lets two writers both report ok. A server that ignores `If-None-Match: *` fails exclusive create. A server with stale reads fails read-after-write. An injected 503 leaves server state unchanged. Each is "not qualified". |

## M7.6b: five additional cases

The three protocol cases freeze a sibling advance at the first head. A competing writer advances the
zero-filled file from 4096 to 8192 bytes and then back to 4096 with a **new child commit**, not by
replaying old ref bytes. All three heads have the same incarnation but distinct generations and bodies.
The tests check the delayed request on the wire, the resulting head and the local commit metadata for
both chains. They do not export a file or exercise a native HDF5 writer.

- `protocol_counter`: fresh counter tokens make the delayed `If-Match` fail with 412. The head stays put.
- `protocol_content`: the three different bodies produce distinct content tokens in this sample. The
  delayed request also loses. This does not undo the exact-byte replay failure in `aba`.
- `protocol_recycle`: the emulator gives the third write the first token despite different bytes.
  It enforces `If-Match` correctly, yet accepts the stale sibling and displaces both later commits from
  the branch. This is a negative control, not an acceptable publication outcome.

Both recovery cases use counter tokens. A fresh executable process opens the local store and journal,
stages one commit, persists the intent, submits the advance, observes `unknown` and exits normally.
The parent keeps the emulator running and waits for successful child exit before scanning the journal.
Only the installed checksum crosses a pipe for test assertions. Recovery gets the operation and frozen
request from disk, not from the writer's memory.

- `journal_restart`: the emulator applies the original and drops the reply. Recovery needs no resend.
- `retry_race`: the emulator disconnects but holds the original. The prior head is still retryable and
  retirement is refused. After `retry_exact` makes a fresh GET, the emulator applies the original just
  before evaluating the identical retry under the same lock. Only the original lands. The retry gets
  412 and the operation stays `unknown`, not `lost`. This is a deterministic ordering, not a timing test.

In both cases another client then publishes a descendant. At walk limit one, `reconcile` cannot prove
success and `retire` refuses cleanup. At two, reconciliation proves success but retains the intent.
`retire` makes its own fresh GET of `lineage/refs/main` to prove success before clearing the intent.
The tests check the checksum, staged entry and local commit before cleanup, an empty scan after reopen,
and no further PUTs to any ref. This covers neither abrupt death
nor power loss, remote immutable storage, or native `os_publish` recovery.

## M7.7a: immutable uploads on loopback

`store_s3_immutable` runs the emulator in a separate mode that refuses refs. The test uses the CRT
`ref_request` hook to PUT encoded packs, nodes and commits with `If-None-Match: *`. A complete 200
(create) or 412 (duplicate) requires a full GET with matching length, bytes and SHA-256 before a
receipt is returned. Corrupt duplicates and ambiguous responses yield no receipt. A new read-only
`s3_store_t` exports the exact commit without a local store. This is not live service qualification.

## M7.7b: native publication and fresh-process readback

`native_s3_publish` keeps one mixed emulator in the parent. A writer process creates an empty
`main` genesis, writes 8,192 signed 32-bit integers through HDF5 and publishes with `os_publish`.
It forks at that commit without uploading any immutable objects, then replaces 73 values starting
at index 3,000 with `-42` on `fork` and publishes again. Each branch has one conditional create
(`If-None-Match: *`) and one update (`If-Match` with the previous token).

After the writer exits, a separate reader opens both branches through the VFD. It checks distinct
commit pins against the heads and verifies every value, including the unchanged `main`. It fetches
refs, commits, nodes and pack ranges from the emulator and sends no PUTs. The writer uses a local
journal, but neither process needs a local base file or immutable object directory.

One Debug run logged 93 writer requests and 152 reader requests, including 57 reader pack range
responses (206). The emulator recorded 9 verified immutable PUTs (74,672 body bytes) and 4 ref PUTs
(320 body bytes), or 74,992 PUT body bytes in total. These are request bodies sent, not unique
storage, HTTP overhead or read traffic. Counts are observations, not performance thresholds.

This discovery test assumes non-reusable counter tokens. A test hook admits `H5Fcreate` only for
an armed update of the empty genesis; ordinary `os_open` still rejects zero EOF. The test does not
qualify public creation, live S3 writes, crash recovery or journal replay.

## M7.8: manual live qualification

Use a separate **disposable** namespace in a regional general purpose bucket. The Linux build needs
shared HDF5 and the AWS CRT. From the workspace root, with those dependencies configured:

```sh
b=build/hdf5/debug/m78a-live-read
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore -B "$b" -DOBJSTORE_WITH_HDF5=ON \
  -DOBJSTORE_WITH_S3=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON -DOBJSTORE_LIVE_S3_WRITE=ON &&
cmake --build "$b" --parallel 3 &&
ctest --test-dir "$b" -R '^native_s3_qualification$' --output-on-failure
```

This CTest uses only loopback, with both content and counter tokens. There is **no CTest for the
live writer**. Only after separate authorization, supply the bucket and region explicitly:

```sh
"$b/qualify_s3_write" --allow-live-s3-write "${BUCKET:?}" "${REGION:?}"
```

The default CRT credential chain must permit conditional PUT and GET (including HEAD) under
`experiments/publish/`. The first request creates `<unix-ns>/_reserved` with `If-None-Match: *`.
Every participant must respect this marker. A collision or uncertain reply stops the run. There is
no listing, cleanup, resume or delete. Retain the printed prefix even on failure. The program uploads
one pack, one node and one parentless commit for an in-memory HDF5 file. Each duplicate must get 412;
both PUT attempts require byte and digest verification by GET. A new process reads by exact commit
with both local directories NULL and verifies the dataset with `H5Dread`.

Only `lineage/refs/etag-probe` receives conditional replacements. The probe races two writes,
checks stale rejection, then intentionally replays the original bytes and tries the old ETag again.
Exit zero means the observations and readbacks are consistent, **not** that publication is safe.
ETag reuse is negative evidence. Even without reuse, the adapter never advertises non-reusable tokens.
An incomplete or unexpected outcome fails the run; no request is retried automatically.

### Live result: writable admission rejected

On 2026-12-22 UTC, the Debug qualifier at `0e2c1393d70` exited zero in `us-east-2`.
The CLI reported bucket versioning `Enabled`. The run reserved and retained
`experiments/publish/1797980045726985879/`. It wrote only the reservation marker, three
synthetic immutable objects and the disposable probe. It did not delete or configure anything.

- The pack (36,964 bytes), node (12,320 bytes) and commit (195 bytes) each passed creation
  and duplicate rejection (412), with byte and digest checks after both attempts.
- A fresh process verified all 8,192 values through `H5Dread` at commit
  `62076f4c3dcf01a4e82049565ebbe84cf863de610494e8e01941f28ddc3fc11c`.
  The public store refused `OS_UPDATE`.
- The probe created the ref, rejected duplicate creation (412), and returned one 200 and
  one 412 for competing replacements. The stale replacement returned 412. After restoring
  the original bytes, S3 returned the original ETag and **accepted the delayed write with
  the original `If-Match` (200)**. Readback verified the result.

No ambiguous response or retry occurred. This was a deliberate byte replay, not a legal
publication. It disproves ETag non-reuse for this case, not the correctness of conditional
comparison. It did not test lost replies, recovery or production publication. The offline
suite passed 246 of 248 tests with no failures; `store_s3_live_smoke` and `store_s3_live_read`
skipped because the live key was unset.

## M7.8d: append-only slot experiment (test only)

This is a **different store**, not admission of the failed ETag design. It uses the
M7.8 transport with an independent allowlist. The only writer must first win a
create-only `_reserved` marker (`M7.8d`) under a fresh `experiments/publish/<unix-ns>/`.
A collision or ambiguous result stops admission. The marker is not a lock against
nonparticipants. Never resume a writer, list, overwrite, or delete in this namespace.
All PUTs (marker, packs, nodes, commits and slots) use only `If-None-Match: *`.
There is no mutable head, version promotion or `If-Match` request.

`tests/store/s3_slot_store.hpp` stores an encoded ref in `lineage/slots/<branch>/<n>`.
Creation targets 1. A read validates each ref starting at 1, stopping at the first
complete `404 NoSuchKey`. This missing GET is the read's linearization point.
The token includes region, bucket, run prefix, branch and canonical slot number,
not the ETag or body. An advance must find the exact expected token in the chain
and competes only for its successor, even if a later slot was already observed.
Only the successful conditional creation advances the branch. A complete first-send
412 loses; ambiguous sends (including 409) remain unknown. There are no implicit
retries. Neither a failed GET nor corrupt data is an end marker. A missing expected
slot or regression below history already observed by this adapter fails closed.

**Required assumptions:** strong read-after-write consistency, atomic conditional
create, an initially empty exclusive prefix and permanent retention. Exclude deletes,
delete markers, lifecycle expiry, replacement, replication, rollback and all external
writers. With these assumptions, induction from slot 1 gives a contiguous immutable
prefix and unique tokens even for identical bytes. Without them a fresh reader cannot
distinguish a deleted slot from the end of history. The marker cannot detect preexisting
unmarked objects. Reads and advance checks cost linear GETs and storage grows forever.
The endpoint must return a definite missing-key error (on S3 this can require
`s3:ListBucket` permission even though no LIST is sent). A 403 is not absence.

Build explicitly on Linux using the dependencies above. Only loopback tests enter CTest:

```sh
b=build/hdf5/debug/m78a-live-read
cmake -S worktrees/hdf5/feature-object-store-vfd/objstore -B "$b" -DOBJSTORE_WITH_HDF5=ON \
  -DOBJSTORE_WITH_S3=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON -DOBJSTORE_LIVE_S3_WRITE=ON \
  -DOBJSTORE_LIVE_S3_SLOTS=ON &&
cmake --build "$b" --parallel 3 &&
ctest --test-dir "$b" -R '^native_s3_slots_' --output-on-failure
```

The manual program has **no default write**. Only after separate authorization and
with the assumptions above, the distinct runtime opt-in is:

```sh
"$b/qualify_s3_slots" --allow-live-s3-slots "${BUCKET:?}" "${REGION:?}"
```

The shared M7.7b fixture publishes `main`, forks it and closes two native HDF5 updates
pinned to the same fork generation. Native calls are serialized. Only after a complete
successful PUT of `fork/2` does the adapter suppress the first acknowledgement. The
writer observes `OS_UNKNOWN`, detaches to the private local journal and the other
transaction loses on that same slot. After writer teardown a fresh process opens the
marker for reading only, verifies all 8,192 values on both branches, reconciles the
journal and retires resolved intents without a remote write. The local journal is
under the external build directory; use a private durable local filesystem. Preserve
the printed paths on failure. Recovery must start within the transport's five-minute
freshness window. Remote objects, including losing uploads, remain in place.

The loopback protocol control also races two simultaneous raw slot requests, tests
byte replay under content ETags and injects missing or corrupt history and transport
errors. These controls do not run against live S3. This is not evidence of live
semantics, crash or power-loss durability, public file creation or production writer
support. The raw ETag adapter still fails admission and the public S3 store remains
read-only.

### M7.8d live result: append-only publication and recovery passed

On 2026-12-22 UTC, the Debug build based on `7682af5a568` ran the slot qualifier
once in `us-east-2` (exit 0). The CLI reported versioning `Enabled` for
`gheber-hdf5-objstore-test`. The run reserved and retained
`experiments/publish/1797980844724749545/`. It used only create-only PUTs for the
marker, synthetic objects and slots. There were no deletes or bucket changes.

- S3 returned 200 for `fork/2`. The adapter suppressed that acknowledgement for
  `d600f4e6be4cb401a61825a1952de7d8`, so publication returned `OS_UNKNOWN`.
  The second contender, `6a2d970b1d7383e93faf574651222e50`, received the expected
  412 and returned `OS_LOST`.
- A fresh process verified 8,192 values per branch. The `main` pin was
  `aec52ac53c39f7dbbb91f47433bbb53fb381ff22d7cbbd2b7770e0edff525383`.
  The `fork` pin was `21407b118b5b99043fe2388f7deb2ab0753a8bdfbc33f4453d377fc2e6448d53`.
  Recovery proved one win and one loss and retired the journal without a remote write.
- Full offline CTest: 249 passed, 0 failed, 2 skipped out of 251. All three slot
  controls passed. `store_s3_live_smoke` and `store_s3_live_read` skipped with the
  live key unset.

This was a serialized conflict and an injected acknowledgement loss after a known
success, not simultaneous live PUTs, a network failure or a crash. Versioning does
not enforce the exclusivity or retention assumptions above. Live qualification stays
opt-in. No production admission gate changed; the public S3 store remains read-only.

## Operational restrictions

Do not restore old ref bytes or promote a previous object version in place. Restore logical content by
publishing a new descendant. Do not delete and recreate a ref or reuse its namespace. If history must
be rebuilt, fence old writers and retries and use a new isolated lineage and journal binding. Exclude
refs and required immutable objects (including pending journal dependencies) from lifecycle expiration,
rollback and removal. Prohibit out-of-band writers, including copy, replication and administrative tools
that can replace refs outside the protocol. These are requirements, not policies tested here. They do
not replace the backend guarantee of non-reusable tokens or relax any writable admission check.

## Design notes

- The emulator is deliberately independent from the client: it parses raw HTTP and holds state under one
  mutex. Its own record of what it applied (`applied` in the log) is the oracle for "did the write land".
- `run_probe` evaluates the emulator only. It does not enable writes in the public store. The loopback test store takes
  `claim_non_reusable` from the emulator scenario only. The engine and native layers already refuse a store without
  `writable_refs` and `non_reusable_tokens`.
- Faults target the next PUT. The delayed PUT is logged when evaluated, not when received.
- `any_status` in the transport lets a ref exchange report non-2xx statuses and error bodies. The
  read path keeps its strict status checks.

## What this does and does not show

Emulator evidence (this milestone):

- The client sends the right conditional headers and maps 200, 412, 409, 5xx and no reply correctly.
- The reconciliation logic reaches ok, lost or unknown from readback and ancestry alone.
- The qualification probe detects four specific defects and one real token hazard (content tokens).

**Not** evidence about a live service. The emulator has these properties because it is told to. These stay
open gates for any real bucket:

1. **S3 conditional write semantics.** Documented behaviour of `If-None-Match: *` and `If-Match` on `PutObject`
   for the target service and bucket type, including status codes for concurrent conditional writes
   (S3 can return 409 for a conflicting concurrent request, which this design treats as `unknown`).
2. **ETag non-reuse.** M7.8 observed reuse on live S3. The design relies on a
   fresh generation in the body, but the RFC also needs the backend to invalidate old tokens, which a
   body ETag does not. A passing sample cannot establish a non-reuse guarantee. S3 `PutObject`
   takes an ETag for `If-Match`, not a version ID. Enabling bucket versioning alone cannot
   satisfy this requirement.
3. **Strong read-after-write and listing independence** on the exact endpoint, region and bucket.
4. **Policy and IAM.** Restrict conditional ref writes to `refs/*` and create-only uploads to packs,
   nodes and commits. Verify enforcement against deletes and unconditional PUTs, object lock or versioning
   settings, and retention of superseded objects.
5. **SigV4 signing of conditional PUT**, TLS, retries with the same body, timeouts and request deadlines in
   the production transport (none exist: requests do not retry and have no deadline).
6. **Immutable object upload** in production. M7.8 verified live receipts with the test adapter only.
7. **Native writable path**: production VFD publication and journal recovery across restart over S3.
   M7.7b exercises `os_publish` with a test adapter, not production writes or recovery.
8. **Power loss and process-kill** during publish with a remote store.

Writable remote refs stay disabled until these pass on the target backend.

## Reproduce

From the workspace root, use the existing Debug build of `objstore` with `OBJSTORE_WITH_HDF5`,
`OBJSTORE_WITH_S3` and `OBJSTORE_ENABLE_TEST_HOOKS` set to `ON`:

```sh
b=build/hdf5/debug/m76b
cmake --build "$b" -j4 &&
  ctest --test-dir "$b" -V -R '^native_s3_publish$' &&
  ctest --test-dir "$b" -j4 --output-on-failure
```

Without test hooks the writable tests and the loopback `ref_request` implementation are not built.
