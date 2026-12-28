# objperf: paired reads and local versioned writes

`objperf` is a standalone CLI. The default mode reads one fixed-size integer or float
dataset selection from two sources, one after the other, and compares the bytes.

Each repeat opens source A and B in alternating order (A first on even repeats), reads the
selection, closes, then compares the buffers. Timers cover only the open (`H5Fopen`, `H5Dopen2`,
dataset metadata) and the `H5Dread` calls, reported apart. Close, comparison and printing are not
timed. Logical throughput is selected bytes divided by read time. The selection is `--blocks`
hyperslabs of `--rows` rows of dimension 0, starting at `--start`, spaced `--stride` rows apart
(default contiguous). Any HDF5 error, or any shape or byte difference, makes the exit code 1.

## Build

```sh
P=<workspace>/build/objstore/release/feature/object-store-vfd/hdf5-prefix
O=<workspace>/build/objstore/release/objperf-120000
cmake -S objstore -B $O/native -DCMAKE_BUILD_TYPE=Release -DHDF5_ROOT=$P \
  -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_WITH_S3=OFF -DOBJSTORE_ENABLE_TEST_HOOKS=OFF
cmake --build $O/native --target objstore_vfd -j4
g++ -std=c++23 -O2 -Wall -Wextra -I$P/include -Iobjstore/include \
  objstore/tools/objperf.cpp objstore/tools/objperf_write.cpp -o $O/objperf \
  -L$O/native -L$P/lib -Wl,-rpath,$O/native:$P/lib \
  -lobjstore_vfd -lobjstore_engine -lhdf5 -lobjstore_store -lcrypto -pthread
```

## Write locally

```sh
$O/objperf --mode=write --store=$O/run1 --elements=1048576 --updates=3 --update-elements=1024
```

Put `--mode=write` first. The example shows the numeric defaults. The parent must exist.
The command creates a new local directory exclusively, refuses even an empty existing directory,
and leaves it in place on success or failure. Keep the external base, store and journal together.
No remote backend or plugin is needed for writes.

An empty sec2 base seeds `main`. Version 0 writes `/data` through the native driver as a
one-dimensional array of little-endian unsigned 32-bit integers, initially equal to their indices.
Each update writes a contiguous range of `--update-elements` values, starting at zero and
advancing by that width modulo the number of valid starts. Version v sets index i to i + v
modulo 2^32. The width must be positive and smaller than the dataset (maximum 16,777,216
elements). Zero updates writes only version 0.

Each version reports its distinct commit ID and logical bytes. `write_ms` covers `H5Dwrite`
only. `publication_ms` starts immediately afterwards and covers handle closure, final file close,
approval and `os_publish`, including deferred writes. Setup and verification are not timed.
After the last publication the tool reopens every dataset version by exact commit ID through the
cached reader (`os_begin_read_cached` with `verify=1` and 256 pages, see
[verified page cache](verified-page-cache.md)) and checks the shape, type and all elements,
including unchanged ranges. Writers do not use the cache. A failure returns nonzero.

## Paired reads

Sources: `--a-vfd`/`--b-vfd` is `sec2`, `ros3` (anonymous access, `--region`) or `objstore`.
`--*-file` is the path or URL. For `objstore`, `--*-info` is the VFD string `commit=ID;options`,
and `HDF5_PLUGIN_PATH` must name the directory with `libh5fd_objstore.so`.
Other options: `--repeats` (default 3), `--max-bytes` (selection limit, default 64 MiB), `--label`.

```sh
HDF5_PLUGIN_PATH=<plugins> $O/objperf --dataset=/gt1l/heights/h_ph --rows=100 --blocks=4 --stride=1000 \
  --a-label=ros3 --a-vfd=ros3 --a-file=https://BUCKET.s3.us-east-2.amazonaws.com/KEY.h5 \
  --b-label=objstore --b-vfd=objstore --b-file=https://BUCKET.s3.us-east-2.amazonaws.com/KEY.h5os \
  --b-info='commit=ID;region=us-east-2;...'
```
