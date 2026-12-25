# M8.4: transport limits for offline slot clients

`loopback_slots` applies three settings from `live_write_config_t` to each new client.
They do not change the public read-only S3 path or the manual live qualifiers.

| Setting | Default | Scope |
| --- | ---: | --- |
| `max_requests` | 4096 | Total HTTP attempts, including retries and failed connection acquisitions |
| `max_retries` | 2 | Additional attempts for each eligible GET; zero disables retries |
| `timeout_ms` | 60000 | One monotonic deadline starting before client setup, including idle time |

A zero request count or timeout rejects the open without traffic. The client shares its
count and deadline across [admission](m83-storage-contract.md), slot discovery, object
access, publication and recovery. Neither a new operation nor a retry resets them.
Separate clients have separate budgets, even for the same prefix.

For example, attaching and reading a branch with three slots takes six requests without
retries: `_contract`, `_reserved`, slots 1 through 3 and the probe for slot 4. With a
budget of six, one extra attempt leaves no request for that last probe. Discovery must
fail with an I/O error rather than return slot 3 as the head. Only a definite absence
can end the scan. A failed scan before publication prevents the conditional PUT.

## Retries and deadlines

Only GET responses with status 408, 429, 500, 502, 503 or 504 trigger an immediate
retry. There is no backoff. The transport does not retry HEAD, PUT or a connection
failure without a status. A missing reply to a slot PUT leaves publication uncertain:
closing the connection does not undo a possible write. Keep the journal intent. If
recovery cannot read the evidence, it cannot authorize an exact retry or retirement.
An explicit `retry_exact` after reconciliation is distinct from a transport retry.

The deadline limits connection acquisition and active streams. TCP setup uses the
smaller of 10 seconds and `timeout_ms`. A late acquisition returns its connection to
the pool. On stream timeout the client closes the exclusive HTTP/1.1 connection and
waits for stream destruction before releasing callback state or the upload buffer.
Results after the deadline are discarded. This is not a hard bound on return time:
callback cleanup, scheduling and connection manager shutdown can take additional time.

## Offline verification

In a Linux HDF5 build with S3 and test hooks, enable `OBJSTORE_LIVE_S3_WRITE` and
`OBJSTORE_LIVE_S3_SLOTS` to register the test target. Run from the build directory:

```sh
cmake --build . -j4 --target test_native_s3_slots
ctest -R '^native_s3_slots_' --output-on-failure
```

`native_s3_slots_budget` uses the loopback emulator to count requests, inject 503
responses and stall GET and PUT replies. It checks the journal after an uncertain
publication and reads the data back after explicit recovery. These tests require no
AWS credentials and do not establish live service timing or retry behavior.
