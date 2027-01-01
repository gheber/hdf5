# Offline Banana snapshot qualification

Run this opt-in check from the workspace root with Python 3.10 or later,
`botocore` and `cryptography` installed. It requires the local file
`~/Banana-1_UDAR_NWDF_v2.h5`. The script checks its SHA-256 against `PIN`
before importing a private copy. It never downloads the file.

```sh
build=build/hdf5/release/cfr23-165311
cmake --build "$build" --target h5objstore -j4 &&
python3 worktrees/hdf5/test/cfr23a-171936/objstore/tests/tools/qualify_snapshot.py \
  "$build/h5objstore" build/hdf5/release/cfr23a-171936
```

`manifest.json` lists the fixed path prefix, source digest, tip, total count,
total bytes and ordered keys with their sizes and SHA-256 digests. Keys are
relative to the prefix. A fresh import supplies packs, then nodes, then only
the returned tip. No genesis commit, refs or local bookkeeping are published.
After shutdown the script creates empty local backend directories and copies
only `.meta/token_seq` from the import to let the CLI open the received store.
The limits are 16 objects, 10 MiB each and 32 MiB total.

The client signs path-style requests with botocore and dummy credentials for
`auto/s3`. Both ends use only `127.0.0.1`. The client trusts the temporary
fixture certificate and checks its IP address. The fixture recomputes each
signature independently, including `If-None-Match: *` on each PUT. Each PUT
must succeed and its GET must match before the next PUT. No retries or
redirects are allowed. There is no cloud mode or credential discovery.

`report.json` records success after the limit, conflict, corrupt read,
redirect and invalid signature checks and a full byte comparison of the CLI
export from the received objects. Use a fresh output directory per run;
a failed run does not replace earlier evidence. This tests snapshot transfer,
not history replication, live service compatibility or the CLI's S3 transport.
