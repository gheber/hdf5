# objperf: paired read benchmark

`objstore/tools/objperf.cpp` is a standalone CLI. It reads one fixed-size integer or float
dataset selection from two sources, one after the other, and compares the bytes. It uses only the
public HDF5 C API. It is not part of `h5perf` or of the CMake project.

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
mkdir -p $O && g++ -std=c++23 -O2 -Wall -Wextra -I$P/include objstore/tools/objperf.cpp \
  -o $O/objperf -L$P/lib -Wl,-rpath,$P/lib -lhdf5
```

## Run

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
