# Import closed Onion v1 snapshots

**Design frozen after independent review.** Convert one public revision into one independent, immutable
root in the existing byte engine. Import the map, not the data. Trusted import reads
only sidecar metadata and writes only radix nodes and a commit. It needs neither
HDF5 nor permission to write refs. Opening, editing and exporting use the same
engine as native snapshots. No sidecar writer, repair, history replay or HDF5 change.

Scope: [charter](https://github.com/gheber/object-store-vfd-rfc/blob/8f02bb9b90e330a68b76d19e6a140fdf884f6455/poc/CHARTER.md)
R3a, R3b, R5 and the Onion import item; preserve the map-policy and S3 paths. The [governing RFC](https://github.com/gheber/object-store-vfd-rfc/tree/e9a73e7ddd3a536da63519f91e74da53d6af5aaa/sections)
sets the import, read and adaptive rules in `design.tex`, fork and publication
rules in `interface.tex` and `publication.tex`, and tests 4, 5 and 15 in
`evaluation.tex`. This design extends [store format](store-format.md) and [storage engine](storage-engine.md);
[transactional VFD](transactional-vfd.md) remains the HDF5 adapter. These are implementation contracts, not results.

## Import interface and revision selection

Add a private C++23 entry point `import_onion(object_store_t& store, const onion_import_spec_t& spec)`
returning `std::expected<sha256_t, onion_import_error_t>`. The result is a commit ID,
not a branch head. The call borrows its arguments synchronously. The spec contains:

- `sidecar` and optional `base`, both using `commit_base_binding_t` (store-relative
  key, exact version or empty, byte size, optional independent SHA-256);
- `public_revision` (u64, explicit, no latest sentinel), `branch` (validated store-format
  label for the commit only), and `verify` (`base_verify_t`, default `off`).

Validate the entire current history, including unselected records, even for
revision zero. Let `O` be `origin_eof`, `S` the header page size and `N` the
history count. `N` counts records, not the canonical file. Keep `S` unchanged.

| Request | Source and map | Commit EOF | Base and `base_limit` |
| --- | --- | --- | --- |
| `0`, `O > 0` | Real canonical `.h5`; empty map, no record | `O` | Canonical pin, `O` |
| `0`, `O = 0` | Reject `inconsistent`; no canonical revision | — | — |
| `1..N`, `O > 0` | Entire index in slot `n-1` | Record `logical_eof = E` | Canonical pin, `min(O,E)` |
| `1..N`, `O = 0` | Entire index in slot `n-1` | `E` | None, `0` |

Reject `n > N`. Require `record[i].revision_num == i` for every slot; conversely
raw revision `i` selects public `i+1`. Never use the parent field to select a
record. The archival index is **cumulative**, not a delta: build from an empty
map using only the selected entries, even if an earlier map differs or is absent
from the store. `parent_id` is absent on every import. Preserve the raw
`parent_revision_num` verbatim, including zero; it is neither a public revision
nor evidence of ancestry.

For `O > 0`, require the caller to attest that the supplied pin is the matching
closed canonical HDF5 file; declared size and actual size must both equal `O`.
Reject sizes at most eight bytes: even a signature alone is not an HDF5 file.
This excludes the eight-byte `ONIONEOF` marker without probing base bytes. Size
cannot establish identity or HDF5 validity. For `O = 0`, require `base` absent;
the marker may exist beside a stock fixture but is never supplied, read or bound.

Validate inputs, pins, metadata and requested verification before the first put.
Mint a fresh nonzero `op_id` with `mint_id128`; validate the label but never
resolve it. For each selected `(a,p)` make a kind 4 edit at page `a/S` with
absolute offset `p`. Call `radix_t::rebuild` with an empty root, the geometry's
`page_limit()` as the mask and these sorted edits, then `write_commit`.
Use store-format typed writes and check key, size and digest receipts,
including deduplicated writes. Return the ID only after success. A later failure
can leave unreferenced immutable objects, never a ref. Do not call `create_genesis`
(it publishes), read or update refs, stage packs or require `writable_refs`.
A separate `fork_branch` creates a ref to the returned ID without a child commit.

## Range parser and wire checks

Implement `parse_onion(size, read_exact, public_revision)` under `src/onion/`.
It takes the pinned sidecar length and a fallible `(u64 offset, writable span)`
reader. Return owned header fields, `N`, and for a positive selection the raw
revision and parent, EOF and sorted `(logical byte address, physical byte offset)`
pairs. No HDF5, filesystem, writer or native codec dependency. Follow the encoders
in `src/H5FDonion_header.c`, `H5FDonion_history.c`, `H5FDonion_index.c` and the
pointer writer in `H5FDonion.c` in the HDF5 tree. Do **not** use stock
`H5FD__onion_header_decode`: it advances eight bytes but uses `UINT32DECODE` for
all three u64 fields. Use all 64 bits, including in arithmetic and range calls.

Offsets below are bytes relative to each structure. Unsigned integers are
little-endian; signatures are four literal ASCII bytes. `F` is a stored u32
Fletcher-32 of the preceding bytes of **that structure**, excluding its own
checksum. Outer sums include all inner sums. No implicit alignment or padding.

| Structure and exact length | Offset: field |
| --- | --- |
| Header at byte 0, 40 | 0: `OHDH`; 4: u8 version 1; 5: u24 flags; 8: u32 `S`; 12: u64 `O`; 20: u64 history address `H`; 28: u64 history size `L`; 36: `F` |
| Current history at `H`, `L = 20 + 20N` | 0: `OWHS`; 4: u32 version 1; 8: u64 `N`; 16: `N` pointers; `16 + 20N`: `F` |
| Pointer `i` at `16 + 20i`, 20 | 0: u64 record address `A`; 8: u64 record size `R`; 16: `F` over 16 bytes |
| Record at `A`, `R = 68 + 20K + C` | 0: `ORRS`; 4: u32 version 1; 8: u64 revision; 16: u64 raw parent; 24: 16 creation bytes; 40: u64 `E`; 48: u32 page size; 52: u64 `K`; 60: u32 `C`; 64: `K` entries; `64 + 20K`: `C` comment bytes; `64 + 20K + C`: `F` |
| Entry `j` at `64 + 20j`, 20 | 0: u64 logical **byte** address `a`; 8: u64 absolute sidecar byte offset `p`; 16: `F` over 16 bytes |

`OWHS` and `ORRS` encode version 1 as `01 00 00 00`; reject other words. The
embedded index has no version field. Treat time and comment as opaque, including
any terminating NUL. There is no payload checksum. Match `H5_checksum_fletcher32`
in `src/H5checksum.c`: start both sums at zero. For each **big-endian** 16-bit
word add the word to `s1`, then `s1` to `s2`. After each block of at most 360
words fold each sum as `(x & 65535) + (x >> 16)`. Carry a lone byte across
chunks; only at the end add it as the high byte of a zero-padded word and fold
again. Fold both once more, then compare `(s2 << 16) + s1` to the little-endian
stored value. Do not normalize `0xffff` to zero.

### Order and failure contract

1. Require at least 40 bytes. Check signature and version before interpreting a
   layout; verify header checksum before acting on the lock. Bit 0 is write lock,
   bit 1 permits page alignment, all others unknown. Stop on lock before following
   any pointer. Validate `S` before doing page arithmetic.
2. Check `H >= 40`, `L >= 20` and containment. Read the history prefix, prove
   the exact length from `N`, then stream pointers and trailer. Check each pointer
   checksum and the whole history before following any record. Require `R >= 68`
   and `[A,A+R)` inside the pin for every pointer before reading any record;
   reject overlapping live metadata intervals (header, current history, records).
   Do not scan for old histories or infer records from gaps or the file end.
3. Read each 64-byte record prefix in slot order. Prove its exact size before
   reading the index, comment and trailer. Verify every entry sum and the whole
   record, including comment. Check revision against slot and page size against
   `S`. Require each physical slice `[p,p+S)` inside the pin and disjoint from
   live metadata intervals, even for partial EOF. Shared
   slices across revisions are valid. No pack header, stride or physical alignment
   test. Check logical alignment **before** division by `S`, strict increase across
   chunk boundaries, and `a < E`. Allow gaps, an empty index, an unmapped tail
   and `a < E < a+S`; never round EOF or derive it from the last entry.
4. Use subtraction bounds (`start <= size`, `length <= size-start`) and checked
   products, sums, conversions and allocation limits before use. Stream bounded
   pieces (at most 256 KiB); never allocate by a claimed byte length or bridge a
   gap. Keep only validated pointer intervals and selected entries, not whole
   histories of maps. For trusted input the only permitted byte ranges are the
   header, current history and pointed-to records. A forged pointer can designate
   arbitrary bytes as metadata; never chase a page entry to validate it.

`onion_import_error_t` distinguishes a classified input rejection from an
operational failure. Include structure, byte offset and slot/entry when known;
retain underlying `error_t` or `engine_error_t`, not just a message. Fail on the
first failed check. Defer semantic complaints until the containing checksum passes;
check framing before dependent reads. Use exactly these input classes:

| Class | Rejection |
| --- | --- |
| `malformed` | Bad magic or any of five checksum types, truncated structure, arithmetic overflow, impossible count, length mismatch, overlapping metadata, invalid physical slice |
| `unsupported` | Unknown version or header bits; zero or non-power-of-two page size; power of two outside the store-format `5..16` log2 (32 B to 64 KiB is a prototype limit, not an Onion limit) |
| `locked` | Valid v1 header with write lock; no recovery attempt |
| `inconsistent` | `ORRS` and `OHDH` disagree on supported page sizes, wrong slot number, unavailable revision, missing or contradictory base pairing or size, misaligned, duplicate, descending or out-of-EOF logical address |

A declared range outside the pinned object is malformed. A missing object, short
transfer of an in-bounds range, version failure, invalid API argument, resource
failure, digest mismatch or bad receipt retains its store/engine error. Do not
report a transport failure as malformed metadata or silently skip a bad revision.

## Native wire extension

Keep native v1 bytes and rejection rules intact, including packs and refs. Only
nodes and commits below may use the u16 version **2** at offset 8; keep the
existing eight-byte magic strings. Use store-format little-endian integers, raw IDs,
CRC-32C and SHA-256 over the entire encoded object for its key. Decide versions
from the object itself, not its ancestry. No memory type or request hint on wire.

### Commit and binding

Extend `commit_t` with one optional `onion_v1` descriptor reusing
`commit_base_binding_t`. Derive `external_pack_count` from presence; if a count
field remains in memory, reject disagreement. No descriptor means v1 and count
zero. One means v2 and count one. No other combination is valid. Keep the
source descriptor even on revision zero (provenance only), an empty index or a
descendant that has replaced all external pages. An empty map has height and
root ID zero. Reading canonical bytes never needs a sidecar page.

The 176-byte `H5OSCOM1` header retains store-format fields and validity rules:

| Offset | Contents |
| --- | --- |
| 0, 8, 10, 11 | Magic, u16 version, u8 page log2, u8 height `0..8` |
| 12, 16, 48 | u32 flags (parent 1, base 2, base digest 4 only), parent ID[32], operation ID[16] |
| 64, 72, 80 | u64 EOF, u64 base limit, root ID[32] |
| 112, 120 | u64 base size, base SHA-256[32]; absent fields zero |
| 152, 156, 160, 172 | u32 external count, u32 variable bytes `V`, 12 zeros, CRC-32C of `[0,172)` |

At 176 encode the four v1 strings in order: branch, base key, base version,
provenance. Each has its own immediately preceding u16 byte length. Keep store-format
limits (255, 4096, 1024, 4096 bytes), syntax and absence rules. **Only in v2**
append the following canonical descriptor `D` immediately after provenance:

| Offset in `D` | Contents |
| --- | --- |
| 0, 1, 2 | u8 kind `1` (Onion v1), u8 digest-present `0` or `1`, two zero bytes |
| 4, 12 | u64 pinned sidecar size (at least 60), SHA-256[32] (zero iff absent) |
| 44, 46 | u16 key length `k`, u16 version length `v` |
| 48, `48+k` | `k` key bytes, then `v` version bytes, no terminators |

Require store-format `validate_external_key` (`1..4096` bytes), `0..1024` bytes of non-NUL
UTF-8 version text, no normalization. `D` is exactly `48+k+v` bytes (`49..5168`).
Define the slot binding ID as **SHA-256 of exactly `D`**, raw 32 bytes, nonzero.
It is not the sidecar payload digest, an object key or a table ordinal. Recompute
it from the decoded binding; do not store a second ID in the commit.

`V` counts all four framed strings plus any `D`. Bounds are `9..9479` for v1,
`58..14647` for v2. Consume exactly `V` bytes, then one u32 CRC-32C over
`[0,176+V)`. Total `180+V`, maximum 9,659 or 14,827 respectively. Reject
trailing bytes, invalid flags, nonzero reserved bytes and noncanonical encodings.
Apply version-specific bounds in `format.cpp` and `store_io.cpp::commit_size`;
raise the raw commit read ceiling in `format.hpp` and `local_store.cpp` to 14,827
before allocation. Keep the v1 limit in typed validation, not as the global cap.

For imports write the exact ASCII provenance string
`onion-v1;public=n;raw-parent=P;pair=Q`, substituting the selected public number
for `n`, raw parent for `P` (`none` only for revision zero), and `canonical` or
`base-free` for `Q`. Numbers are unsigned decimal without leading zeros except
`0`. `canonical` asserts the caller's pairing. The hashed base fields and `D`
supply identities, sizes and any trusted digests without squeezing keys into text.
This is an importer output convention, not a lookup mechanism. Never parse text
to find pages, infer ancestry or authorize a mutable source.

### Nodes and mixed trees

`H5OSNOD1` stays 12,320 bytes: 32-byte header (version at 8, u8 level `0..7`
at 10, byte 1 at 11, u16 fan-out 256 at 12, 14 zeros at 14, CRC-32C of `[0,28)`
at 28), then 256 slots at `32+48i`. Slot offsets: u8 kind at 0, seven zeros at
1, raw ID[32] at 8, u64 byte offset at 40. Kinds 0 empty, 1 child and 2 native
page retain store-format rules; 3 remains reserved. Reject empty nodes and unknown kinds.

New kind **4** (`external_page`) is leaf-only: binding ID and absolute sidecar
`p`, not a native page ordinal. A node is v2 **iff it directly contains kind 4**.
A leaf may mix 2 and 4; every interior node, even above v2 leaves, is v1. Replacing
the last external slot produces a v1 leaf. Update both codec and typed
`store_io.cpp::node_size` header checks. Preserve store-format short-object versus corrupt
errors, whole-object hash checks and native page CRC checks.

For kind 4 the codec requires level zero, a nonzero ID and
`40 <= p <= UINT64_MAX-32`. In `radix_t::load` and `rebuild` validate every
nonempty slot of a loaded leaf or proposed edit against the pinned geometry and
binding. Kind 4
requires a matching descriptor, `p >= 40`, `p <= size` and `S <= size-p`; kind 2
alone uses pack limits and alignment. An absent or wrong binding is corruption,
not an empty slot. Scope decoded cache entries to this context or recheck it on
hits. Preserve prefix/domain checks and lazy descent; no scan of unrelated
subtrees or sidecar metadata on reopen.

## External integrity and engine behavior

- **Pins.** Use only `stat_external` and `get_external_range` through the store.
  Require size plus an immutable key outside the lineage (empty version means
  an explicit retention and immutability guarantee, including on local disk) or
  an exact retained version on a capable backend. A mutable path with a digest
  is not a pin. Check size and requested version at import and on each affected
  read; compare the returned version with the requested version before any
  verification cache lookup. Scope verification state to one store. Address
  every request to that identity, never latest. Require exact
  bounds and response length. Missing, short, changed or detectably corrupt
  sources fail without returning partial read output or falling back.
- **Verification.** Trusted mode still validates all metadata. It cannot detect
  same-size payload substitution. Record independently trusted digests for all
  bound sources or none (sidecar alone when base-free); never derive expectations
  from the suspect bytes. For v2 reject incomplete pairs and refuse `verify=on`
  without the required digests, including at engine open/export. Keep v1 behavior.
  With verification requested at import, hash each bound object before writing;
  metadata consumed must itself come from a verified stream. One implementation
  uses store-format `hash_and_capture` per metadata request and a scan for the base.
  Count these full scans separately, not as trusted import.
- **Range reads.** Generalize `read_base_range` for both bindings. With verification
  on, hash the whole object in bounded chunks, capturing requested bytes from
  **that same stream** into scratch. Release only on a match. Never hash then
  reread unversioned data. Reuse a successful check only for a supported exact
  immutable version with identical store, key, version, size and digest. Keep
  separate verification states per source. A verified base cannot bless a
  sidecar. Use `engine_config_t::base_verify` for both on v2 snapshots.
- **Resolution.** Pin a branch once at open. Split checked ranges at pages and
  EOF; reject past EOA. `[EOF,EOA)` reads zero. Below EOF, `copy_mapped` checks
  dirty, staged, then (unless masked) `radix_t::lookup`. Dispatch kind 2 to
  `read_pack_page` and 4 to the external helper at `p + offset_in_page` for the
  visible piece only. Only a successful miss allows `resolve` to use the base
  below `base_limit`, then zeros. A sidecar failure is not a suspect native pack.
- **Copy on write.** `set_eoa` alone changes no data. Initialize `mask_from` to
  `ceil(EOF/S)`. For shrink to `T`, prepare a mapped partial boundary by copying
  its visible prefix into a zeroed dirty page. Drop dirty/staged pages starting
  at or above `T`; lower `mask_from` to `min(mask_from,ceil(T/S))` and
  `base_limit` to `min(base_limit,T)`. Neither grows back. Before extending past
  an old partial EOF, zero mapped slack the same way, including growth by
  truncate or a write starting on a later page. A touched partial page uses
  old-EOF-clipped `resolve` before patching; a full overwrite needs no old bytes.
  For an unmapped boundary the base limit suffices. Prepare before mutation.
  Operational failures during engine write, truncate or flush are sticky and
  block publication. Preserve storage-engine argument-error behavior and transactional-VFD callback rules.
- **Publication.** Flush stages native packs only and keeps staged pages readable.
  On explicit publish require storage-engine and transactional-VFD gates including `EOA == EOF`. Prune masked
  paths, apply surviving staged edits by path copying and share untouched nodes
  and slices. In `publication.cpp` inherit the base, page geometry, descriptor
  and import provenance unchanged from v2. Persist the session's `base_limit`,
  new EOF and map, actual pinned parent, fresh operation and
  target branch. Do not copy unedited payload or consult Onion parents. Export
  streams `[0,EOF)` through the same reads; discard incomplete output on error.

## Checkpoints and evidence

1. **First coding checkpoint: parser only, `OBJSTORE_WITH_HDF5=OFF`.** Before any
   persistent format change, use an exact range reader with a precomputed allowlist
   for `tools/test/testfiles/tst_onion_objs.h5.onion`. Pin the two fixture hashes
   below. Assert `S=32`, `O=6064`, `H=24855`, `L=140`, `N=6`; records start at
   `4125,7908,10879,13762,18329,22212`, lengths `2623,2623,2643,2643,2643,2643`.
   All six EOFs are 9016, entry counts `127,127,128,128,128,128`, raw parents
   `0,0,1,2,3,4`. Check both numbering directions, including selection 0 and
   rejection of 7. Logical byte 8928 maps to physical 61. The union of permitted
   metadata is 15,998 bytes; assert actual coverage and no other ranges or writes.
   Exercise all four classes with negative cases below, including a corrupt
   **unselected** record. No HDF5 headers, linked library or stock helper.
2. **Deterministic wire cases.** Generate fixed bytes with an independent writer,
   fixed timestamps, parameters and seed. Record SHA-256, size, revision, expected
   map/bytes or precise error and affected offset. Damage each signature and each
   of the five Fletcher fields separately; repair outer sums for inner faults.
   Recompute all sums for semantic mutations. Include odd comments split across
   reads, lock, alignment flag, unknown bits/versions, geometry limits and
   disagreement, truncated prefixes/tails, length overflow, overlapping intervals,
   short final slice, incorrect numbering, duplicate/descending/misaligned starts
   and `a == E`. Use a sparse mock with distinct high and low addresses above
   4 GiB, high origin and physical offset, and a forged high history-size word
   that must not truncate to a valid low length. Use the byte oracle, not the
   stock decoder, for these width tests. Generate two records where the second
   omits a page present in the first. Check that the second map omits it and
   the engine returns base bytes or zeros, never the earlier sidecar slice.
3. **Codec and traffic.** Pin v1 golden bytes and IDs, retain negative v1 tests,
   and test v2 golden descriptor IDs, min/max lengths, CRCs, version/count/kind
   conflicts, bad padding, wrong bindings, mixed trees and a v1 interior root.
   Exercise raw and typed reads; move raw oversize guards from 9,660 to 14,828,
   retaining v1 typed rejection at 9,660. Extend `tests/engine/counted_store.hpp`
   to log exact source, version, offset, length and all put attempts. With refs
   disabled prove zero base ranges, zero page payload reads, zero pack/ref puts
   and only node/commit receipts for trusted import. Rejected inputs issue no
   puts. Inject receipt failures and isolate fixture setup, verification and
   subsequent export from this trace.
4. **Independent R5 comparison.** Import 0 through 6 separately. Compare complete
   `export_commit` lengths and bytes to the original `.h5` for 0 and to fresh
   read-only stock Onion streams for 1 through 6. Set an explicit revision and
   page size on the Onion FAPL; use public `H5FDopen`, `H5FDget_eof`,
   `H5FDset_eoa` to that EOF, bounded `H5FDread` and `H5FDclose`. Do not use
   HDF5 dataset reads as a byte oracle. Independently reopen each standalone
   export with `sec2` and compare objects, attributes and dataset values against
   expected logical contents. Repeat for generated valid HDF5 cases: real base,
   scratch creation with marker (stock only), sparse gaps and partial EOF. Test
   absent, short, long and placeholder bases separately. Include `E < O` with
   nonzero canonical bytes beyond `E` and verify that growth hides them. Test
   zero-origin revision 0 rejection and positive revisions with no base access.
   Never feed malformed inputs to stock. For synthetic byte-only cases compare with independently
   generated flat images, not a second use of the parser.
5. **Damage and descendants (R3a/R3b).** Remove or shorten each source, return a
   wrong version at the same size after successful verification, then corrupt
   a payload without changing its length. Test missing
   digests, verified mismatch, the trusted limitation, changing bytes between
   requests and unchanged read buffers on failure.
   Cover a mapped page over nonzero base and one over a hole. Fork, pin, edit,
   flush, reread, shrink and regrow across mapped and base boundaries. Seed
   nonzero hidden slack and exercise same-page, gapped and truncate growth.
   Compare against a flat byte trace in session and after publish in a fresh
   process. Stock Onion has no truncate callback. Verify the old pin and source
   hashes, untouched neighbours, mixed native/external reads, and replacement
   of the last external slot. A fork alone writes only a ref.
6. **Handoff to map policies and S3.** Generate two SHA-256-recorded 4 KiB fixtures with the
   same fully indexed, logically aligned 1 MiB span. In one, all 256 slices
   follow at stride 4096 in logical order in one sidecar; in the other, break
   adjacency. Both use page slots at import. Only the first is eligible for map policies;
   no repacking, payload inspection or type inference. Test demotion without
   copying 255 neighbours. Other page sizes stay page-mapped. For S3 stage raw
   fixtures and immutable-key snapshots unchanged on S3 to preserve IDs. Run
   direct imports with only `nodes/*` and `commits/*` uploads, record their IDs
   (exact versions change bindings; fresh operations also change IDs), then
   open exact IDs read-only and repeat pin, range and export checks. No remote
   writable sessions or ref writes until the charter's consistency, atomic
   conditionals, permanently non-reusable tokens and fault probes qualify them.

| Fixture in `tools/test/testfiles` | Bytes | SHA-256 |
| --- | ---: | --- |
| `tst_onion_objs.h5` | 6064 | `fbdf0486bd68aceeddd29356a5efde8dd5ad6c3c6316521ee04404afeb770c4d` |
| `tst_onion_objs.h5.onion` | 24995 | `c9ca24b7fe57639d32667f4f465e976028b79246b4759ea60ef2e10877a0a957` |
