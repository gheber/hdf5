# Object store format and local backend reference

This is the current reference for the experimental object formats, the
`object_store_t` contract, the local directory backend and the typed integrity
checks under `objstore/`. The [next experimental format](#next-experimental-format-subtree-local-checksums)
section describes version 3 and 4 reads and opt-in writes.
The original milestone-era text is archived as
[archived store format design](history/store-format.md) and is not maintained.

Authoritative sources:
[`format.hpp`](../include/objstore/format.hpp) and
[`format.cpp`](../src/store/format.cpp) (byte codecs),
[`object_store.hpp`](../include/objstore/object_store.hpp) (store contract),
[`store_io.hpp`](../include/objstore/store_io.hpp) and
[`store_io.cpp`](../src/store/store_io.cpp) (typed reads and writes),
[`local_store.cpp`](../src/store/local_store.cpp) (POSIX backend). When this
document and the code differ, the code is correct.

All formats are experimental. No wire compatibility is promised between
prototype revisions. See [Compatibility](#compatibility).

Related guides: [architecture](architecture.md), [byte engine](storage-engine.md),
[Onion import](onion-compatibility.md), [publication and recovery](publication-recovery.md),
[S3 backend](history/m7-s3.md).

## Contents

1. [Model and conventions](#model-and-conventions)
2. [Constants and size ceilings](#constants-and-size-ceilings)
3. [Names and identifiers](#names-and-identifiers)
4. [Object encodings](#object-encodings): [pack](#pack), [node](#node), [compact leaf](#compact-leaf-encoding), [commit](#commit), [ref](#ref)
5. [Store interface](#store-interface)
6. [Local directory backend](#local-directory-backend)
7. [Typed I/O and verification](#typed-io-and-verification)
8. [Compact leaf read contract](#compact-leaf-read-contract-experimental-extension)
9. [Next experimental format: subtree-local checksums](#next-experimental-format-subtree-local-checksums)
10. [Compatibility](#compatibility)
11. [Tests and build switches](#tests-and-build-switches)
12. [References](#references)

---

## Model and conventions

A lineage holds four kinds of key:

| Key | Mutability | Contents |
| --- | --- | --- |
| `packs/<id>` | immutable | 64-byte header, page payloads, one CRC-32C per page |
| `nodes/<id>` | immutable | one radix node or a scoped dense root |
| `commits/<id>` | immutable | EOF, geometry, radix root, parent, optional base and Onion bindings |
| `refs/<branch>` | mutable, conditional | 80-byte branch head `(tip commit, generation, incarnation)` |

External base files (and Onion sidecars) are not lineage objects. They are
addressed by a store-relative key outside the lineage and are read-only.

Conventions that apply to every encoding:

- All integers are little-endian. Identifiers inside records are raw bytes.
- `<id>` is the 64-character lowercase hexadecimal SHA-256 of the complete
  encoded object. Uppercase hexadecimal is rejected.
- CRC-32C is Castagnoli (reflected polynomial `0x82F63B78`, initial value and
  final XOR `0xFFFFFFFF`). The check value of ASCII `123456789` is `0xE3069283`.
  A CRC detects accidental damage only. SHA-256 is computed with OpenSSL EVP.
- Every object record starts with an eight-byte magic string and a `uint16`
  version at offset 8. The private `.meta` records of the local backend carry a
  magic string but no version. Reserved bytes are written as zero and must be
  zero on input.
- 128-bit identifiers (`op_id`, generation, incarnation) come from `RAND_bytes`.
  An all-zero value is reserved and is never minted or accepted.

---

## Constants and size ceilings

Defined in `format.hpp`.

| Constant | Value |
| --- | --- |
| Page size `S` | `2^page_log2`, `page_log2` in `5..16` (32 B to 64 KiB) |
| Pack payload ceiling | 256 MiB (`k_max_pack_payload_bytes`) |
| Pack page count | `1 .. 2^(28 - page_log2)` |
| Radix fan-out | 256 slots per node |
| Tree height | at most 8 (node `level` in `0..7`) |
| Extent | 256 pages of 4 KiB = 1 MiB (`k_extent_page_log2 = 12`) |
| Pack header, node header, node slot | 64 B, 32 B, 48 B |
| Commit header, trailing CRC | 176 B, 4 B |
| Ref size | 80 B |

Whole-object read ceilings (`class_max`). The backend rejects a larger stored
object as `corrupt` **before** it allocates a buffer or reads any payload. The
effective limit of `get_immutable` is `min(max_size, class_max(kind))`.

| Kind | Ceiling (bytes) | Derivation |
| --- | --- | --- |
| pack | 301,989,952 | `64 + 8,388,608 * (32 + 4)` (32-byte pages, maximum count) |
| node | 12,320 | `32 + 256 * 48` |
| commit | 14,827 | `176 + 14,647 + 4` (version 2 maximum; the version 1 maximum is 9,659) |
| ref | 80 | one encoded ref |

---

## Names and identifiers

The validators in `object_store.cpp` return `invalid_argument` on failure.

| Name | Rule |
| --- | --- |
| Object ID | exactly 64 characters from `[0-9a-f]` |
| Branch | 1 to 255 ASCII characters from `[A-Za-z0-9._-]`, first character not `.`, one path segment |
| External key | 1 to 4096 bytes of valid UTF-8, no NUL, no `\`, no empty, `.` or `..` segment (so no leading, trailing or doubled `/`) |
| Version text (base, Onion) | at most 1024 bytes, valid non-NUL UTF-8, empty on unversioned stores |
| Provenance text | at most 4096 bytes, valid non-NUL UTF-8, informational only |

UTF-8 validation excludes overlong forms, surrogates and values above U+10FFFF.
A branch name of at most 255 bytes is also a valid file name under the 255-byte
`NAME_MAX` limit. The local backend relies on this for `.meta/tokens/<branch>`.

---

## Object encodings

### Pack

<a id="41-pack"></a>

A pack stores consecutive page payloads at stride `S`, followed by a CRC table.
Page payloads stay contiguous so a page is one range read.

Header (64 bytes):

| Offset | Size | Field | Rule |
| --- | --- | --- | --- |
| 0 | 8 | magic | `H5OSPAK1` |
| 8 | 2 | version | `1` |
| 10 | 1 | `page_log2` | `5..16` |
| 11 | 1 | reserved | `0` |
| 12 | 4 | `page_count` | `1 .. 2^(28 - page_log2)` |
| 16 | 44 | reserved | all zero |
| 60 | 4 | header CRC-32C | over bytes `0..59` |

Layout for `N = page_count`:

- Page `k` occupies `[64 + k*S, 64 + (k+1)*S)`. Node slots store
  `byte_offset = 64 + k*S`.
- The CRC table occupies `[64 + N*S, 64 + N*S + 4N)`. Entry `k` is
  `crc32c(page k)`.
- Total size is `64 + N * (S + 4)` bytes. Example: `S = 4096`, `N = 3` gives
  12,364 bytes (payloads at 64, 4160 and 8256; CRCs at 12352, 12356 and 12360).

`encode_pack` rejects empty input, input above 256 MiB, an invalid `page_log2`,
or a length that is not a multiple of `S` (`invalid_argument`). The pack
SHA-256 covers every byte and is checked on whole-pack reads, not on single-page
reads. A page read checks only that page's CRC-32C (see
[Pack page reads](#pack-page-reads)).

### Node

<a id="42-node"></a>
<a id="m89-adaptive-serialization-current-format"></a>

A decoded node always has 256 slots. Writers choose the serialization from the
number `n` of nonempty slots. Readers accept every encoding below in one tree
and never rewrite existing objects. Header (32 bytes, shared):

| Offset | Size | Field | Dense (`n = 256`) | Bitmap (`n < 256`) |
| --- | --- | --- | --- | --- |
| 0 | 8 | magic | `H5OSNOD1` | same |
| 8 | 2 | version | `1` or `2` (see below) | same |
| 10 | 1 | `level` | `0..7` | same |
| 11 | 1 | slot encoding | `1` | `2` |
| 12 | 2 | fan-out | `256` | `256` |
| 14 | 2 | count | `0` | `n`, `0..255` |
| 16 | 4 | bitmap CRC-32C | `0` | CRC-32C of the 32-byte bitmap |
| 20 | 8 | reserved | zero | zero |
| 28 | 4 | header CRC-32C | over bytes `0..27` | same |

- **Dense:** slot `i` at `32 + 48*i`; total 12,320 bytes. The writer emits it
  only for `n = 256`. A legacy dense node that contains empty slots stays
  readable. An all-empty dense node is `corrupt`.
- **Bitmap:** a 32-byte occupancy bitmap at offset 32 (bit `i % 8` of byte
  `32 + i/8`), then one 48-byte record per set bit in ascending index order
  from offset 64. Total `64 + 48*n` bytes. A clear bit is an all-zero slot. A
  set bit whose record has kind 0 is `corrupt`. The decoder checks the bitmap
  CRC and the population count against the header count before it reads any
  record. The committed empty map uses `height = 0` and no root node instead of
  a materialized empty node.

Slot record (48 bytes): `+0` kind, `+1..+7` reserved (zero), `+8` object ID
(32 bytes), `+40` `uint64` byte offset. Omitted slots of a bitmap node decode
with zero ID and zero offset.

| Tag | Name | Level | ID | Offset rule |
| --- | --- | --- | --- | --- |
| 0 | empty | any | zero | `0` |
| 1 | child | `>= 1` | nonzero node ID | `0` |
| 2 | page | `0` | nonzero pack ID | `64 <= off <= 64 + 256 MiB - 32`, `(off - 64) % 32 == 0` |
| 3 | reserved | | | rejected (`corrupt`) |
| 4 | external page | `0` | nonzero Onion binding ID | `40 <= off <= UINT64_MAX - 32` |
| 4 | native extent | `1` | nonzero pack ID | `64 <= off <= 64 + 256 MiB - 1 MiB`, `(off - 64) % 4096 == 0` |
| 5 | external extent | `1` | nonzero Onion binding ID | `40 <= off <= UINT64_MAX - 1 MiB` |
| 6 and above | invalid | | | rejected (`corrupt`) |

Tag 4 means an external page at level 0 and a native extent at level 1. In
memory the native extent has its own kind, `slot_kind_t::native_extent`. The
reader further checks every offset against the commit's page size and the pack
or sidecar bounds (see [byte engine](storage-engine.md)).

**Version** is derived from the slots. It is `1` when a node holds only native
pages and child pointers. It is `2` when the node holds any external page,
native extent or external extent. A stored version that differs from the derived
one is `corrupt`. A version 2 node must have `level <= 1`. A level 1 version 2
node is accepted only by `decode_node_with_extents` called with
`page_log2 = 12`. `decode_node` (no geometry) rejects it.

**Length handling.** `valid_node_size` only filters possible lengths. The codec
first needs a complete 32-byte header (`short_object` otherwise). It then
validates the header CRC and fields, and only then derives the exact length from
encoding and count. A body shorter than that length is `short_object`. A longer
body, a malformed header, a bitmap CRC or population mismatch, or any invalid
record is `corrupt`. The object ID covers the stored bytes. Re-encoding a
legacy partial dense node changes its ID. Reading it does not.

**Compact leaf.** A first byte of `X` instead of `H` marks an alternate leaf
encoding, described in [Compact leaf encoding](#compact-leaf-encoding).

### Compact leaf encoding

A compact leaf is a level 0, version 1 leaf that maps native pack pages through
a dictionary of pack geometry and checksum tables. It is an alternate
serialization of the same logical node. A reader can then fetch one payload
range without reading the physical pack header or trailer.

Header: the conventional 32-byte dense or bitmap header, except that byte 0 is
`X` instead of `H`. The header CRC covers the header with `H` restored. The
level must be `0`, the version `1`, and the fan-out `256`. Bitmap form: the
count is the mapping count (`1..255`), and the bitmap CRC covers the bitmap
rebuilt from the mappings. Dense form: bytes `14..19` are zero. Bytes `20..27`
are zero in both forms.

Body:

| Part | Layout |
| --- | --- |
| dictionary count | `uint32`, `1` up to the mapping count (dense form: at most 256) |
| dictionary entry (repeated) | pack ID (32 B, nonzero, distinct), `uint32` page size, `uint32` page count, then `4 * page_count` bytes of CRC-32C table |
| mappings (repeated, 8 B each) | `uint16` slot (strictly ascending), `uint16` dictionary index, `uint32` page ordinal |

Rules:

- The page size is a power of two in `[32, 65536]`. It is equal across the
  dictionary, and equal to the commit's `page_log2` when the reader supplies it.
  The page count is `1 .. 256 MiB / page size`, and at most 3,080
  (`k_max_node_bytes / 4`).
- A mapping's dictionary index is at most the next unused index, so entries
  appear in first-use order. Every entry must be used. The ordinal must be below
  that pack's page count.
- A decoded slot is a `page` slot at offset `64 + (ordinal << page_log2)`.
- The total size is at most 12,320 bytes. The dense form has no stored mapping
  count, so the mapping count is the remaining bytes divided by 8. That
  remainder must be a multiple of 8 and at most 2,048.
- Truncated lengths are `short_object`. Oversized, malformed, duplicate,
  unordered, unused or inconsistent content is `corrupt`.
- Compact leaves hold only native `page` slots. A leaf with external pages or
  extents, or a node at another level, cannot be compact.

The encoder (`encode_node` with `node.packs` filled) re-verifies each table
against its recorded digest before it discards the dictionary. It rejects
anything it cannot represent (`invalid_argument`). By default `leaf_pack_from_encoded`
returns no entry when a table is too large to fit in a node. A conventional writer then
uses a conventional leaf. See [architecture](architecture.md#store-format).

### Commit

<a id="43-commit"></a>

Layout: a 176-byte header, four length-prefixed strings, an optional Onion
descriptor (version 2 only), and a trailing CRC-32C over everything before it.
The total size is `180 + var_section_bytes`.

Header:

| Offset | Size | Field | Rule |
| --- | --- | --- | --- |
| 0 | 8 | magic | `H5OSCOM1` |
| 8 | 2 | version | `1`, `2` with Onion, `3` for scoped trees, or `4` for scoped dense roots |
| 10 | 1 | `page_log2` | `5..16` |
| 11 | 1 | `height` | `0..8`; `0` is the empty map |
| 12 | 4 | flags | bit 0 parent, bit 1 base, bit 2 base digest; other bits zero; a digest needs a base |
| 16 | 32 | `parent_id` | zero iff no parent flag; otherwise nonzero (single parent) |
| 48 | 16 | `op_id` | nonzero |
| 64 | 8 | `eof` | logical EOF in bytes |
| 72 | 8 | `base_limit` | `0` without a base; otherwise `<= eof` and `<= base_size` |
| 80 | 32 | `root_node_id` | zero iff `height == 0` |
| 112 | 8 | `base_size` | zero without a base |
| 120 | 32 | `base_digest` | zero iff no digest flag; nonzero otherwise |
| 152 | 4 | `external_pack_count` | `0` (version 1) or `1` (version 2) |
| 156 | 4 | `var_section_bytes` | version 1: `9..9,479`; version 2: `58..14,647` |
| 160 | 12 | reserved | zero |
| 172 | 4 | header CRC-32C | over bytes `0..171` |

The variable section starts at offset 176. The decoder consumes exactly
`var_section_bytes` and never reads past it. It holds:

1. Four strings in this order. Each is a `uint16` byte length plus the bytes,
   with no terminator.

   | String | Length | Rule |
   | --- | --- | --- |
   | `branch` | `1..255` | valid branch name |
   | `base_key` | `0` without a base; `1..4096` with a base | valid external key |
   | `base_version` | `0` without a base; `0..1024` with a base | valid version text |
   | `provenance` | `0..4096` | valid non-NUL UTF-8 |

2. **Version 2 only:** one Onion descriptor `D` of `48 + key_len + version_len`
   bytes (`49..5,168`).

   | Offset in `D` | Size | Field | Rule |
   | --- | --- | --- | --- |
   | 0 | 1 | kind | `1` (Onion v1) |
   | 1 | 1 | digest present | `0` or `1` |
   | 2 | 2 | reserved | zero |
   | 4 | 8 | sidecar size | `>= 60` |
   | 12 | 32 | SHA-256 | zero iff the digest is absent, nonzero otherwise |
   | 44 | 2 | key length | valid external key |
   | 46 | 2 | version length | valid version text |
   | 48 | | key bytes, then version bytes | |

   The Onion binding ID used by node tags 4 and 5 is `SHA-256(D)`. It must be
   nonzero. When both the base and the descriptor are present, their digest
   presence must agree.

Version 1 commits are `189..9,659` bytes. Version 2 commits are
`238..14,827` bytes. The empty map is the pair `height = 0` and
`root_node_id = 0`.

Example: a root commit with an unversioned pinned base `data/big.h5` (40,960
bytes), an empty map, branch `main` and empty provenance has a variable section
of `2+4 + 2+11 + 2+0 + 2+0 = 23` bytes. The whole commit is 203 bytes.

### Ref

<a id="44-ref-encoding"></a>

A ref body is exactly 80 bytes and encodes the head `H = (C, g, i)`: the tip
commit `C`, a generation `g` that is fresh at every advance, and an incarnation
`i` that is fresh when the branch is created.

| Offset | Size | Field | Rule |
| --- | --- | --- | --- |
| 0 | 8 | magic | `H5OSREF1` |
| 8 | 2 | version | `1` |
| 10 | 1 | reserved | `0` |
| 11 | 1 | reserved | `0` |
| 12 | 32 | `tip_commit_id` | SHA-256 of the tip commit |
| 44 | 16 | `generation` | nonzero |
| 60 | 16 | `incarnation` | nonzero |
| 76 | 4 | CRC-32C | over bytes `0..75` |

- **Create** (`If-None-Match: *`): fresh `g` and fresh `i`.
- **Advance** (`If-Match`): the incarnation is copied from the prior head, and
  `g` is fresh and different from the prior `g`.
- `encode_ref` rejects a zero generation or incarnation (`invalid_argument`).
- `decode_ref` returns `short_object` below 80 bytes. It returns `corrupt` above
  80 bytes, or for a bad magic, version, reserved byte or CRC, and then for a
  zero generation or incarnation.

---

## Store interface

Engine and typed-I/O code reaches storage only through `object_store_t`. It must
not call POSIX file, directory or lock functions directly. Those calls belong
to backend adapters such as `local_store.cpp`.

### Errors and outcomes

Every fallible call returns `std::expected<T, error_t>`. `error_t` is a code
plus a message (`error.hpp`).

| `errc_t` | Meaning |
| --- | --- |
| `not_found` | the object, ref or external file does not exist |
| `short_object` | the object is shorter than its header, declared size or bound, or the range exceeds it |
| `corrupt` | bad magic, version, reserved bytes, bounds, trailing bytes, CRC, digest or receipt; a missing required layout entry; a stored size above a ceiling |
| `precondition_failed` | definite conditional-write refusal |
| `conflict` | an immutable create found the key with different bytes |
| `uncertain` | the conditional write outcome is unknown |
| `unsupported` | the capability is absent on this backend |
| `invalid_argument` | malformed name, overflow or invalid parameter |
| `io_error` | operating system, filesystem, lock or transport failure |

`put_ref` returns `put_ref_result_t`. It pairs a `cas_outcome_t` with an
`errc_t`, a token and a message, so callers cannot confuse the cases:

| `cas_outcome_t` | Meaning | Usual `errc_t` |
| --- | --- | --- |
| `ok` | the write landed and the token is valid | `ok` |
| `lost` | definite precondition failure, ref not modified | `precondition_failed` |
| `unknown` | indeterminate, the ref may have changed | `uncertain` |
| `failed_pre_cas` | failed before the commit point, ref not modified | any other code |

The typed layer adds `write_ref_result_t`. It also returns the exact head that
was sent, including for an uncertain outcome.

### `object_store_t` contract

| Call | Contract |
| --- | --- |
| `capabilities()` | `writable_refs`, `non_reusable_tokens`, `supports_external_versions` |
| `put_immutable(kind, id, data)` | Create if absent. Identical bytes succeed with `created = false`. Different bytes give `conflict`. The receipt carries key, size, backend SHA-256 and `created`. |
| `stat_immutable(kind, id)` | Raw stored size (no ceiling applied), or `not_found`. |
| `get_immutable(kind, id, max_size)` | Whole object. A size above `min(max_size, class_max(kind))` is `corrupt` before allocation. |
| `get_immutable_range(kind, id, off, out)` | Exact range. Overflow is `invalid_argument`, absence is `not_found`, a range beyond the object is `short_object`. |
| `get_checked_pack_range(id, size, off, out)` | Pack range that may reuse a fresh stat when the backend confirms the total on the response. The default forwards to `get_immutable_range`. |
| `stat_external(ext)`, `get_external_range(ext, off, out)` | Read-only metadata and exact range for an external key. `external_ref_t` carries `key`, an optional `version` and an optional `checked_size`. |
| `get_ref(branch)` | Atomically returns the body and an opaque version token. Absence is `not_found`. |
| `put_ref(branch, body, cond)` | `if_none_match_star_t` creates. `if_match_t{token}` replaces. Never retried automatically. |
| `accepts_recovery(binding, intent)` | Veto hook for journal recovery. The default accepts. |

`put_ref` rejects a malformed branch, an empty body, a body over 80 bytes and an
empty `If-Match` token before staging, with `failed_pre_cas` and
`invalid_argument`. Version tokens are opaque and compared only for equality.
On error, a ranged read makes no promise about the contents of `out` unless a
function below says so.

Backends: `local_store_t` (this document); `s3_store_t` (`OBJSTORE_WITH_S3`,
supports external versions, see [S3 backend](history/m7-s3.md)); and `routed_store_t`,
which sends external keys only to a read-only source and lineage objects and
refs only to a destination, with no fallback between them.

---

## Local directory backend

`local_store_t::open(local_store_config_t)` takes `lineage_root` and
`external_root` (both required and non-empty) and `create_if_missing` (default
true). Capabilities are `{writable_refs = true, non_reusable_tokens = true,
supports_external_versions = false}`.

### Layout

```text
<lineage_root>/
  .lock              empty regular file, flock(2) target, never unlinked or replaced
  .tmp/              same-filesystem staging, names tmp.<pid>.<counter>; never swept
  .meta/
    token_seq        20-byte monotonic counter record
    tokens/<branch>  60-byte token binding for refs/<branch>
  packs/<id>
  nodes/<id>
  commits/<id>
  refs/<branch>      80-byte ref body
```

All layout directories must be real directories (no symlinks) on the same device
as `<lineage_root>`. Directories are created with mode `0755` and files with
`0644`, both subject to `umask`.

Private records (little-endian):

| Record | Offset | Size | Field |
| --- | --- | --- | --- |
| `token_seq` (20 B) | 0 | 8 | magic `H5OSSEQ1` |
| | 8 | 8 | `last_seq`: `0` at creation, the highest issued value afterward |
| | 16 | 4 | CRC-32C of bytes `0..15` |
| `tokens/<branch>` (60 B) | 0 | 8 | magic `H5OSTOK1` |
| | 8 | 8 | `token_seq`, `1 <= token_seq <= last_seq` |
| | 16 | 8 | inode of `refs/<branch>` |
| | 24 | 32 | SHA-256 of the ref body |
| | 56 | 4 | CRC-32C of bytes `0..55` |

A version token is `v` followed by 16 lowercase hexadecimal digits of the
sequence number, 17 characters in total (for example `v0000000000000001`).
Sequence `0` is never issued.

### Open

1. An empty path or a path containing NUL is `invalid_argument`. The lineage
   path is made absolute, and trailing `/` and `/.` are stripped. A symlink or
   non-directory at the lineage root is `io_error`.
2. `external_root` is opened once with `O_RDONLY | O_DIRECTORY | O_CLOEXEC`
   (following symlinks only for the root itself). The descriptor is kept for the
   life of the store.
3. The two roots must be disjoint: neither may equal or contain the other. The
   check walks `openat(fd, "..")` ancestors and compares `(st_dev, st_ino)`. It
   never uses `weakly_canonical`. If the lineage root does not exist yet, the
   walk starts at its deepest existing ancestor and runs again after the root is
   created. Overlap is `invalid_argument`.
4. **The lineage exists once `.meta/token_seq` exists.** If it is absent:
   - With `create_if_missing = false`: the result is `not_found` when there are
     no data entries (anything in `refs/`, `.meta/tokens/`, `packs/`, `nodes/` or
     `commits/`). It is `corrupt` when data exists without a counter, after one
     re-check for a concurrent creator.
   - With `create_if_missing = true`: create the root and the layout
     idempotently (`mkdir` tolerating `EEXIST`, each entry verified without
     following symlinks), open `.lock`, then stage a counter record with
     `last_seq = 0` in `.tmp/` and install it with one no-replace `linkat`.
     `EEXIST` means another opener won and is not an error. No lock is held
     during creation.
5. Every successful open validates the counter (size 20, magic and CRC, else
   `corrupt`). It verifies every layout directory (missing is `corrupt`;
   symlink, non-directory or cross-device is `io_error`). It opens `.lock`. It
   then calls `make_lineage_durable()`, which runs `fsync` on `.meta`, then on
   the lineage root, then on its parent. A store is never returned before the
   counter is durable. The counter is never re-initialized.
6. No automatic `.tmp/` cleanup exists. A crash can leave `tmp.*` files.

### Process and thread model

One `local_store_t` belongs to one process. Do not use an instance across
`fork(2)`: `flock` locks attach to the open file description. Open a new store
in the child. The lock descriptor is `O_CLOEXEC`. Every call re-opens the
lineage root and compares `(st_dev, st_ino)` with the value saved at open. A
missing root is `corrupt`. A different directory is `io_error`. Immutable
operations take no lock. Ref operations hold a `std::mutex` and an exclusive
`flock` on `.lock`.

### File access and error mapping

Files are opened with `O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK`. They
must satisfy `S_ISREG` with a nonnegative size by `fstat`, and are resolved
relative to verified directory descriptors. `read`, `pread`, `write` and `flock`
are retried on `EINTR`. Other calls, including `close`, are not.

| Condition | Result |
| --- | --- |
| `ENOENT` on an object, ref or external file | `not_found` |
| `ENOENT` on a required layout directory, on `.meta/token_seq` or on `.tmp/` after open | `corrupt` |
| symlink, non-directory, non-regular file, negative size, cross-device layout entry | `io_error` |
| stored object or ref above its ceiling | `corrupt` |
| range past the end of the file, or end of file during a read | `short_object` |
| any other `errno` | `io_error` (`failed_pre_cas` before the `put_ref` commit point) |

### Immutable objects

**`put_immutable`** runs these steps:

1. Validate the kind and the ID.
2. Compute the SHA-256 of `data` for the receipt. The backend does not check
   that `id` equals it. Typed writers derive `id` from the digest.
3. Stage the bytes in `.tmp/` with `write` and `fsync`.
4. `linkat` the staged file into the kind directory. This never replaces an
   existing object.
5. Unlink the staging name.
6. On `EEXIST`, compare the existing file byte for byte. A different size or
   different content is `conflict`. For identical bytes, `fsync` the existing
   file and report `created = false`.

In every success case the kind directory is `fsync`ed before return, so an
idempotent hit is durable even if an earlier writer crashed after linking. There
is no size ceiling on write. The ceiling applies on read. A failure to unlink
the staging name is reported as `io_error` after the object is durable.

**Reads** (`stat_immutable`, `get_immutable`, `get_immutable_range`) take no
lock. Each call opens the kind directory (missing is `corrupt`), opens `<id>`
inside it (missing is `not_found`) and checks sizes. It then runs `fsync` on the
kind directory once per successful call, with no flag and no caching, because
another process may link objects at any time. A failed sync returns an error and
no data.

- `get_immutable` checks the ceiling before allocation. It returns
  `short_object` if the file shrinks during the read.
- `get_immutable_range` rejects `offset + len` beyond `off_t` as
  `invalid_argument`. An empty range inside the object succeeds after the sync.
  The range is checked before the sync, and no byte reaches `out` before the
  sync succeeds.

### Refs, tokens and the lock protocol

`refs/<branch>` holds the raw ref body only, byte-identical to what an S3
backend stores. The version token is **not** derived from the body or from the
generation. It is a stored, monotonic sequence number bound to the ref file's
inode and body digest. It never repeats across updates, restarts or rewrites of
identical bytes.

`get_ref` and `put_ref` both take `ref_mu` and `flock(LOCK_EX)`. There is no
shared lock, because `get_ref` can repair a binding. After they acquire the
lock, they check that the named `.lock` still has the held descriptor's
`(st_dev, st_ino)`. A replaced or missing lock is `io_error`. If `LOCK_UN`
fails, the backend closes and invalidates the descriptor, and later ref calls on
that instance fail.

**Recovery barrier** (every ref operation, under the lock):

1. Require `refs/`, `.meta/` and `.meta/tokens/` to exist, and read the counter.
2. Open `refs/<branch>`. A size above 80 bytes is `corrupt`.
3. `fsync` the ref file, then `fsync` `refs/` and `.meta/tokens/`. This makes
   any visible ref durable before it is reported.

**Token resolution** (`read_or_repair_tok`): hash the ref body and read the
binding.

- If a valid binding names the same inode, the binding's digest must match the
  body, and its sequence must lie in `1..last_seq`. Otherwise the result is
  `corrupt`. The token is returned.
- If the binding is missing or names a different inode (an interrupted commit),
  a new sequence number is allocated and a new binding is written.
- A sequence is never reused, even one whose writer returned `unknown`.

**`allocate_next_token`**: read `last_seq`, fail with `io_error` at
`UINT64_MAX`, stage `last_seq + 1`, `rename` it over `token_seq`, then `fsync`
`.meta`.

**`put_ref` sequence:**

1. Validate the branch, the body (1..80 bytes) and the condition. Hash the body.
   Stage the body in `.tmp/` and record its inode. Every failure here is
   `failed_pre_cas`.
2. Take the lock and run the recovery barrier.
3. Compare. `If-Match` with a missing ref, or with a token that differs from the
   resolved token, is `lost`. `If-None-Match` with an existing ref is `lost`.
4. Allocate the new token before the commit point. A failed commit leaves a gap
   in the sequence, which is harmless.
5. **Commit point.** `If-Match` uses `rename` over `refs/<branch>`.
   `If-None-Match` uses `linkat`, and `EEXIST` is `lost`.
   - A `link` failure other than `EEXIST` is `unknown`.
   - A `rename` failure with `EACCES`, `EPERM`, `ENOENT`, `ENOTDIR`, `EINVAL`,
     `EROFS`, `EXDEV`, `ENAMETOOLONG`, `ENOSPC`, `EDQUOT` or `EBUSY` proves the
     ref was not replaced. It is `failed_pre_cas`. Any other `errno` is
     `unknown`.
6. After the commit point, run `fsync` on `refs/`, write the token binding
   (stage, `rename`, `fsync` on `.meta/tokens/`) and remove the staging name.
   **Any** failure here, including `ENOENT` and `EINTR`, is
   `{unknown, uncertain}`, because the new ref is already visible.
7. Unlock. A failed unlock turns `ok` into `unknown` and `lost` into
   `failed_pre_cas`. It leaves an existing `unknown` or `failed_pre_cas`
   unchanged. A thrown allocation failure is `unknown` once the commit may have
   happened. Before that point it is `failed_pre_cas` with `io_error`.

A success result is returned only after the ref, its directory entry, the token
counter and the binding are durable.

### External objects

`external_ref_t{key, version}` resolves to `<external_root>/<key>`, completely
outside the lineage. Resolution walks the key one component at a time with
`openat` and `O_NOFOLLOW` from the retained root descriptor, so a later rename
or symlink swap of the root path cannot redirect it. A symlinked component or a
non-regular file is `io_error`. A missing component is `not_found`. A non-empty
`version` is `unsupported`. Ranges use the same overflow and `short_object`
rules as immutable ranges. No `fsync` is issued.

### Pinned reader mode

`local_store_t::open_immutable_reader(root)` opens an existing lineage for
reading pinned commits only. It takes no lock, creates nothing, has no external
root and issues no `fsync`. It requires `packs/`, `nodes/` and `commits/` (a
missing directory is `corrupt`, a missing root is `not_found`). All
capabilities are false. `put_immutable`, `put_ref`, `get_ref` and the external
calls return `unsupported`.

### Test hooks

With `OBJSTORE_ENABLE_TEST_HOOKS`,
[`test_hooks.hpp`](../include/objstore/test_hooks.hpp) provides:

- callbacks at `after_lineage_mkdir`, `after_data_probe`, `before_initial_link`
  and `after_cas_compare`;
- per-target `fsync_dir` counters (`meta`, `lineage_root`, `lineage_parent`,
  `packs`, `nodes`, `commits`, `refs`, `tokens`) with a one-shot injected `EIO`;
- an `initial_link_eexist` counter and a log of lock events.

The state is process-local.

---

## Typed I/O and verification

`store_io.hpp` binds the codecs to `object_store_t`. It issues no POSIX calls.

### Writes

`write_pack`, `write_node`, `write_scoped_leaf` and `write_commit` encode, compute the SHA-256,
derive the ID and call `put_immutable`. They then verify the receipt: key
`<kind>/<id>`, size equal to the encoded size, and SHA-256 equal to the digest.
Any mismatch is `corrupt`.

`create_ref` and `advance_ref` mint identities and send one `put_ref`.
`prepare_create_ref`, `prepare_advance_ref` and `submit_ref` split minting from
sending, so a caller can journal the exact request.
`frozen_ref_request_t::restore` revalidates a stored request without minting
anything.

### Whole-object reads

`read_pack`, `read_node`, `read_node_with_extents`, `read_node_object` and
`read_commit` run these checks in order and stop at the first failure:

1. Object ID syntax (`invalid_argument`).
2. Existence and the class ceiling in `get_immutable`: `not_found`; `corrupt`
   above the ceiling; `short_object` on truncation during the read; `io_error`.
3. The fixed header. Fewer bytes than the header is `short_object`. A bad magic,
   version, CRC, reserved byte or field bound is `corrupt`. Only a validated
   header may supply the expected length.
4. The exact length. Shorter than expected is `short_object`. Longer is
   `corrupt`. A truncated body therefore never reports a digest mismatch.
5. The SHA-256 of the stored bytes against the ID (`corrupt`, or `io_error` if
   hashing fails).
6. Structural decode: the trailing CRC, field invariants and string rules
   (`corrupt`). Packs also verify every page CRC (`corrupt`).

No read returns partial bytes or substitutes fallback data on error.

### Pack page reads

`read_pack_page` and `read_pack_pages` verify page CRCs without reading the
whole pack, so the pack SHA-256 is not checked. For a conventional slot the
order is:

1. Pack ID valid. `page_size` a power of two in `[32, 65536]`. Counts nonzero.
   Output size equal to `count * page_size` (`invalid_argument`).
2. Header and size. The order depends on the access (`store_io.cpp`). Stat reuse
   applies when a compact leaf supplies the header, or when the
   `pack_header_cache_t` has `reuse_page_stat` set:
   - On a direct S3 store that checks the pack size on every ranged GET, the
     size comes from each GET and there is no separate `stat_immutable` call.
   - With reuse on any other store, `stat_immutable` runs first, before the
     header is read, and its size is shared with the header read.
   - Without reuse, the header comes first and `stat_immutable` follows it.

   The header is read from `[0, 64)`, or taken from the cache, and decoded
   (`not_found`, `short_object`, `corrupt`).
3. Size check: the size is compared with `64 + page_count * (page_size + 4)`.
   Smaller is `short_object`. Larger is `corrupt`. A header cache hit does not
   skip it. When both a header error and a size error are possible, the
   order in step 2 decides which one is reported.
4. Geometry: the header page size equals `page_size`. The offset is at least 64
   and aligned to `page_size`. The whole requested run lies inside the payload
   (`corrupt`).
5. One range read for the payload and one for the CRC entries
   (`crc_offset = 64 + page_count * S + 4 * index`).
6. Every page CRC matches (`corrupt`). On any error `out` is unchanged for
   `read_pack_page`, and unspecified for `read_pack_pages`.

`pack_header_cache_t` is per session and externally synchronized. It holds
decoded physical headers, compact-leaf fingerprints and an LRU of raw checksum
tables (at most 128 tables, 64 KiB in total, 4096 bytes per table). Stat and
checksum reuse are opt-in. They are bounded to one access or one coalesced run,
and apply only with a backend that confirms the object total on each range
response.

`prefetch_complete_pack` reads one whole pack whose payload is at most 8 MiB. It
verifies the geometry, the pack SHA-256 and every page CRC. It returns `false`,
not an error, when the stored size differs from the expected complete pack, so
the caller falls back to ordinary slice reads.

### External base reads

`read_base_range(store, binding, offset, out, verify, state)` checks, in order:

1. Key, version text and digest syntax (`invalid_argument`).
2. Overflow of `offset + out.size()` (`invalid_argument`).
3. A non-empty version on a store without version support (`unsupported`).
4. `stat_external` (`not_found`). The returned version must equal the bound
   version (`corrupt`). The size must equal the bound size (smaller is
   `short_object`, larger is `corrupt`).
5. The range lies inside the bound size (`short_object`).

Default trust is size and version only. With `base_verify_t::on` and a recorded
digest, the whole object is hashed in 256 KiB chunks. The returned bytes come
from that same hashed stream, so a second read cannot observe a different
unversioned file. A mismatch is `corrupt`. A verified result is cached in
`base_verify_state_t` only for versioned (immutable) bindings. On failure `out`
is unchanged.

---

## Compact leaf read contract (experimental extension)

For a native page mapped by a compact leaf, the reader uses the dictionary entry
from that exact mapping, and only after it has verified the node digest and
decoded the geometry. The entry binds the pack ID, page size, page count and the
complete little-endian CRC-32C table. Two compact entries encountered for the
same pack in one session must agree on geometry and table digest, even after
node eviction. A conventional mapping still uses the physical pack header and
checksum table. Neither source supplies cache entries for the other, even for
the same pack ID.

A cold compact run reads only the requested payload range. It checks alignment,
page bounds and the exact object length `64 + page_count * (page_size + 4)` by a
fresh stat or a checked range response. It verifies every fetched page,
including speculative pages, against the entry at its physical ordinal before
admission. An error never triggers a retry with conventional metadata or base
data.

A warm hit requires the same verification source and valid bounds. It checks
size again unless the reader explicitly enables validation reuse, which cannot
detect later deletion or truncation. A mismatch between the leaf entry and the
pack ID, or a checksum table whose length is not `4 * page_count`, is `corrupt`.
Compact slices do not inspect the physical header or trailer and do not verify
the whole-pack digest. Full pack reads still do.

---

## Next experimental format: subtree-local checksums

**Decision.** Store one CRC-32C per mapped page in an independently replaceable
radix subtree. Do not copy the complete checksum table of each referenced pack
into the subtree. Keep the [pack layout](#pack), including its full physical
checksum table, unchanged. This decision applies to native 4 KiB pages and a
16 MiB pack target. It does not change the pack size ceiling.

A full 16 MiB pack has 4,096 pages. Its 16,384-byte checksum table alone exceeds
the 12,320-byte node limit. A dense subtree of four 256-page leaves covers
4 MiB and needs only 4,096 checksum bytes, even when all its pages come from
that pack. The remaining space holds the pack identities and page mappings.

### Mapping and verification requirements

- The parent directory binds each child's logical range, encoding and object
  ID. Verify the directory and child against their content IDs before using a
  mapping. The child digest covers both the dictionary and the page records.
- Each mapping binds a logical page to a pack ID, physical page count `N`,
  zero-based physical ordinal `k` and CRC-32C of the entire physical page.
  Require `0 <= k < N`. The payload starts at `64 + 4096*k`, not at an offset
  derived from the logical page number.
- On a cold read, check the exact pack size `64 + N*(4096 + 4)` and verify
  every fetched page against its mapping before returning or caching it.
  A scoped mapping supplies no checksum for an unmapped ordinal. Do not use
  it to populate a conventional header or checksum cache. Whole-pack reads
  still check the pack digest and every physical checksum.
- Two subtrees can refer to different parts of the same pack. Require matching
  geometry for the same pack ID and matching checksums for the same `(ID, k)`
  wherever encountered. Do not compare digests of disjoint subsets as if they
  were complete tables. Reject conflicts as `corrupt`. Never retry a failed
  integrity check with a different checksum source or base data.

### Version 3 trees

Commit version 3 uses the version 1 layout and string limits, with only the
optional parent flag. It requires 4 KiB pages, no external bindings, height 1
to 7 and nonzero EOF within tree capacity (`2^(12+8h)` bytes, for example 1 or
256 MiB at heights 1 and 2). Height 7 is the maximal partial top: only the
low 52 page bits exist, so its root digit is below 16, and any nonzero EOF up
to 2^64-1 is legal. Height 8 is illegal. At height 1 the root is a scoped
leaf. Above that, levels 1 to h-1 are conventional version 1 nodes, each with
at least one child, only child slots, a node level equal to its depth and no
child starting at or beyond the final logical page. The lowest interior level
selects scoped leaves, each covering the 256 pages of its directory slot. No mixed leaves or
extents. Empty slots are holes. Reject child starts and mappings beyond the final logical
page. A partial final page still requires verification of all 4096 bytes.

A scoped leaf uses a 32-byte header: `H5OSSCP1`, uint16 version 1, byte 12
(page size exponent), byte 0 (level), uint16 count (1..256), fourteen zero
bytes and CRC-32C of the first 28 bytes. Exactly `count` 48-byte records follow:
uint32 logical slot (strictly increasing, 0..255), uint32 physical page count
(1..65536), uint32 ordinal, uint32 page CRC-32C and nonzero 32-byte pack ID.
Repeating the ID avoids a dictionary and fits even 256 distinct packs.

The session checks the commit, directory and leaf digests on demand. A short
leaf header or a body shorter than its validated header declares returns
`short_object` before digest verification. Before admitting a leaf the reader
checks **all** mappings against the logical end of file and checks pack geometry
and ordinal checksums for conflicts within the leaf and with prior claims.
Rejected leaves contribute no claims. Claims survive eviction, even with caching
disabled. They do not replace logical mappings or count toward the node limit.

`node_cache_max` bounds the total number of decoded nodes per session. Zero
disables node reuse. One retains only the most recent leaf. For larger budgets
the interior FIFO gets up to `height - 1` slots for a path, always leaving at
least one leaf slot. At heights above two, the FIFO gets at least one quarter
of the budget (rounded down) to accommodate other paths. The remaining slots
hold scoped leaves in least recently used order. Level zero cache statistics
report the resident leaf count and their combined encoded size, not heap usage.

A leaf hit skips the directory walk. Its key is the logical group of 256 pages
within the pinned session, not just the leaf digest: identical bytes under a
different prefix need a separate EOF check. Scoped trees never use the shared
node cache.

Within one read, the session resolves each logical page independently. It joins
adjacent pages across leaf boundaries only if they map to consecutive ordinals
in one pack and are all cache hits or all misses. Holes break a run. Setting
`page_cache_max` to zero disables page reuse, not coalescing.

- The normal limit is 1 MiB (256 pages). Explicit prefetch with `probe`
  locality raises it to 8 MiB (2,048 pages).
- With `hot_readahead`, a cold demand run can grow beyond 1 MiB up to the
  smaller of the page cache capacity and 8 MiB. Only the final cold demand
  run can add speculative pages after nearby demand. Those pages must fit
  the available cache budget and stay in the last requested leaf.

A cold run fetches one payload range. A fresh stat checks the exact pack length
unless a direct S3 store checks it on the range response. The reader verifies
all full pages, including speculative pages, against their scoped CRC-32C claims
before admitting any to the page cache. It does not read the physical header or
trailer, use whole-pack prefetch or issue parallel S3 ranges.

A cache hit requires the mapped pack ID and byte offset. A warm run checks the
pack length once by stat without fetching payload. With `page_validation` set
to `reuse`, it skips that stat and cannot detect later deletion or truncation.
A failed pack check or range read evicts the pack's cached pages. A failed
session read leaves the caller's buffer unchanged.

### Scoped creation and incremental replacement

`map_policy_t::scoped` opts a branch writer into version 3. It can start from
an empty native 4 KiB map (including genesis) or update a version 3 tree.
Fixed and hybrid policies refuse version 3 at writer open. The general node codec rejects
scoped leaves. `encode_commit` rejects a scoped commit; `write_commit` selects
`encode_scoped_commit` for it. The pack, ref and journal formats do not change.

The writer retains the checksum table from each newly encoded pack, even when
the table would not fit in a compact leaf. Each staged mapping takes only its
own ordinal's checksum. On update, the writer verifies the old metadata on
edited and boundary paths, trims discarded slots and overlays the last staged
mapping of each page. It copies surviving claims directly from verified leaves,
without fetching payloads or checksum tables from the old packs. This is not
an audit of untouched siblings or a check of the inherited payload.

Unchanged subtrees keep their IDs. Each changed leaf fits in 12,320 bytes
(`32 + 256 * 48` at full occupancy), so there is no splitting or fallback to
conventional leaves. The writer prunes empty children. If no mapping remains,
it publishes an ordinary version 1 commit with height zero, zero root ID and
the requested EOF. This covers both truncation to zero and an all-hole file.
A later scoped write can populate it again. See [the engine procedure](storage-engine.md#scoped-creation-and-updates).

### Version 4 scoped dense root

Select `map_policy_t::scoped_adaptive` in `engine_config_t`, or pass
`OS_MAP_SCOPED_ADAPTIVE` to `os_begin_with_map`. The default remains fixed.
Readers select the format from each pinned commit, not its parent or the writer
policy. Only the adaptive writer can update version 4. It requires native 4 KiB
pages, no base, Onion binding or node bundle, and starts from an empty map or a
scoped snapshot. Version 4 has the same commit layout and flag restrictions as
version 3, but height must be 1. The root maps exactly `P = ceil(EOF / 4096)`
pages starting at zero. No holes, directory or child objects are allowed.

The single `nodes/<id>` object uses this little-endian encoding:

| Offset | Size | Field |
| --- | ---: | --- |
| 0 | 8 | `H5OSDRR1` |
| 8 | 2 | root encoding version 1 |
| 10 | 2 | page exponent 12, then a zero byte |
| 12 | 12 | three uint32 counts: pages P, packs D, runs R |
| 24 | 4 | reserved, zero |
| 28 | 4 | CRC-32C of the first 28 bytes |
| 32 | 36 D | distinct nonzero 32-byte pack IDs, each followed by its uint32 physical page count (1..65536) |
| 32 + 36 D | 8 R | uint16 length, uint16 dictionary index, uint32 first physical ordinal |
| 32 + 36 D + 8 R | 4 P | CRC-32C of each complete physical page, in logical order, including the final partial page |

Require `1 <= D <= R <= P <= 3061` and exactly `32 + 36 D + 8 R + 4 P`
bytes, at most 12,320. One pack and one run for 1,025 pages take 4,176 bytes.
The dictionary is in first-use order with no unused entries. Each nonempty run
starts at the sum of the previous lengths and advances physical ordinals by one.
Runs must be maximal, cover P pages exactly, stay within their pack and never
repeat an ordinal of that pack. A zero CRC is data, not a sentinel.

The reader checks the size ceiling, fixed header and declared length first.
A short header or a body shorter than the validated declaration returns
`short_object`. The reader verifies SHA-256 before decoding the dictionary,
runs or checksums. It checks the entire root against the pinned span before
serving a page. `write_dense_root` validates the encoded root before upload.
The root uses one private node cache slot when enabled. Version 3 pack size,
range and page verification rules apply. A writer re-reads and verifies the
pinned root before applying its truncation mask and staged edits. New and reused
roots pass through the ordinary publication ledger. Conflicting claims, invalid
metadata and failed verification stop publication; none trigger fallback.

A hole, repeated identical physical mapping or oversized encoding sends the
retained mappings and edits to the version 3 tree writer without repacking.
A populated version 3 tree stays a tree even if it later fits. A map with no
mappings uses the ordinary version 1 empty root and can start dense again.

### Dense prototype and compatibility boundary

The offline prototype (`subtree_prototype.cpp`, not part of this tree) uses this private
little-endian layout. The directory supplies the span of `P` logical pages
(256, 512 or 1,024). Position in the record array gives the logical offset.

| Part | Bytes | Fields in order |
| --- | ---: | --- |
| Prefix | 8 | `uint32` tag `0x31435243` (`CRC1`), `uint32` dictionary count `D` |
| Each of `D` distinct packs, in first-use order | 36 | 32-byte pack ID, `uint32` physical page count |
| Each of `P` pages, in logical order | 8 | `uint16` zero-based dictionary index, `uint16` physical ordinal, `uint32` CRC-32C |

The exact child size is `8 + 36*D + 8*P` bytes. For four leaves backed by one
pack this is 8,236 bytes, excluding the directory. A single dense leaf with
256 distinct packs takes 11,272 bytes, so it never needs conventional fallback
in this prototype. The benchmark checks its mappings against previously
verified packs in memory. It does not implement a remote reader.

**The prototype has no persistent version or slot tag.** `CRC1` and the
benchmark directory are not encodings accepted by ordinary readers or by the
[private objperf bundle](objperf.md) (`OSBNDL01`). Existing compact leaves
still require complete tables. Version 3 does not implement
multi-leaf groups. Readers must reject unknown encodings rather than
interpret them as holes. No existing object needs conversion.

---

## Compatibility

- **Status.** Every format here is experimental. Decoders accept only the
  versions listed. An unknown version, magic or tag is `corrupt`.
- **Versions in use.** Packs and refs use version 1 only. Nodes use version 1
  (native pages and children) and version 2 (external pages and extents).
  Commits use version 1, version 2 with Onion, or scoped versions 3 and 4 as
  described above. The version comes from the object's own content, never
  from its ancestry.
- **Mixed trees.** In conventional trees, dense, bitmap and compact nodes, and version 1 and version 2
  nodes, can coexist in one tree. Existing objects are never rewritten.
- **Legacy dense nodes** with empty slots remain readable. Rewriting one
  produces a different ID.
- **Geometry-dependent reads.** `decode_node` without a page size cannot read
  level 1 extents. Use `decode_node_with_extents` with the commit's page size.
  Extents require 4 KiB pages.
- **Reserved tag.** Slot tag 3 (`slot_kind_t::extent`) stays reserved and is
  rejected.
- **Local layout.** The directory layout and the `H5OSSEQ1` and `H5OSTOK1`
  records are private to `local_store_t`. They are not a portable interchange
  format. An existing store keeps its counter, and the counter is never
  re-created.
- **External versions.** The local backend has no per-path version history. It
  binds a base by key and exact size, plus an optional digest. S3 supports exact
  external versions.
- **Out of scope:** garbage collection, branch merging, commit signing and wire
  stability.

---

## Tests and build switches

The store library and its CTest targets are configured before the optional HDF5
section of [`CMakeLists.txt`](../CMakeLists.txt), so they build without HDF5.

- Store tests: `store_hash`, `store_codec_pack`, `store_codec_node`,
  `store_codec_commit`, `store_codec_ref`, `store_local_immutable`,
  `store_local_refs`, `store_ref_cas`, `store_token_crash`, `store_base`,
  `store_integrity` and `store_reopen`.
- With `OBJSTORE_ENABLE_TEST_HOOKS`, also `store_ref_race` and
  `store_lineage_hooks`.
- Compact and scoped leaf engine coverage: `engine_compact_leaf` and `engine_dense_root`.

Sources are in [`tests/store/`](../tests/store/).

| CMake option | Effect |
| --- | --- |
| `OBJSTORE_ENABLE_TEST_HOOKS` | Compiles the hooks and the two hook tests. |
| `OBJSTORE_WITH_S3` | Builds `s3_store_t` and the S3 tests. |
| `OBJSTORE_WITH_HDF5` (`AUTO`, `ON`, `OFF`) | Builds the probe, transactional VFD and stock comparison. The store does not need it. |

---

## References

- Source: [`format.hpp`](../include/objstore/format.hpp),
  [`format.cpp`](../src/store/format.cpp),
  [`store_io.hpp`](../include/objstore/store_io.hpp),
  [`store_io.cpp`](../src/store/store_io.cpp),
  [`object_store.hpp`](../include/objstore/object_store.hpp),
  [`local_store.hpp`](../include/objstore/local_store.hpp),
  [`local_store.cpp`](../src/store/local_store.cpp),
  [`error.hpp`](../include/objstore/error.hpp),
  [`hash.hpp`](../include/objstore/hash.hpp).
- Guides: [architecture](architecture.md), [byte engine](storage-engine.md),
  [Onion import](onion-compatibility.md),
  [publication and recovery](publication-recovery.md), [S3 backend](history/m7-s3.md),
  [timeline](history/README.md).
- Original proposal: <https://github.com/gheber/object-store-vfd-rfc>.
- Original milestone-era text of this document:
  [archived store format design](history/store-format.md).
