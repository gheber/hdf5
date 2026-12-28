# M8.6: native HDF5 updates on retained S3 slots

`os_store_open_s3_slots` is an experimental **loopback-only** attachment for the
native transaction API. It does not change `os_store_open_s3` or the read-only
HDF5 plug-in. It cannot provision a namespace, import a file, or connect to an
Amazon endpoint. Do not set the port to zero to request a live connection.

## Opening and updating a branch

Use the [slot qualification build](m84-transport.md). Initialize every field of
`os_s3_slot_config_t`. Supply the bucket, region, prefix, loopback port, existing
32-character lowercase hexadecimal lineage identity (nonzero) and a private local
journal directory. The prefix must be exactly `experiments/publish/<nanoseconds>`.
Use the provisioned run's decimal Unix timestamp in nanoseconds, with no leading
zero, trailing slash or other suffix. On every attach, including restart, `valid_run`
checks the client's wall clock: `now - 5 minutes <= timestamp <= now`. An older
or future timestamp fails before any request. A new timestamp names a different
namespace and cannot recover the original intent.

The five-minute window limits admission, not the lifetime of an open handle.
Set `max_requests`, `max_retries` and `timeout_ms` explicitly. The client deadline
starts at attachment, and the `_contract` and `_reserved` GETs use the same request
budget as subsequent reads and updates. The service must satisfy the
[storage contract](m83-storage-contract.md). Use a separate journal directory for
each independent client. Keep the directory and binding for restart recovery.

1. Open the store with `os_store_open_s3_slots`. The handle binds the journal;
   do not bind it a second time. Begin an `OS_UPDATE` on an existing branch.
2. Make the HDF5 changes. Close all child handles, then check `os_close`.
   Neither a flush nor a successful close makes changes visible to new readers.
   A failed write cannot be cleared by a later successful flush.
3. Only after all application and close checks pass, approve the transaction
   with `os_decide` and call `os_publish`. Publication requires conditional
   creation of the next branch slot after the immutable objects are verified.
4. Check the publication result. On an unknown outcome, preserve the journal and
   [reconcile the original intent](m81-slot-restart.md) before considering an
   exact retry. Do not restart the edit against a different predecessor.

A reader that selected a snapshot before publication continues to read that
snapshot. A new branch reader can select the new commit. The full scan remains
in use for publication and recovery; the [fast search](m85-discovery.md) is not
a substitute for checking retained history.

## Offline check

From the build directory, build `test_native_s3_slots`, then run
`ctest -R '^native_s3_slots_native$' --output-on-failure`. The fixture provisions
its own branch. It does not use credentials, live buckets or scientific files.
