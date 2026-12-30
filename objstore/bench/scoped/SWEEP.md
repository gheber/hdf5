# Offline cache and read-ahead sweep

Build the plugin as in [H5.md](H5.md). From the repository root, with `build`, `hdf5` and `snap` set to explicit paths (`snap` holds `roots.json` and the `original` and `paged` lineages):

```sh
src=objstore/bench/scoped
python3 -B "$src/sweep.py" --reference local --fail-fast \
    --plugin "$build/plugin" --hdf5-prefix "$hdf5" --snapshots "$snap"
```

The defaults depend on the original lane layout, so pass `--plugin`, `--hdf5-prefix`, `--snapshots` and, for saved references, `--saved` explicitly. The runner reads `roots.json` under `--snapshots` and serves `original/lineage` and `paged/lineage` on 127.0.0.1. Use `--snapshots DIR`, `--plugin DIR`, `--hdf5-prefix DIR` and `--source original=PATH --source paged=PATH` for other installations. Each source must match its snapshot. The default sources are in the home directory. `--reference saved` reads existing ROS3 outputs from the `--saved` directory, not S3. Those outputs, the plugin and the HDF5 tools must come from the same ROS3-enabled HDF5 prefix; otherwise a library mismatch (`s2n_errno`) can occur. `auto` tries saved outputs first. Use a fresh `--out DIR` outside the repository. Run `--report DIR/results.jsonl` for the median table. Inspect failures before interpreting any table; only successful comparisons contribute.

Each tool starts with empty reader caches. The default `--windows 0,16,64,256,1024,4096` is in KiB. `--cache-mib 4` and `--meta-kib 256` are the defaults for the payload and mapping caches. Both are fixed for one invocation. Each run records both settings and checks them against every plugin close. The summary groups by both capacities as well as layout, workload and window. The server counts requests and response body bytes independently. Every run must have zero HEAD requests, match these counters and match the reference output after filename normalization. The first100 workload also checks populated data selections. Loopback time includes process startup and local server work. It is not an estimate of S3 latency.

To isolate cache effects with read-ahead off, run the four combinations in separate directories under a fresh `out` path. Each invocation covers both layouts and all four workloads.

```sh
out=$(mktemp -d "$snap/cache-XXXXXXXX")
for meta in 256 8192; do
    for payload in 4 128; do
        python3 -B "$src/sweep.py" --reference local --windows 0 --fail-fast \
            --plugin "$build/plugin" --hdf5-prefix "$hdf5" --snapshots "$snap" \
            --meta-kib "$meta" --cache-mib "$payload" --out "$out/m$meta-c$payload" || exit 1
    done
done
```

## Adaptive read-ahead

Use `--adaptive` instead of `--windows` for one adaptive run per layout, workload and repeat. This leaves the default fixed sweep unchanged.

```sh
out=$(mktemp -d "$snap/adaptive-XXXXXXXX")
python3 -B "$src/sweep.py" --adaptive --reference local --fail-fast --plugin "$build/plugin" --hdf5-prefix "$hdf5" --snapshots "$snap" --out "$out/m256-c4"
python3 -B "$src/sweep.py" --adaptive --reference local --fail-fast --plugin "$build/plugin" --hdf5-prefix "$hdf5" --snapshots "$snap" --meta-kib 8192 --cache-mib 128 --out "$out/m8192-c128"
```

Set `SCOPED_ADAPTIVE=1` in the driver (default `0`); a nonzero fixed window conflicts. The synchronous extension uses the same verified bounds and fallback as fixed read-ahead. The window includes demand. It starts at four pages (16 KiB) and doubles after first use of half a window of predictions in the current stream, up to 64 pages (256 KiB). A load that evicts unused predictions clears reuse credit and halves the window once, down to two pages. The payload cache capacity caps all these sizes. Changes from feedback apply to subsequent loads. A read must start on the previous final page or the next page to continue the stream. A jump or root change resets the window and credit before planning. Older physical cache entries still require the usual geometry, checksum identity and tail checks. They can serve demand but cannot earn growth credit in the new stream.

The sweep groups by `adaptive` as well as fixed `window_kib` (zero in adaptive mode). `spec_pages` counts extra 4 KiB pages transferred successfully, even if later discarded. `spec_hits` counts the first demand use of each prediction. `spec_evictions` counts unused predictions removed by capacity pressure, not those left at close. `spec_fallbacks` counts failed widened requests retried at demand size. `window_grows`, `window_shrinks` and `window_resets` count policy changes; a reset can leave the size unchanged. `peak_window_kib` and `final_window_kib` describe the controller, not measured range lengths. Compare both GETs and transferred bytes against demand at matching cache sizes. A larger cache delays eviction feedback, and sparse reads can transfer extra bytes without saving requests.

## Reader options

* `SCOPED_WINDOW_KIB` is zero for demand only or a power of two from 4 through 4096. A demand run is never split to fit the window. The reader can extend it forward up to the window size, including demand. It stops at a cached page, hole, physical discontinuity, pack change, child boundary or EOF. No extra mapping lookup is needed. A failed extended request falls back to demand only. The reader checks page CRCs and final padding before cache admission.
* `SCOPED_CACHE_MIB` sets payload capacity from 4 through 128 MiB. Do not combine it with `cache_pages` in the driver configuration.
* `SCOPED_META_KIB` sets the mapping cache from 0 (disabled) through 65536 KiB. Do not combine it with `meta_bytes` in the driver configuration. The reader charges directories and children by encoded size. The bound does not include decoded object overhead or the per-root integrity checks that survive eviction.
* `SCOPED_STATS=1` prints JSON with a `SCOPED_STATS ` prefix on stderr at close. `window_kib`, `cache_mib` (payload) and `meta_kib` (mapping) report the settings. `meta_cache_bytes` preserves the exact capacity for `meta_bytes` values that are not whole KiB. `metadata_gets`, `pack_heads` and `range_gets` count reader operations (`pack_heads` is zero over S3, where the range reply confirms the pack size), not transport retries. `metadata_bytes` and `payload_bytes` count successful response bodies, excluding headers. Their sum is transferred bytes. `useful_bytes` counts logical bytes returned to HDF5, including repeated reads and holes, not unique bytes or application output. `page_hits` and `page_misses` count mapped 4 KiB pages on demand, not speculative pages. One range can serve many misses. Metadata GETs count metadata cache misses on successful reads.
