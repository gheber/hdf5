# M7.6: offline qualification of S3 conditional ref publication

This milestone exercises the conditional-publication half of the charter's writable qualification
against an **emulator on IPv4 loopback**. It does not qualify live S3. The production
[`s3_store_t`](../include/objstore/s3_store.hpp) stays read-only: `put_ref`, `get_ref` and
`put_immutable` still return `unsupported` (`store_s3_writable_read_only` shows that no request reaches
the server). No live AWS endpoint, credentials, signing or TLS are used.

## What exists

| Piece | Where | Status |
| --- | --- | --- |
| Conditional ref exchange (`PUT` with `If-None-Match: *` or `If-Match`, `GET` with `ETag`) | `ref_request` in `src/store/s3_transport.cpp`, compiled only with `OBJSTORE_ENABLE_TEST_HOOKS` | Test-only. Refuses when the transport has a credentials provider, so it cannot sign or reach an AWS endpoint. |
| Emulator | `tests/store/s3_ref_emulator.hpp` | Test-only. In ref mode it serves `GET`/`PUT` of `/bucket/lineage/refs/*`; counts any other method or path, any signed request and any unconditional ref write as a violation. |
| Writable ref store | `tests/store/s3_ref_store.hpp` | Test-only `object_store_t`. Refs go over the CRT client; immutable objects go to a local store, so this does **not** test S3 object upload. |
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
- `run_probe` evaluates the emulator only. It does not enable writes in the public store. The test store takes
  `claim_non_reusable` from the caller. The engine and native layers already refuse a store without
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
2. **ETag non-reuse.** Unverified here: ETags for some upload kinds are derived from content, and the
   `content` mode of the emulator shows what that would mean. Whether a live ETag can recur after the body
   returns to earlier bytes needs a live ABA probe. The design relies on a
   fresh generation in the body, but the RFC also needs the backend to invalidate old tokens, which a
   body ETag does not. A passing sample cannot establish a non-reuse guarantee. S3 `PutObject`
   takes an ETag for `If-Match`, not a version ID. Enabling bucket versioning alone cannot
   satisfy this requirement.
3. **Strong read-after-write and listing independence** on the exact endpoint, region and bucket.
4. **Policy and IAM.** Least-privilege write policy limited to `refs/*`, denying deletes and unconditional
   puts (whether the service offers a policy condition for that is itself unverified here), object lock or versioning
   settings, and retention of superseded objects.
5. **SigV4 signing of conditional PUT**, TLS, retries with the same body, timeouts and request deadlines in
   the production transport (none exist: requests do not retry and have no deadline).
6. **Immutable object upload** with verified receipts on a live endpoint. M7.7a covers loopback only.
7. **Native writable path**: production VFD publication and journal recovery across restart over S3.
   The test store has not been routed through `os_publish`.
8. **Power loss and process-kill** during publish with a remote store.

Writable remote refs stay disabled until these pass on the target backend.

## Reproduce

Same configuration as M7.4 (S3 and HDF5 on, `-DOBJSTORE_ENABLE_TEST_HOOKS=ON`, Debug):

```sh
cmake --build "$b" -j4
ctest --test-dir "$b" -R '^store_s3_(writable_|immutable$)' --output-on-failure
ctest --test-dir "$b" --output-on-failure
```

Without test hooks the writable tests and the loopback `ref_request` implementation are not built.
