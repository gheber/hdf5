# Scoped page checksums

This experiment stores a page's CRC-32C beside its logical mapping. A range read can check the data without fetching the pack's checksum table. It uses the existing local store and pack codec, but its directory and child nodes are **not production objstore nodes**. Use a separate store. For the remote range reader and its offline loopback test, see [REMOTE.md](REMOTE.md).

## Build and check

Run `bash run.sh EXTERNAL_CODEC_BUILD_DIR` from this directory, or from the repository root with an external build directory of your choice:

```bash
build=/path/to/external/build/codec   # outside the repository
bash objstore/bench/scoped/run.sh "$build"
```

Supply a writable external build directory with a matching `libobjstore_store.a`. The script uses `g++ -std=c++23 -O2`, OpenSSL (`-lcrypto`), zlib (`-lz`) and Python 3 with assertions enabled. It leaves `scoped` and `qualify` in that directory. It removes its unique scratch directory, including intermediate objects and test stores, on exit.

Both builds must succeed before `test.py` runs. The Python test reopens the store in a new process for each command and checks bytes, old roots and invalid requests. Then `qualify` runs deterministic edits against a byte model and checks splits, sibling reuse, eviction, corruption, injected failures and retries. Its large tree test maps one page per 4 MiB region through 14 GiB, checks lazy reads and path reuse across a directory boundary, and exercises a sparse extension to the maximum EOF. It does not write 14 GiB of payload. A separate sparse test grows the tree one level at a time, audits distinct packs in different directories, then shrinks back to each previous root and checks that discarded regions read as zero after regrowth. To run `qualify` separately, pass a path that does **not** exist; it creates the directory and leaves the store there.

## Use the CLI

```bash
store=$(mktemp -d "$build/example.XXXXXXXX")
root=$(printf 'abc' | "$build/scoped" "$store" write - 4096)
next=$("$build/scoped" "$store" truncate "$root" 8192)
last=$("$build/scoped" "$store" punch "$next" 4097 1)
"$build/scoped" "$store" read "$last" 4096 3 > "$store/result"  # a, NUL, c
"$build/scoped" "$store" verify "$last"
```

Arguments are `STORE COMMAND ROOT` followed by unsigned decimal byte positions or counts. `write OFFSET` consumes binary stdin. `truncate SIZE` sets the length. `punch OFFSET LENGTH` clears bytes up to EOF without changing length. Each mutation accepts `-` for an empty parent and prints a 64-digit hexadecimal root on stdout. Save the root: there is no mutable head or commit object. The writer stores packs first, then writes each new node before its parent, ending with the root. A failed update can leave unreferenced objects but does not replace the parent.

`read OFFSET LENGTH` writes raw bytes to stdout. The entire range must fit; a zero-length read at EOF is valid. `verify` audits the snapshot and writes no data to stdout. Diagnostics and CLI counters go to stderr.

## Version 1 wire layout

Integers are unsigned little-endian with no implicit padding. IDs are 32 raw SHA-256 bytes in digest order. Each node ends with a `u32` CRC-32C of all preceding bytes. Its ID hashes the complete node including that trailer. Both headers begin with four ASCII magic bytes, `version:u16=1`, `page_log2:u8=12` and a final `u8` as specified below.

| Object | Fields in wire order |
| --- | --- |
| Directory (`SCDR`, 64-byte header) | Common prefix with final byte `level`, absolute clipped `eof:u64`, `count:u32`, `first:u32` in leaves, 40 zero bytes. Then `count` entries of 44 bytes each. |
| Directory entry | `first:u32`, `width:u32` in leaves, `kind:u32` (1 dense, 2 sparse, 3 hole, 4 directory), child ID (zero for a hole). |
| Child (`SCCH`, 32-byte header) | Common prefix with final byte equal to kind, then six `u32` values: first leaf, width, valid page count, dictionary count, record count, zero. Dictionary precedes records. |
| Dictionary entry (36 bytes) | Pack ID and physical page count (`u32`), once per pack in first-use order. |
| Dense record (8 bytes) | One-based dictionary index (`u16`), zero-based physical ordinal (`u16`), full page CRC-32C (`u32`). All fields zero for a hole. |
| Sparse record (10 bytes) | Zero-based child slot (`u16`) followed by a mapped dense record. Slots strictly increase. |

