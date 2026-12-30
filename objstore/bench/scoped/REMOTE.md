# Read an experimental scoped snapshot from S3

Build and run the offline test from the repository root. `BUILD` is an external build directory and `CRT` is the CRT installation:

```sh
build=/path/to/external/build   # BUILD
crt=/path/to/crt-install       # CRT
bash objstore/bench/scoped/remote.sh "$build" "$crt"
```

The script builds the native S3 backend and both CLIs under `$build/remote`.
It uses the local `scoped` writer to create a sparse snapshot beyond 2 GiB
and serves the immutable objects on 127.0.0.1. No AWS access is needed.

```sh
"$build/remote/scoped-remote" --loopback PORT BUCKET REGION LINEAGE ROOT OFFSET LENGTH >slice.bin
"$build/remote/scoped-remote" --aws BUCKET REGION LINEAGE ROOT OFFSET LENGTH >slice.bin
```

`--loopback` uses anonymous HTTP on 127.0.0.1 only. `--aws` uses the native
backend's signed HTTPS requests and credential chain. `LINEAGE` is the key
prefix immediately above `nodes/` and `packs/`, without a trailing slash.
`ROOT` is the 64-digit hexadecimal directory digest printed by `scoped write`,
not a branch or commit. Offset and length are unsigned decimal byte counts.

The reader fetches only the required metadata and sends no pack HEAD. The
verified mapping fixes each pack's exact size. Each ranged GET must return
status 206, a Content-Range that names the requested interval and that exact
total, and a matching Content-Length. The reader also verifies page checksums
before writing the requested bytes to stdout. The slice is buffered
in memory. There is no disk staging, listing, publication, or whole-store audit.
