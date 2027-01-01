# Object store VFD architecture

The virtual file driver (VFD) versions a **file byte stream**. HDF5 still decides
how to encode datasets, chunks, filters and metadata. A chunk can span several
engine pages, and unrelated HDF5 structures can share a page. Neither a chunk
nor a dataset has its own store key. This is an experimental companion build
against the public HDF5 interface; the store format is not stable.

## Layers

| Component | Responsibility |
| --- | --- |
| [Transactional VFD](transactional-vfd.md) | Translate HDF5 file operations into byte operations and require checked close and a caller decision before publication. The separate [read-only plug-in](readonly-vfd.md) opens exact commits for stock tools. |
| [Engine API](../include/objstore/engine.hpp) and [session](../src/engine/session.cpp) | Pin one snapshot, enforce address bounds, resolve reads, keep private edits and stage pages. The engine works without HDF5. |
| [Radix map](../src/engine/radix.cpp) | Locate logical pages, validate mappings and build a new root without changing the pinned root. |
| [Store I/O](../include/objstore/store_io.hpp) | Encode and verify objects. The backend supplies immutable objects, byte ranges, external bindings and, where supported, conditional branch updates. |
| [Publication journal](publication-recovery.md) | Retain the exact conditional request and object receipts locally so a caller can investigate uncertain delivery. |

## Store format

Start at a branch name or directly at a commit ID. Each immutable ID is the
SHA-256 digest of the encoded object. Only the branch pointer moves.

| Key | What a reader gets |
| --- | --- |
| `refs/<branch>` | The tip commit at open. A writer also saves the ref token. |
| `commits/<id>` | Logical file length, page geometry, map format, root and height, optional external bindings and history. The parent is not a read dependency. |
| `nodes/<id>` | A directory, leaf or dense root. The map translates a logical page number to a physical location. |
| `packs/<id>` | A 64-byte header, full pages in physical order, then one four-byte CRC-32C per page. |

The default writer uses fixed pages and a 256-way radix tree. Genesis defaults
to 4 KiB pages. A 16 MiB pack target is a batching limit, not an allocation
unit. `hybrid` can represent a contiguous group as an extent. `scoped` and
`scoped_adaptive` store checksums for mapped pages instead of copying a whole
pack checksum table into each compact leaf. See the [writer compatibility rules](storage-engine.md#scoped-creation-and-updates)
and [wire format](store-format.md).

## Example: one byte changed

Suppose `main` points to A, an empty map over a 12 KiB external base. Use the
default engine policy. These are byte operations, not instructions to patch
an HDF5 structure directly.

1. Open a branch reader and writer at A. Each starts with end of allocation
   (EOA) zero. Set both EOAs to the file length, 12,288 bytes. This does not
   change the end of file (EOF).
2. Write one byte at offset 4,196. Division by 4,096 gives logical page 1,
   byte 100. The writer reads the original page from the base, patches it and
   keeps the full dirty page. Only the writer sees the edit.
3. Flush. The one-page pack occupies `64 + 4096 + 4 = 4164` bytes. Logical
   page 1 now has a private staged mapping to physical ordinal 0. The changed
   byte is at pack offset `64 + 0 * 4096 + 100 = 164`. `main` still names A.
4. Publish with EOA equal to EOF. The engine writes a compact leaf and commit B
   with parent A, journals the request and conditionally advances `main` using
   the saved token. A competing advance can defeat this last step.
5. After success, a new branch reader pins B. Set its EOA before reading.
   The verified leaf supplies the pack length information and checksum. A cold
   read checks the pack length and the full page CRC before returning byte 100.
   Pages 0 and 2 still come from the base. The original reader still sees A.

An absent mapping can mean base data below `base_limit` or zeros. A failed
mapped read means an error, never permission to try the base. For a worked
shrink and regrowth across two packs, see the [engine trace](storage-engine.md#8-reference-trace-t1).

## Publication and limits

At the VFD boundary, flush is not approval. Complete `os_close`, approve with
`os_decide`, then call `os_publish`. There is no automatic merge or rebase.
If delivery is unknown, reconcile before considering an exact retry. See
[transactions](transactions.md) for the caller protocol and [publication and recovery](publication-recovery.md)
for the journal rules.

The public transactional API opens existing images, not `H5Fcreate`. Public
[S3 reads](history/m7-s3.md) pin exact commits. [`h5objstore`](h5objstore.md)
can import immutable objects to S3, sending the requested commit last without
publishing a branch. [Onion import](onion-compatibility.md) can retain external
bindings. The [slot experiment](history/m87-live-slots.md) supports only
loopback attachment through the public transactional VFD.

There is no garbage collection or pack compaction. See [engine limits](storage-engine.md#11-limits),
[reader diagnostics](readonly-vfd.md#reader-limits-and-diagnostics) and [CLI limits](h5objstore.md).
For tuning, distinguish [performance options](performance.md) from [measured benchmark results](benchmark-results.md).
