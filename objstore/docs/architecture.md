# Object store VFD architecture

The object store virtual file driver (VFD) presents a versioned HDF5 byte
stream, not one object per HDF5 dataset or chunk. HDF5 still owns its file
format, metadata and filters. The VFD is an experimental companion build
against the public HDF5 interface; its store format is not stable.

## Layers

- The [transactional VFD](transactional-vfd.md) adapts HDF5 calls to a byte session. It can
  open a pinned commit or branch and stage a local update. The separate
  [read-only plug-in](readonly-vfd.md) lets stock HDF5 tools open an exact
  commit on a local filesystem or S3.
- The [byte engine](storage-engine.md) runs without HDF5. It resolves byte
  offsets through a page map, stages edits in new packs and copies only the
  affected paths in the map. Reads in a writer session see its pending edits;
  other sessions stay on their pinned commits. An unmapped byte comes from the
  optional external base below `base_limit` and is zero otherwise, up to
  logical end of file. A failed mapped read is an error, not a hole.
- The store interface supplies immutable object reads and writes, ranged
  reads, and conditional branch updates where the backend supports them.
  [`h5objstore`](h5objstore.md) imports and exports self-contained images by
  commit ID; [Onion import](onion-compatibility.md) is a separate path that can
  retain bindings to external files.

## Store format

| Key | Contents |
| --- | --- |
| `commits/<id>` | Logical end of file, page size, radix root and height, parent commit and optional external bindings. The parent records history; reads do not replay it. |
| `nodes/<id>` | A 256-way radix tree keyed by logical page number. Internal slots point to children; leaf slots map pages to a pack or external sidecar and a byte offset. The hybrid policy can also store an aligned run of 256 consecutive 4 KiB pages as a 1 MiB extent in a level-one slot. |
| `packs/<id>` | A 64-byte header, consecutive page payloads, then a CRC-32C checksum per page. |
| `refs/<branch>` | A mutable pointer to the current commit. Readers resolve it when opening the session, not on each read. |

Immutable object IDs are the SHA-256 of the encoded bytes. Conventional nodes
use dense or bitmap encodings. The `X` compact leaf is an alternate encoding
for native pack pages: each occupied slot records a dictionary index and a
physical page ordinal. Each dictionary entry carries a pack ID, page size,
page count and its complete page checksum table. The writer uses a conventional
leaf if the metadata is incomplete or the dictionary would exceed the node
size limit.

After verifying the leaf digest, a reader can fetch just the mapped payload
range. It checks pack length and fetched page checksums against the dictionary
without reading the physical pack header or trailer. This is not whole-pack
verification; full pack reads still verify the object digest. Conventional
ranges use the physical metadata instead. See the [wire format](store-format.md)
and the [compact leaf read contract](store-format.md#compact-leaf-read-contract-experimental-extension).

## Example: one byte changed

Start `main` at commit A, which pins a 12 KiB base and uses 4 KiB pages. A
writer changes byte 4,196 (page 1, offset 100). It preserves the rest of page 1
and stages that page in a new one-page pack. The `X` leaf maps logical page 1
to dictionary entry 0, pack ordinal 0. The payload starts at byte 64 of the
pack. Pages 0 and 2 remain unmapped and still read from the base. After `main`
moves to commit B, a fresh branch reader sees the edit; a reader pinned to A
sees the original byte. Neither reader needs to walk the parent chain.

## Publication and limits

For a transactional update, flush only stages data. The caller must complete checked
close (`os_close`), approve it (`os_decide`), then call `os_publish`. The engine
stages the immutable graph and records the exact conditional update and object
receipts in a durable, caller-owned local journal before sending the request.
A local branch advance compares the token captured at open; branch creation
requires absence. If a competing writer wins, there is no automatic merge or
rebase. If delivery is unknown, reconciliation reads the head and walks a
bounded history without writing; an explicit exact retry can only resubmit the
original request. See [publication and recovery](publication-recovery.md).

The public [S3 store](history/m7-s3.md) is read-only and opens exact commits.
`h5objstore import` can create immutable S3 objects and sends the requested
commit last; it publishes no branch. The separate [slot experiment](history/m87-live-slots.md)
uses append-only publication slots; public transactional VFD slot attachment is loopback
only, not a supported live S3 writer.

The public transactional API opens existing images; it does not support `H5Fcreate`.
There is no garbage collection or pack compaction. The CLI caps imports at
16 GiB and does not collect files referenced by HDF5 external links or storage.
See the [engine limits](storage-engine.md#11-limits),
[plug-in limits](readonly-vfd.md#reader-limits-and-diagnostics) and
[CLI limits](h5objstore.md).
