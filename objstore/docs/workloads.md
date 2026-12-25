# Workload suite: offline synthetic comparison, ATL03 child edit, and store replay

`objstore/bench/workloads.py` runs deterministic read and lineage checks through `h5objstore`, the
read-only `objstore` VFD plug-in (`libh5fd_objstore.so`), and stock HDF5 2.4.0 `h5dump`, writing
per-operation timing and VFD reader statistics to JSON Lines (`results.jsonl`). Keep all generated
fixtures, local stores, journals, and reports in an external build directory outside any git working
tree.

## Prerequisites

- Python 3.10+ with `h5py` and `numpy` (required when generating synthetic `.h5` fixtures or
  inspecting a local ATL03 `.h5` file; remote read-only replay with `--no-sec2` uses only the Python
  standard library).
- `h5objstore` and `plugins/libh5fd_objstore.so` built against shared HDF5 2.4.0.
- `h5dump` from shared HDF5 2.4.0 built with `HDF5_ENABLE_ZLIB_SUPPORT=ON`, and its library
  directory supplied via `--ld-library-path` (or `LD_LIBRARY_PATH`).
- ATL03 runs require the standalone `workload_child` helper (`workload_child STORE PARENT_HEX JOURNAL`).
  Pass `--workload-child` or install it next to `h5objstore`.

Run from the repository root. Set these paths to your external builds and choose a fresh output directory:

```sh
OBJ=/path/to/objstore/build
H5=/path/to/hdf5/build/bin
OUT=/path/to/external/results
python3 -B -m unittest objstore.bench.workloads
```

## 1. Offline synthetic suite (contiguous vs compressed chunked)

Generates two deterministic HDF5 files in `<output>/fixtures/` containing identical values in a
`512 x 512` little-endian `int32` dataset `/data` (`((row * 131 + col * 17) % 512) - 256`,
`track_times=False`):

- `contiguous.h5`: contiguous layout (1 MiB payload).
- `compressed_chunked.h5`: `64 x 64` chunks with shuffle and gzip/deflate level 4.

Each file is imported into its own local store under `<output>/stores/<fixture>` with
`h5objstore import`. Three selection patterns run against every fixture:

1. `tile_2d`: `-d /data -s 48,48 -c 32,32` (2D tile crossing `64 x 64` chunk boundaries).
2. `row_band`: `-d /data -s 200,0 -c 4,512` (full-width horizontal band across all column chunks).
3. `strided_grid`: `-d /data -s 7,11 -S 64,64 -c 8,8 -k 2,2` (strided `2 x 2` blocks across the
   full domain).

Every selection is read with `h5dump --vfd-name=objstore` under `HDF5_OBJSTORE_STATS=1` using the
default policy `validation=reuse;cache_bytes=8388608;locality=adaptive;concurrency=2`, compared
against an independent `h5dump --filedriver=sec2` read of the source `.h5` file, and cross-checked
between `contiguous` and `compressed_chunked`.

```sh
python3 objstore/bench/workloads.py \
  --output "$OUT"/synthetic \
  --h5objstore "$OBJ/h5objstore" \
  --plugin-dir "$OBJ/plugins" \
  --h5dump "$H5/h5dump" \
  --ld-library-path "$H5"
```

Outputs written under `--output`:

- `fixtures/contiguous.h5` and `fixtures/compressed_chunked.h5`
- `stores/contiguous/` and `stores/compressed_chunked/`
- `results.jsonl`: one JSON object per import, `sec2` read, helper invocation, and `objstore` read,
  including `elapsed_ns`, `elapsed_s`, `vfd_info`, `output_sha256`, `verified`, and the 20-field
  `HDF5_OBJSTORE_STATS=1` dictionary (`stats`).
- `manifest.json`: replayable fixture map (`uri`, `commit`, `selections`, and expected output
  digests).

## 2. Optional ATL03 import and child-commit verification

Supply `--atl03 FILE` (any HDF5 file with a 1D `float32` dataset `/gt1l/heights/h_ph` of at least
two elements) and `--workload-child BIN` (add `--skip-synthetic` to run ATL03 alone):

```sh
python3 objstore/bench/workloads.py \
  --output "$OUT"/atl03-local \
  --h5objstore "$OBJ/h5objstore" \
  --plugin-dir "$OBJ/plugins" \
  --h5dump "$H5/h5dump" \
  --ld-library-path "$H5" \
  --atl03 /path/to/ATL03.h5 \
  --workload-child "$OBJ/workload_child"
```

The runner:

1. Imports the ATL03 file into `<output>/stores/atl03` (`PARENT_HEX`) and verifies `near_head`
   (starting at index 0) and distant selections (`distant_tail`, plus `distant_strided` when length
   is at least 400) against `h5dump --filedriver=sec2` on the original file (normalizing the header
   filename and runtime `DIMENSION_LIST` object-reference tokens).
2. Invokes `workload_child STORE PARENT_HEX JOURNAL` with a disjoint private journal directory
   `<output>/journals/atl03_child` (`0700`) and captures `CHILD_HEX`.
3. Re-reads `PARENT_HEX` after the edit and verifies every selection still matches the `sec2`
   baseline.
4. Reads `CHILD_HEX` and verifies `/gt1l/heights/h_ph[0]` equals `-123.25`, adjacent elements
   `1..k-1` match the parent and `sec2`, and distant selections match the inherited parent data.
   Both near dumps must contain exactly the requested `-c` count, regardless of line wrapping.

For `H5F_FSPACE_STRATEGY_PAGE` ATL03 files (such as 8 MiB paged files), pass
`--page-buffer-size 8388608` to enable HDF5's file page buffer above the VFD. This option applies only
to ATL03 object store reads, including replay. Synthetic reads never use it.

## 3. Read-only replay against existing local or S3 stores

`--replay MANIFEST` performs read-only `h5dump --vfd-name=objstore` queries against existing local
store directories or `s3://bucket/prefix` stores without running `h5objstore` or modifying any
store. By default it passes:

```text
validation=reuse;cache_bytes=8388608;locality=adaptive;concurrency=2
```

after `commit=<hex>` (and appends `region=<region>` for `s3://` URIs).

Every replay selection needs a local `sec2` reference or an `expected_sha256` digest.
With `--no-sec2`, use the generated manifest and retain all selection digests when changing
store URIs. ATL03 entries without explicit selections require the actual `dataset_length`.
The minimal example below works only because the runner can regenerate synthetic references:

```json
{
  "fixtures": {
    "contiguous": {
      "uri": "s3://example-bucket/workloads/contiguous",
      "commit": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
    },
    "compressed_chunked": {
      "uri": "s3://example-bucket/workloads/compressed_chunked",
      "commit": "fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210"
    }
  }
}
```

Replay a local manifest offline:

```sh
python3 objstore/bench/workloads.py \
  --replay "$OUT"/synthetic/manifest.json \
  --output "$OUT"/synthetic-replay \
  --plugin-dir "$OBJ/plugins" \
  --h5dump "$H5/h5dump" \
  --ld-library-path "$H5"
```

Replay against read-only S3 stores (uses the AWS CRT default credential chain; never pass
credentials on the command line or in URLs):

```sh
python3 objstore/bench/workloads.py \
  --replay /path/to/s3-manifest.json \
  --output "$OUT"/s3-replay \
  --plugin-dir "$OBJ/plugins" \
  --h5dump "$H5/h5dump" \
  --ld-library-path "$H5" \
  --region us-east-2
```

Replay writes `results.jsonl` (including `http_head`, `http_get`, `http_body_bytes`, and `http_peak`
on S3 reads) and `replay_summary.json` in `--output`.
