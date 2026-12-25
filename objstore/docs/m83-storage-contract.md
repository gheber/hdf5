# M8.3: offline storage contract

A fresh slot reader stops at the first definite absence. Deleting a slot can therefore hide a
published suffix. Replacing a dependency can change what a retained slot reads. The fixture
requires exclusive use of a fresh prefix, atomic conditional creation, consistent reads and
permanent retention of the reservation, slots and all dependencies. Versioning alone does not
prevent a delete marker or replacement from changing the current object.

## Two independent checks

* Before provisioning or attaching, `loopback_slots` reads a synthetic `_contract` response.
  It accepts only the exact create-only, retained, no-lifecycle profile for this loopback port,
  region, bucket and prefix. Missing, malformed, unsafe or foreign evidence stops the open
  before any marker request. Provision then creates `_reserved` exclusively; attach verifies
  the existing lineage identity without writing. Restart and race clients repeat the check.
* The emulator does not consult that response to authorize mutations. In slot mode it accepts
  only a single `If-None-Match: *` condition for creation. Under the storage mutex an occupied
  key gives 412. The protected test sends unsigned HTTP directly to the loopback listener,
  not through the guarded writer. It expects 403 for unconditional creation, overwrite,
  replacement with the current ETag and deletion for the marker, packs, nodes, commits and slots.
  It compares stored bytes and tokens and reopens the published HDF5 data through a new client.

`native_s3_slots_protected` exercises these checks. `native_s3_slots_contract` separately runs
`python3 -B tests/tools/test_s3_contract.py`. The offline Python tool generates and checks a
narrow deny policy and supplied evidence; it neither configures storage nor supplies runtime
credentials or authorization to the fixture.

This is not a live policy check. The synthetic response is trusted at open, not authenticated
or monitored for later changes. The emulator does not model administrator actions, lifecycle
execution, replication, version history or external data sources. Neither test proves that a
service preserves history or that other writers follow the publication protocol. M7 qualification
remains separate. Public S3 access stays read-only.