A pack has a 64-byte header, up to 4,096 consecutive 4 KiB pages (16 MiB payload), then one `u32` checksum per physical page. The writer packs dirty pages in logical order. Reads check node hashes and CRCs, check each ranged reply against the pack size implied by the mapping (the S3 reader sends no pack HEAD and requires 206 with the exact Content-Range total) and combine adjacent misses with consecutive ordinals in the same pack. They check each fetched page against its child record. `verify` reads each referenced pack in full, checks its SHA-256 and physical checksums, and compares the mappings to the data. This includes checking physical pages no longer mapped in the snapshot.

## Sparse representation, splits and limits

A leaf spans 256 pages (1 MiB). Directory entries cover the file in order without gaps or overlap. A final child may extend past EOF; only pages through the last partial page are valid. Bytes past EOF in that page must be zero. Before extending the file, the writer checks an inherited partial page against the parent EOF, even for a write far beyond that page. A full page replacement or clear needs no parent payload. Extension and gaps read as zero. Shrinking discards data even if the file later grows. Whole cleared pages become holes; partial edits preserve unaffected bytes. Writing zeros explicitly can still allocate a page. An empty write does not extend the file.

The writer combines empty leaf ranges into directory holes without enumerating the gap. For a nonempty child with `V` valid pages, `M` mapped pages and `D` distinct packs, the encoded size is `32 + 36*D + min(8*V, 10*M) + 4` bytes. Sparse wins only when `10*M < 8*V`; dense wins ties. Missing sparse slots read as zero.

New regions start at four aligned leaves. If a child exceeds `k_max_node_bytes`, the writer halves its width recursively, from four to two to one, rebuilding each half's dictionary. It preserves existing subdivisions while smaller children remain and reuses unchanged children with the same valid page count. It does not repack old data to make a child fit. Even with a different pack per page, one leaf fits: at most `32 + 256*(36+8) + 4` bytes.

## Immutable directory tree

The root starts at leaf zero and uses the smallest level that covers EOF. Level 0 spans 256 leaves (256 MiB). Levels 1, 2 and 3 span 64 GiB, 16 TiB and 4 PiB respectively. The byte ceiling remains `(2^32 - 1) * 1 MiB`. Small snapshots still have one directory and use the original zero values for level and first. This is an experimental layout, not a migration path for older large flat directories.

Each directory starts at an aligned absolute leaf and ends at the smaller of the snapshot EOF and its window end. Level 0 contains only data children and holes. Higher levels link to consecutive windows one level down, with the final link clipped to the number of leaves through EOF. Adjacent empty windows form one hole. An all-hole snapshot needs only the root. The empty snapshot has no entries. Even if every leaf splits or alternates with a hole, each node has at most 256 entries, below the wire limit of 278.

A read fetches only intersecting paths. The reader checks each node against its SHA-256 ID and validates the CRC, length, level, alignment and coverage. It also checks the link against the target's first leaf, level and exact byte end, including on cache hits. A cold mapped read at 14 GiB needs the root, one bottom directory and one child before payload I/O. `verify` traverses all paths with fresh metadata, including branches skipped by range reads.

Updates copy the affected paths and reuse untouched directory IDs without fetching those subtrees. Clipping EOF locally keeps full siblings stable when the file grows. When growth adds a level, a full, unchanged, nonempty former root can become the first directory link. A partially filled window must be rebuilt if its local EOF changes. Shrinking can remove levels; later extension cannot restore discarded mappings. For a large dense file, call `writer_t::commit` repeatedly with consecutive `op_t::w` blocks (for example 16 MiB), passing the returned root as the next parent. The CLI equivalent is a separate `write ROOT OFFSET` per block. Neither method needs a buffer the size of the snapshot; a single write still buffers its entire input.

The default reader caches 256 KiB of metadata by encoded size and 1,024 pages. These are not process memory limits: conflict tracking survives eviction, and the CLI buffers write input and read results in memory.

## Interpret the metrics

`io.{pack,node,commit}.*` counts immutable store operations, not disk traffic or elapsed time. `put_calls` and `put_bytes` count attempts; `created` and `created_bytes` count only new objects. `get_calls`, `range_calls` and `stat_calls` count requests. `get_bytes` and `range_bytes` count successful transfers. Nodes include both directory and children. `verify.packs`, `verify.pages` and `verify.bytes` measure distinct reachable packs, their physical pages and total encoded pack bytes, not logical file length.

`qualify` reports aggregate counters on stdout. `commits`, `splits` and `reused` describe the edit workload; `ranges` and `bytes` count model comparisons. Corruption and fault counts describe exercised rejection and recovery cases. Evictions measure cache pressure. `deep_packs` and `deep_pages` describe the audited snapshot. Store totals also include verification and fault tests, so they are not the cost of the edits alone.
