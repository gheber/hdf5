# M8.8: optional immutable readback for the experimental S3 slot writer

`live_write_config_t::immutable_readback` selects how `s3_slot_store_t::put_immutable`
confirms an upload. It is per writer. It changes nothing for refs, slots, reads,
recovery, or `os_store_open_s3`.

| Value | PUT 200 | PUT 412 |
| --- | --- | --- |
| `immutable_readback_t::full` (default) | GET, compare every byte and digest | same |
| `immutable_readback_t::trust_200` | no GET, if the reply is well formed and has an ETag | GET and verify |
| `immutable_readback_t::trust_200_and_412` | no GET, as above | no GET |

## Example

```cpp
m7_s3::live_write_config_t run{"bucket", "us-east-2", "experiments/publish/<ns>", true};
run.immutable_readback = m7_s3::immutable_readback_t::trust_200;
auto store = m7_s3::s3_slot_store_t::open(run);
```

## What never changes

Every mode first checks the caller's ID against the local SHA-256 of the bytes, rejects
empty data, and sends the create-only PUT (`If-None-Match: *`) exactly once. A PUT is never
replayed. Status other than 200 or 412, a transport failure, a bad Content-Length, or a
non-empty 200 body fails the upload. A trusted 200 also needs a non-empty ETag. The receipt
size and digest come from the local bytes. Publication still needs the existing slot checks;
recovery (`accepts_recovery`) still reads and compares each staged object. An enumeration
value outside the three above makes `open` and `loopback` fail before any request.

## Weaker semantics

A receipt in a trusted mode means "the server acknowledged the PUT", not "the stored bytes
were read and compared". A faulty proxy, bucket replication, or an earlier writer can leave
different bytes under a content-addressed key; the full mode finds this at write time, the
trusted modes find it only when the object is read (readers still verify content) or when
recovery reads it.

- `trust_200`: a 200 to a create-only PUT means this request created the object. This relies
  on S3 strong consistency and on the object not being altered afterwards. A reused object
  (412) is still read back, so a corrupt or truncated earlier object is never accepted.
- `trust_200_and_412`: a 412 only proves that some object exists under the key. The receipt
  then claims `created == false` for bytes that were not read. Use it only on fresh test
  prefixes that only this experiment writes, where a prior object can only come from this
  writer's own verified upload or retry. Do not use it on shared or reused prefixes.

This is consistent with the receipt contract (`put_receipt_t` has the digest computed locally
and `created` from the status), but the backend no longer proves the stored content.
Qualification (`qualify_s3_slots`) and the default are unchanged: full verification.

## Offline check

`ctest -R '^native_s3_slots_readback$' --output-on-failure` runs `s3_slot_readback.hpp`
against the loopback emulator. It asserts exact PUT and GET counts for creation and reuse in
each mode, a local ID mismatch with no request, a 503 with one PUT and no GET, damaged stored
bytes accepted only by `trust_200_and_412`, and an invalid enum value with zero requests.

## Optional overlap of sibling node checks

`live_write_config_t::concurrent_sibling_heads` (default `false`) is an experiment for the
same slot writer. It lets the engine verify the metadata of two newly uploaded sibling nodes
together instead of one after the other. It is per writer and off unless the caller sets it.

```cpp
m7_s3::live_write_config_t run{"bucket", "us-east-2", "experiments/publish/<ns>", true};
run.concurrent_sibling_heads = true; // needs allow_write and full readback, see below
auto store = m7_s3::s3_slot_store_t::open(run);
```

Scope and safety:

- The flag takes effect only when `allow_write` is true and `immutable_readback` is
  `immutable_readback_t::full`. With a read-only writer, `trust_200` or `trust_200_and_412`,
  the flag is ignored and every check stays serial. No error is reported.
- Each node is still uploaded and read back in full, one PUT at a time, as in the default
  mode. Only the later ledger verification of exactly two sibling nodes under one parent can
  overlap. A third sibling, or any other case, is recorded serially.
- If either check fails, publication fails, and no parent node, commit or slot is written
  after it. The failure is recorded in the staged ledger as in serial mode.
- The engine also keeps the checks serial when an installed HTTP sink callback is not
  declared safe for worker threads.
- Other stores keep the default `object_store_t::concurrent_sibling_heads() == false`. Refs,
  slots, reads and recovery do not change.
- This page makes no claim about speed. Whether overlap helps on a real bucket has not been
  measured here. Keep the default for anything but an experiment.

Offline check: `ctest -R '^store_s3_sibling_heads_' --output-on-failure` runs
`test_store_s3_sibling_heads` against the loopback emulator. It covers the serial control, a
rendezvous that sees both checks in flight, a 503 on either sibling, and a third leaf that
stays serial.
