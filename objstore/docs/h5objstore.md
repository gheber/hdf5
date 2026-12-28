# h5objstore: copy an HDF5 file by commit ID

Use a closed, self-contained regular HDF5 file. Keep it unchanged during import.
The tool copies all file bytes, including user blocks, compressed data and
trailing bytes. It opens the input and the staged export read-only with the
HDF5 sec2 driver and checks that each closes successfully before publication.
This does not validate every dataset or collect external files. Import reads
the same file descriptor under a shared lock and checks identity, size,
modification time and status change time. The lock is advisory. Export rejects
commits with external base or `onion_v1` bindings without reading those objects.

The import limit is **16 GiB (17,179,869,184 bytes)**, including sparse holes.
Larger files fail before staging. Each 8 MiB flush fits in one pack (128 pages
of 64 KiB plus the header and checksums). At the limit, the publication needs
at most 2,048 packs, 1,024 leaf nodes, four intermediate nodes, one root node
and one commit. That is 3,078 of the journal's 4,096 distinct objects. Genesis
is a separate publication.

**Save the 64-digit hexadecimal commit ID** printed on success with the store
location. There is no destination branch, ref or latest-version lookup.

To list the commit IDs that a store holds, including those with no ref, see
[`list_commits.py`](tools.md#list-commits).

## Build and run offline

From the repository root, use Linux, CMake 3.20 or later, C and C++23 compilers,
OpenSSL development files and the baseline shared HDF5 C installation. For S3,
include the AWS CRT `aws-c-s3` CMake package and its dependencies. For local
use only, set `OBJSTORE_WITH_S3=OFF` and omit the CRT prefix. Neither test hooks
nor any `OBJSTORE_LIVE_*` option is required. Use a fresh external build directory.

```sh
b=/path/to/build/h5objstore
cmake -S objstore -B "$b" -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_WITH_S3=ON \
  -DCMAKE_PREFIX_PATH="/path/to/hdf5-install;/path/to/aws-crt-install"
cmake --build "$b" --target h5objstore -j3 &&
ctest --test-dir "$b" -R h5objstore --no-tests=error --output-on-failure

work=$(mktemp -d)
file=tools/test/testfiles/twithub.h5
id=$("$b/h5objstore" import "$file" "$work/store") &&
printf '%s\n' "$id" &&
"$b/h5objstore" export "$work/store" "$id" "$work/local.h5" &&
cmp "$file" "$work/local.h5"
```

CTest needs Python 3.7 or later (standard library only). With S3 enabled it also
starts a temporary emulator and passes `--region us-east-1 --loopback-port PORT`
to both commands. This test mode uses anonymous HTTP only at `127.0.0.1`.

## AWS S3 (writes real objects and can incur charges)

Use the same `b`, `work` and `file` as above. Substitute an existing bucket,
a dedicated nonempty prefix without a trailing slash, and the bucket's region.
Use only the AWS CRT default credential provider chain, for example an assigned
role. Never put credentials in commands or URLs. No AWS CLI is needed.

```sh
store=s3://your-bucket/experiment/images
region=us-east-1
id=$("$b/h5objstore" import "$file" "$store" --region "$region") &&
printf '%s\n' "$id" &&
"$b/h5objstore" export "$store" "$id" "$work/aws.h5" --region "$region" &&
cmp "$file" "$work/aws.h5"
```

Export reads via HTTPS (HEAD and GET; `s3:GetObject`). Import additionally
needs `s3:PutObject`. The CLI alone creates immutable objects with
`If-None-Match: *`, reads each back even on a 412, and sends the requested
commit last. It does not enable writes through the public S3 store or VFD.
Failed imports can leave objects behind.

Allow temporary space (`TMPDIR`) for the entire staged store plus journal and
metadata, in addition to the destination. Allow time for full-file I/O and
S3 uploads and verification reads. Import reads the next piece of the file while it stages the
current one. For S3 it keeps up to 8 objects in flight, each with its verification read, and
sends the requested commit only after all other objects are verified. There is
no CLI deadline or resume option. Export needs space for the whole image in
an existing writable output directory with hard link support. It never replaces
an existing path.
