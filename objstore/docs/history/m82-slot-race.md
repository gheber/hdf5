# M8.2: concurrent loopback slot writers

This is an offline Linux test fixture, not writable S3 admission. Configure `objstore` with shared
HDF5, the AWS CRT dependencies and `OBJSTORE_WITH_HDF5`, `OBJSTORE_WITH_S3`,
`OBJSTORE_ENABLE_TEST_HOOKS`, `OBJSTORE_LIVE_S3_WRITE` and `OBJSTORE_LIVE_S3_SLOTS` set to `ON`.
The last two compile the M7 qualifiers; do not run them. Build `test_native_s3_slots` and run
`ctest --test-dir "$b" -R '^native_s3_slots_' --output-on-failure`. CTest uses only IPv4 loopback
with no AWS credentials or signed requests.

`native_s3_slots_race` and `native_s3_slots_race_lost_reply` reuse `tests/native/s3_slot_restart.hpp`
and `tests/native/s3_slots.cpp`. The parent owns `s3_ref_emulator_t`, provisions `_reserved` once
with a fresh namespace ID, and publishes genesis (`main/1`) and an initial closed HDF5 dataset
(`main/2`). Two separate `exec` writer processes then attach to that provisioned namespace with
distinct private locked journals, open `"main"` from the same predecessor commit (`main/2`), write
distinct closed HDF5 hyperslab changes (`-42` and `-99`), pass `os_close` and `os_decide`, upload
their distinct staged graphs, persist durable intents, and submit conditional `If-None-Match: *`
creates to `lineage/slots/main/3`.

To overlap the contending conditional creates deterministically without sleeps, the emulator arms a
bounded rendezvous gate on `lineage/slots/main/3` (`15 s` ceiling). The gate holds the first parsed
`PUT` after receiving its body and before mutating stored objects, confirms that slot `3` is still
absent when the second contender's `PUT` arrives, and releases both requests together so the server
mutex linearizes one winner (`200`) and one conflict (`412`). In `native_s3_slots_race` the live
handles observe one `OS_OK` (`OS_PUBLISHED`) and one `OS_LOST` (`OS_DEFEATED`). In
`native_s3_slots_race_lost_reply` the emulator drops the winning `200` response after applying slot
`3`, so the winner observes `OS_UNKNOWN` (`OS_UNRESOLVED`) and detaches while the contender still
observes `OS_LOST`.

Both stored commits retain `main/2` as their parent. Neither contender retries automatically,
rebases onto the sibling commit, or attempts `lineage/slots/main/4`. Two fresh `exec` recovery
processes independently reconcile and retire the losing and winning journals (`lost` and `ok`) with
`retry_exact` refused and zero remote `PUT` requests. A separate fresh `exec` reader then verifies
the winning closed HDF5 dataset both through branch slot discovery (`OS_BRANCH`) and through the
public read-only S3 entry point (`os_store_open_s3` with `OS_COMMIT`), and confirms that the pinned
predecessor commit (`main/2`) still reads its original values.

Scope and assumptions match M8.1: no production code changes, no writable public S3 store or VFD
plug-in, and no live S3 traffic. Conditional create exclusivity, read-after-write consistency and
permanent slot retention come from the in-memory loopback emulator, not from live S3 service
behavior, IAM, bucket policy or retention rules. This fixture covers two protocol-compliant writer
processes with intact private local journals on one host; host or disk loss, untrusted writers,
transport deadline enforcement, discovery budgets and live qualification remain separate work.
