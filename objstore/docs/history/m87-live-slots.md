# M8.7: native slot publication on Amazon S3

One authorized experimental run exited 0. This was **not a protected deployment**.
Four additional preflight calls confirmed the region and checked versioning, but
bucket policy and lifecycle both returned `AccessDenied`. Retention and write
protection were not established. No live crash or writer race was tested.

## Reproduction and scope

Use the [slot build](m84-transport.md) and build `test_native_s3_slots` and
`qualify_s3_slots`. Run `test_native_s3_slots m87` for loopback only. The build
and 15/15 offline tests passed after fixing the wrong-key case. Both discovery
paths now require the full AWS `NoSuchKey` response to name the requested key,
including the run prefix. A mismatched key cannot end the scan.

The manual invocation was `qualify_s3_slots --allow-live-s3-m87 gheber-hdf5-objstore-test us-east-2`.
It requires separate authorization, writes a fresh prefix and retains it. The
public native attachment remains loopback-only. This run retained
`experiments/publish/1798215291881156167`. The log is `m87-live-1798215237643.log`.
One limit of 2,048 HTTP dispatches covered reservation through read-only reopen.

## Observations

Checked close left `main` at `958e84688f77`; publication before approval was
refused. Explicit approval and publication advanced it to `001868377308`.
A reader pinned before publication still read all 8,192 original values. A fresh
reader and a read-only reopen each verified 8,192 edited values. Recovery
reconciled all three intents without retrying writes and retired them locally.

* 377 calls: 13 PUT (12 HTTP 200, one 412) and 364 reads (182 HEAD 200,
  65 GET 200, 103 GET 206, 14 GET 404). No other statuses were counted.
* Request bodies: 74,917 bytes. Responses: 335,569 bytes (2xx), 5,267 bytes (4xx).
* Elapsed: 16.974 s. Time to first byte: median 39.20 ms, p95 63.17 ms.

HTTP 412 means an existing key prevented creation under `If-None-Match: *`.
The aggregate log does not identify the key. A slot 412 would lose publication;
all three publications succeeded. Immutable reuse requires a full GET with
matching length, bytes and SHA-256. The 412 alone does not prove equality.

At assumed S3 Standard rates of $0.005 per 1,000 PUTs and $0.0004 per 1,000
reads, counting all statuses gives $0.000065 + $0.0001456 = **$0.0002106**.
Pricing the four preflight calls as reads adds $0.0000016 (381 calls,
**$0.0002122** total). These are request estimates, not actual billing. They
exclude storage and data transfer.
