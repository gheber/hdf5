# M7.9b.1: modification size and alignment

`--sweep` adds a local modification experiment to the [offline report](m79a-report.md).
Without this flag the seven M7.9a commands and their report format are unchanged.
Use an existing build with HDF5, test hooks and slots enabled, with live read and
smoke OFF and neither live executable present. No AWS credentials or endpoint are
needed. Discovery uses the loopback emulator; the sweep uses the local store.

From the workspace root, after building Release at the path below:

```sh
B=build/hdf5/release/m79b
python3 worktrees/hdf5/feature-object-store-vfd/objstore/bench/offline_report.py \
  --build-dir "$B" --output "$B/m79b1-$(date -u +%Y%m%dT%H%M%SZ)" \
  --sweep --measured 20 --warmup 1
```

The output must not exist. The same trial bounds apply to native trials and to
**each** sweep case: 1–100 measured (default 5), 0–20 warmups (default 1).
The example adds 1,008 sequential child processes. For a quick check use
`--measured 1 --warmup 0`. The runner validates all rows before writing CSVs.
The M7.9b.1 manifest records the matrix, commands, trial labels and file digests;
as in M7.9a, only the final `manifest.json` marks a complete report.

## Workload

For each `OBJSTORE_TEST_MAP` (`fixed`, `hybrid`), run `bench_native_traffic sweep BYTES aligned`
and `bench_native_traffic sweep BYTES shifted` at each of these byte counts:

```text
4 64 512 1024 2048 4096 8192 16384 65536 262144 1048576 4194304
```

Each invocation creates a fresh 6 MiB contiguous dataset of four-byte integers.
One H5Dwrite starts at the first 1 MiB file boundary at or after the dataset
offset, or four bytes later. The page range includes both endpoints of the
written bytes: a 1 MiB write covers 256 aligned or 257 shifted 4 KiB pages.
The native benchmark checks the entire published child and unchanged parent.
`transaction_ns` measures update begin through release, including open, write,
close, decision and publication. It excludes setup, the initial pin and both
verification reads. Warmups do not preserve a process or dataset between trials.

## Reading the results

* `native_sweep_samples.csv` preserves each native row with `stage` (`warmup` or
  `measured`) and one-based `trial` within that stage. The runner checks the
  requested case, address and page geometry, PUT calls and bytes against pack,
  node, commit and ref components, publication, immutable byte bounds, native
  extent constraints and read traffic. All fields except `transaction_ns` must
  match within a case, including warmups.
* `native_sweep.csv` has 48 rows. It retains the stable fields, adds the ratios
  below and reports `samples`, `median_transaction_ns` and `p95_transaction_ns`
  from measured trials only. For even counts the median is the floor of the mean
  of the middle pair. For odd counts it is the middle value. The 95th percentile
  uses sorted one-based rank `ceil(0.95 * samples)`; below 20 it is the maximum.

| Column | Byte ratio |
| --- | --- |
| `transfer_amplification` | `update_put_bytes / logical_bytes` |
| `immutable_storage_amplification` | `created_immutable_bytes / logical_bytes` |
| `update_get_amplification` | `update_get_bytes / logical_bytes` |
| `total_amplification` | `(update_put_bytes + update_get_bytes) / logical_bytes` |
| `post_read_amplification` | `post_get_bytes / post_logical_bytes` |

Transfer includes the ref and all submitted immutable bytes. Storage counts only
new immutable bytes. Total covers the update, not verification. Post-read measures
the full child H5Dread, not the old pin or just the modified range. STAT calls
carry no payload. These are store interface counts, not wire traffic, disk usage
or predictions of S3 latency. No timing threshold determines success.
