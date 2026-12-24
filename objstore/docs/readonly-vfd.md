# Read an object-store commit with stock HDF5 tools

Build `h5objstore` and `objstore_vfd_plugin` from `objstore` against shared HDF5
**2.4.0** (`-DOBJSTORE_WITH_HDF5=ON`). Use `h5dump` and `h5stat` from that same
HDF5 installation. To read Deflate-filtered datasets, build the host HDF5 with
`HDF5_ENABLE_ZLIB_SUPPORT=ON` and check that the tools and plug-in load the same
HDF5 shared library (for example, with `ldd` on Linux). The experimental module
is in the build's `plugins` directory.
Set `HDF5_PLUGIN_PATH` to that directory. The `objstore` driver takes the store
location as its filename and selects an exact, nonzero, lowercase 64-digit hex
commit ID. It does not look up a branch or a latest version.

```sh
b=/absolute/path/to/objstore-build
export HDF5_PLUGIN_PATH="$b/plugins"
work=$(mktemp -d)
store="$work/store"
id=$("$b/h5objstore" import tools/test/testfiles/twithub.h5 "$store") &&
h5dump --vfd-name=objstore --vfd-info="commit=$id" -H "$store" &&
h5dump --vfd-name=objstore --vfd-info="commit=$id" -d /g1/g1.1/dset1.1.1 \
  -s 2,3 -c 2,3 "$store" &&
h5stat --vfd-name=objstore --vfd-info="commit=$id" "$store"
```

For S3, build with `-DOBJSTORE_WITH_S3=ON` and point the tool at an existing
`s3://bucket/prefix` with `--vfd-info="commit=$id;region=us-east-2"` (use the
bucket's region). Ordinary S3 reads use HTTPS and the default AWS CRT credential
chain; the reader needs access to the referenced objects. `;loopback-port=PORT`
selects anonymous HTTP at `127.0.0.1` for tests only. Do not use S3 options for
local paths. See [h5objstore](h5objstore.md) for how to prepare a store.

## Try a page buffer for PAGE files

Stock HDF5 2.4 `h5dump -d` normally traverses the object tree even for a small
selection. If many small metadata reads dominate, try buffering one HDF5 file
page. First run `h5stat -S` on the **original** file. Use this option only for
`H5F_FSPACE_STRATEGY_PAGE`. The buffer size is in bytes: this ATL03 example
assumes `File space page size: 8388608 bytes` (8 MiB), not the native store
page size. Use the build and plugin path above and set `original` to your file.

```sh
original=PAGE8MiB_ATL03.h5
h5stat -S "$original"
store="$(mktemp -d)/atl03"
id=$("$b/h5objstore" import "$original" "$store") &&
h5dump --vfd-name=objstore --vfd-info="commit=$id" --page-buffer-size=8388608 \
  -d /gt1l/heights/h_ph -s 0 -c 100 --format=%.9g "$store"
```

Repeat without `--page-buffer-size` for comparison. The plug-in does not enable
this HDF5 buffer by default. Hits never reach the VFD, but filling whole file
pages can transfer more data. Compare [M7.11 loopback results](verified-page-cache.md#m711-atl03-loopback).

## Reader limits and diagnostics

Use a self-contained image, such as a commit made by `h5objstore import`. The
local reader uses only immutable `commits`, `nodes`, and `packs`; it does not
create directories or a lock file. The plug-in cannot update or create files
and does not support SWMR. Import does not collect HDF5 external files, and the
plug-in does not bundle or resolve them as part of the snapshot. Reads are on
demand, so a header listing does not verify every data page. Use
`--enable-error-stack=2` for diagnostics, including failures during file open.

In C, set the driver and commit string with `H5Pset_driver_by_name` on a file
access property list. You can copy that list with `H5Pcopy`. Keep it for future
opens: `H5Fget_access_plist` does not return the commit string.

Run the offline checks with `ctest --test-dir "$b" -R '^readonly_vfd_'`; the
stock-tool tests are registered only if the matching tools are available. The
S3 test uses only the loopback emulator.
