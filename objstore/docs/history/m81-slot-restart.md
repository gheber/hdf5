# M8.1: restart of a loopback slot writer

This is a Linux test fixture, not writable S3 admission. Configure `objstore` with shared HDF5,
the AWS CRT dependencies and `OBJSTORE_WITH_HDF5`, `OBJSTORE_WITH_S3`, `OBJSTORE_ENABLE_TEST_HOOKS`,
`OBJSTORE_LIVE_S3_WRITE` and `OBJSTORE_LIVE_S3_SLOTS` set to `ON`. The last two compile the M7
qualifiers; do not run them. Build `test_native_s3_slots` and run
`ctest --test-dir "$b" -R '^native_s3_slots_' --output-on-failure`. CTest uses only loopback.

`loopback_slots` requires an explicit write opt-in and a nonzero IPv4 loopback port before connecting.
Provisioning conditionally creates `_reserved` once with a fresh namespace ID. Attachment reads and
compares the marker against independent configuration before enabling creates. Neither operation
accepts an expired M7 run prefix (five minutes). M7 still requires exclusive reservation for writes;
its reader cannot retry. The public S3 store and plug-in remain read-only.

The journal namespace includes endpoint, region, bucket and prefix. The lineage is the provisioned ID.
Recovery checks these against the attached backend, not just the journal owner's arguments. The synced,
checksummed journal supplies the branch, exact predecessor and token, operation, frozen record and
ordered staged inventory. The slot backend checks retained predecessor and successor evidence, commit
links and staged size, version and content before recovery. An occupied slot alone is not proof of loss.
`retry_exact` can submit once. A retry that receives 412 remains unknown until `reconcile` proves which
commit won. Only `retire` with a fresh terminal proof may remove the intent.

`tests/native/s3_slot_restart.hpp` keeps the emulator in the parent. A child updates a real closed
HDF5 file and dies by SIGKILL after an ambiguous submission. Each recovery starts a new executable
with a private local journal. The trace checks conditional creates, exact bytes, destination, application
count and no new reservation or rebase. The missing and delayed cases also kill recovery before cleanup.
The lost reply case advances again before inspection. The competing process publishes from the same
predecessor after a dropped request. The separate protocol test races two conditional creates concurrently.
Negative controls include denied and malformed absence, damaged staged data, inconsistent history,
wrong endpoint configuration and wrong marker identity. Damage is injected in emulator memory only.

Assumptions: trusted intact journal and independent configuration, protocol-compliant writers, strongly
consistent storage, immutable retained keys and no prefix reuse. The marker is not authentication.
The emulator supplies atomicity, not evidence of IAM, retention policy or live service behavior. This
covers process loss, not power failure, host loss or disk loss. Scans and staged readback are expensive;
transport deadlines, discovery budgets, policy enforcement and live qualification remain separate work.
