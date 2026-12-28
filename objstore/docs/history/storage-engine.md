# M2: Storage engine specification

> **Historical archive.** This is the original `storage-engine.md` as it stood before the
> documentation was rewritten. It is kept for the record and is not maintained.
> For current information, read [the current storage-engine.md](../storage-engine.md).
> Links to the other archived guides stay inside this `history/` directory.

The engine presents one byte address space over immutable objects. A writer sees its own latest
bytes. Other sessions see only the snapshot they opened. For the same sequence of byte operations,
a published snapshot must export exactly the contents and length of an ordinary file, without
copying untouched base pages or changing earlier snapshots.

This is the design and acceptance plan, not a report of passing M2 tests. The
[charter and RFC revisions](../../README.md#reproducibility-record) govern the experiment. M2 covers
the byte and base-object cases of R1, R2, R3a and R3b and the final size check of R4. The
[M1 format](store-format.md) and [typed store API](../../include/objstore/store_io.hpp) are unchanged.

## 1. Scope and invariants

The C++23 engine links to `objstore_store`, not HDF5. Use `object_store_t` and M1 typed I/O only;
never open backend paths or manipulate store files directly. A standalone export sink and the
independent reference file are outside the store. No garbage collection, concurrent calls on one
session, or general page cache in M2. The VFD and HDF5 close protocol belong to M3, Onion to M4,
the durable intent journal and recovery to M5, adaptive extents to M6 and S3 to M7.

| Quantity | Initial value | Meaning |
| --- | --- | --- |
| End of allocation (EOA) | 0 on **every** open | Exclusive session I/O limit. Never persisted. |
| End of file (EOF) | `commit.eof` | Logical length, not object size. A write may extend it. |
| Base cutoff `B` | `commit.base_limit` | Only unmapped bytes below `B` can come from the base. Never increases. |
| `mask_from` | `ceil_page(EOF)` | First page whose inherited mapping is hidden. Never increases within this session. |
| Overlay | Empty | At most one current dirty page or staged slot per page index. |

Always maintain `0 <= B <= EOF` and `B <= base.size` when a base exists; `B = 0` without one.
The overlay overrides the mask. A shrink discards a suffix, so one page cutoff plus the overlay is
sufficient even after repeated shrink, regrowth and sparse rewrites. The cutoff is not persisted:
publication removes discarded entries from the new tree and persists `B`.

`set_eoa` changes **only** EOA. `truncate` reconciles EOF to EOA. `flush` stages data without
truncating. Only explicit publication can advance the branch. The engine never combines those
operations implicitly. A clean publication can stage outstanding dirty pages.

## 2. Interface and ownership

Proposed surface in `include/objstore/engine.hpp` (namespace `objstore`; private data omitted).
Use `src/engine/` for implementation, `tests/engine/` for tests and `objstore_engine` for the build target.

```cpp
enum class reason_t : std::uint8_t {
    none, overflow, beyond_eoa, bad_state, read_only, bad_config, sticky_error,
    eoa_ne_eof, upload_failed, conflict, ref_pre_cas, cas_lost, cas_unknown
};
struct engine_error_t { errc_t code; reason_t reason; std::string message; };
template <class T> using eresult_t = std::expected<T, engine_error_t>;
struct engine_config_t {
    std::uint64_t pack_target_bytes = k_default_pack_target;
    base_verify_t base_verify = base_verify_t::off;
    std::size_t node_cache_max = 1024; // decoded nodes; zero disables caching
};
enum class session_state_t : std::uint8_t { open, refused, published, lost, unknown, aborted };
enum class publish_status_t : std::uint8_t { published, lost, unknown, refused };
struct publish_result_t {
    publish_status_t status;
    sha256_t commit_id;
    ref_head_t head;
    engine_error_t error;
};
struct genesis_spec_t {
    std::string branch;
    std::uint8_t page_log2 = 12;
    std::optional<commit_base_binding_t> base;
    std::string provenance;
};
using sink_t = std::function<result_t<void>(std::span<const std::byte>)>;

publish_result_t create_genesis(object_store_t &, const genesis_spec_t &);
publish_result_t fork_branch(object_store_t &, const sha256_t &commit, std::string_view new_branch);
eresult_t<void> export_commit(object_store_t &, const sha256_t &, const engine_config_t &, const sink_t &);

class session_t {
    session_t() = default;
  public:
    session_t(const session_t &) = delete;
    session_t &operator=(const session_t &) = delete;
    using opened_t = eresult_t<std::unique_ptr<session_t>>;
    static opened_t open_commit(object_store_t &, const sha256_t &, const engine_config_t &);
    static opened_t open_branch_read(object_store_t &, std::string_view, const engine_config_t &);
    static opened_t open_branch_write(object_store_t &, std::string_view, const engine_config_t &);
    eresult_t<void> set_eoa(std::uint64_t);
    eresult_t<void> read(std::uint64_t addr, std::span<std::byte> out);
    eresult_t<void> write(std::uint64_t addr, std::span<const std::byte> in);
    eresult_t<void> truncate();
    eresult_t<void> flush();
    publish_result_t publish();
    eresult_t<void> abort();
    session_state_t state() const noexcept;
    std::optional<engine_error_t> sticky_error() const;
    std::uint64_t eoa() const noexcept;
    std::uint64_t eof() const noexcept;
    std::uint64_t base_limit() const noexcept;
    const sha256_t &pinned_commit() const noexcept;
    struct stats_t { std::size_t dirty, staged; std::uint64_t mask_from; std::size_t packs_uploaded; };
    stats_t stats() const;
};
```

The caller keeps the store alive longer than its sessions and serializes access as M1 requires.
A session owns its configuration, branch name, pin, overlay, node cache, `pack_header_cache_t`
and `base_verify_state_t`. Borrow buffers and sinks only during calls. Destruction releases memory;
it never flushes, mutates a ref or deletes immutable objects, even after an unknown result.

**Genesis.** Default to 4 KiB native pages. Reject `page_log2` outside M1's 5 to 16 before shifting.
Without a base, set EOF and `B` to zero. Otherwise require a key guaranteed immutable or an exact
retained version. Use `stat_external` to check the binding and size before creating the commit.
An unversioned local key must remain immutable by contract; a digest alone cannot pin a mutable
path. Set EOF and `B` to the bound size. In both cases write an empty map, no parent, the supplied
branch and provenance, a fresh nonzero `op_id` and `external_pack_count = 0`. Use `write_commit`
then `create_ref`; never upload base pages. An existing branch is not overwritten.

**Open.** `open_commit` pins an exact id read-only. Branch opens call `read_ref` once, then pin its
`tip_commit_id` with `read_commit`. Convert binary ids to hex where required by M1. Fail on missing
or invalid input, never open a new empty file on error. Only `open_branch_write` yields a writer.
It saves the entire `loaded_ref_t` including the opaque token and never refreshes it. The branch
being opened can differ from the creation branch in the commit after a fork. Validate the writer's
pack target against the pinned page size. Initialize session values as in section 1.

## 3. Geometry and checked ranges

Let `L = commit.page_log2`, `S = 1ULL << L`, `p = x >> L`, `d = x & (S-1)` for absolute offset
`x`. Page indices satisfy `p < 2^(64-L)`. Use unsigned 64-bit endpoints and half-open intervals.
After state and mode checks, reject an unrepresentable length or `n > UINT64_MAX - a` as `overflow`
before computing `a+n`. Then reject `a+n > EOA` as `beyond_eoa`. Neither check performs I/O,
changes data or sets a sticky error. A zero-length operation at `a <= EOA` succeeds immediately,
even above EOF: it does not extend EOF. A failed read leaves the caller's buffer unchanged.

Use `min(S-d, remaining)` for splits and `ceil_page(E) = (E >> L) + ((E & (S-1)) != 0)`.
Do not form `(p+1) << L` at the upper boundary. Check buffer sizes and conversions before
allocation. Do not shift a 64-bit integer by 64, even to compute a tree's upper bound.

## 4. Persistent radix map

Fan-out is 256. A tree of height `h` from 1 to 8 has root level `h-1`. Slot `k`'s level is
best understood by its lookup rule: at level `k` select `(p >> (8*k)) & 255`. Level zero holds
page slots `(pack_id, byte_offset)`; higher levels point to child nodes. The empty tree has
height zero and all-zero root id. Never encode an all-empty node.

- **Lookup.** If `h == 0` or (`h < 8` and `p >> (8*h) != 0`), return unmapped without a node
  read. Otherwise descend using `read_node` and a bounded cache keyed by immutable id. Check the
  expected level even on hits. Reject occupied prefixes outside the page index domain as corrupt
  when encountered. An empty slot means unmapped. A node error is not an empty slot.
- **Rebuild.** Apply a suffix trim at `mask_from` first, then install the sorted staged page slots.
  Drop fully trimmed subtrees without following their old child ids and keep wholly unaffected ids.
  Start with an empty node cache. Verify inherited nodes visited on edit and trim paths through
  `read_node` in this rebuild, even when the edit reproduces an identical id. An unchanged parent
  does not prove that an edited child exists. Refuse if a required inherited node cannot be read.
  For fully trimmed subtrees, reconstruct complete canonical nodes from edits alone and check each
  computed id bottom-up with `read_node`. Only in this case may `not_found` lead to restoration
  from the reconstructed bytes. Reuse intact nodes without a PUT; refuse short or corrupt nodes.
  Neither check descends into unrelated branches.
  The trim itself follows at most one boundary path. Group edits by prefix. Grow by wrapping the
  old nonempty root in slot zero of higher parents when needed. Prune empty children. Apply all
  edits before persisting: write changed reachable nodes bottom-up with `write_node` once per
  affected path prefix, not once per edit. Never rewrite an unchanged node or emit temporary roots.
- **Canonical root.** Collapse a root with only a child in slot zero until this no longer applies.
  For highest mapped index `m`, height is `max(1, (bit_width(m)+7)/8)` with integer division.
  Identical page slots yield identical root ids regardless of edit order. Identical file bytes alone
  need not do so: packing can differ. Changing one leaf slot to a new pack id at unchanged height
  four writes four nodes and leaves all sibling subtrees shared.

## 5. Session states and errors

Getters work in every state. The list of other permitted operations is exhaustive.

| State and mode | Permitted calls besides getters |
| --- | --- |
| open, writer | `set_eoa`, `read`, `write`, `flush`, `truncate`, `publish`, `abort` |
| open, reader | `set_eoa`, `read`, `abort` |
| refused | `read`, `set_eoa` for inspection only, `abort` |
| published, lost, unknown, aborted | none |

Disallowed calls on an open reader give `read_only`; otherwise they give `bad_state`. A disallowed
`publish` returns status `refused` with that reason. Neither case changes state. An allowed `abort`
discards private changes and enters `aborted` without store I/O. Ordinary I/O and `set_eoa` preserve
state. The first operational error during a writer's `write`, `flush` or `truncate` is sticky. A later
successful operation cannot clear it. Argument checks and plain reads do not set this flag.

For an allowed `publish`, check sticky error first, then `EOA == EOF`, **before any upload**.
On a mismatch do not truncate, repair or retry. The writer can inspect the refused session, but must
abort and open a new one to publish. The mismatch alone is not a sticky error.

| Event | Result status and new writer state | Reason | M1 code |
| --- | --- | --- | --- |
| Earlier sticky error | refused | `sticky_error` | first stored code |
| Final EOA differs from EOF | refused | `eoa_ne_eof` | `invalid_argument` |
| Immutable key has different bytes | refused | `conflict` | `conflict` |
| Other upload failure | refused | `upload_failed` | writer's code |
| Other preparation or lookup failure | refused | `none` | underlying code |
| Ref `failed_pre_cas` | refused | `ref_pre_cas` | `write_ref_result_t.err` |
| CAS `ok` | published | `none` | `ok` |
| CAS `lost` (definite first-send refusal) | lost | `cas_lost` | `precondition_failed` |
| CAS `unknown` | unknown | `cas_unknown` | `uncertain` |

`overflow`, `beyond_eoa`, `bad_config`, `bad_state` and `read_only` use `invalid_argument`.
Preserve M1 error messages and codes with reason `none` unless otherwise specified. Use `bad_config`
for invalid genesis geometry or a writer target too small for one page. Genesis and fork use the same
result mapping without a session transition. Return the exact attempted head and commit id for
published, lost and unknown; zero both on refusal. A lost CAS did not change the ref. An unknown
CAS may have done so. Never retry, rebase, claim rollback, or infer success from the attempted head.

## 6. Byte operations

### Read and effective mapping

After validating the **entire** request, assemble a scratch result in page-sized pieces. For each
byte `x` use the first applicable rule:

1. At or above EOF return zero, even in the middle of a mapped page. Do not consult the store.
2. Use the current dirty or staged page if present.
3. If `p >= mask_from`, return zero without radix lookup.
4. Consult the pinned map. If mapped, return the verified pack byte.
5. Otherwise read only the intersection below `B` from the pinned base. Return zeros for the rest.

Copy to the caller only after complete success. For staged and committed slots use `read_pack_page`
with the pinned page size, header cache, size check and per-page checksum. For base bytes pass the
binding, `base_verify` and per-open state to `read_base_range`. M1 always checks size; verification
on also checks a recorded digest when present. A missing, short or detectably corrupt required
object fails the operation. Never continue to a lower-priority source on failure.

For boundary decisions, **mapped** means an overlay page, otherwise an unmasked committed mapping.
A masked page without a replacement is unmapped. An overlay replacement above the cutoff counts
as mapped. Materializing a boundary means preserving its visible prefix and zeroing its suffix in a
new full dirty copy. Never materialize a base-only or implicit-zero boundary just to zero its tail.

### Write

Resolve against the pre-call EOF, not the public EOA gate, after validating the caller's range.
This preserves bytes beyond a temporarily lowered EOA in a partially overwritten page.

1. Before extending past an unaligned old EOF, materialize its mapped boundary with the old slack
   zeroed. This also applies if the write starts on a later page and leaves a gap.
2. Replace fully overwritten pages directly. For partial pages resolve old bytes below EOF, start
   the rest at zero and apply the patch. If the patch touches the old boundary, zero first, then
   patch. A partial rewrite of a masked page starts from zeros, not its discarded contents.
3. Install all prepared pages together, superseding their staged slots. Set `EOF = max(EOF, a+n)`.
   Do not raise `B` or `mask_from`. An operational failure installs nothing and is sticky.

### Truncate

Prepare any boundary copy against the old view before applying changes. On failure retain the old
overlay, EOF, `B` and mask, record the sticky error and leave EOA as set by the caller.

- **Shrink to `E = EOA < EOF`.** Drop dirty and staged entries at `p >= ceil_page(E)`. Set
  `mask_from = min(mask_from, ceil_page(E))` and `B = min(B, E)`. If `E = p*S+r`, `0 < r < S`,
  materialize a mapped boundary page `p` with `[0,r)` preserved and `[r,S)` zero, superseding any
  staged copy. For an unmapped boundary clipping `B` suffices. Set EOF to `E`.
- **Grow to `EOA > EOF`.** Materialize an unaligned mapped old EOF boundary with its suffix zeroed.
  Keep `B` and the mask unchanged. Then set EOF to EOA. No gap pages are allocated.
- **Equal.** Do nothing.

### Flush

Sort dirty pages by increasing logical page number. With target `T >= 64+S+4`, pack at most
`min(floor((T-64)/(S+4)), 2^(28-L))` pages per object. This includes header and checksums in the
target and enforces M1's 256 MiB payload limit. The default 16 MiB target fits 4091 pages of 4096
bytes. Call `write_pack` for each group. Only after a verified receipt replace those dirty pages
with staged slots `(pack_id, 64+k*S)` for zero-based ordinal `k`. The checksum table follows **all**
payloads. Read staged data through M1. A failed group stays dirty, prior groups remain staged,
the error is sticky and processing stops. No dirty pages means no writes. A superseded slice does
not invalidate the rest of its pack. Never reclaim orphan objects in M2.

## 7. Publication, fork and export

A failed plain pack read is not sticky. The writer remembers the suspect pack id until the
transaction ends, even after a successful read, replacement or trim. After the section 5 checks,
stage any remaining dirty pages as in `flush`. Before rebuilding the tree, use `read_pack_page`
with a fresh header cache to check each distinct `(pack_id, byte_offset)` still staged for a
suspect pack. This includes aliases from separate flushes and other offsets in the same pack.
A missing, short or malformed pack fails the check for any surviving slice. An isolated payload
fault in a discarded slice does not prevent reuse of a verified sibling. On failure refuse with
the underlying code and reason `none`, without attempting a ref update.

This bounded check reads no unrelated packs and does not scan inherited mappings. It cannot
exclude inherited aliases of damaged bytes or certify the integrity of the whole snapshot.

Rebuild from the pinned root as in section 4. Use `write_commit` with `parent_id` equal to the pin,
a fresh nonzero `op_id`, the writer's branch, inherited page size and base binding,
`external_pack_count = 0`, final EOF, reduced `base_limit`, root and height. Verify all receipts through M1 before calling
`advance_ref(branch, loaded_ref, commit_id)` exactly once. There is no branch update on a preparation
failure. Old roots and old pack slices remain readable.

`fork_branch` validates the source via `read_commit`, then uses `create_ref(new_branch, commit)`.
It writes no commit, node, pack or base bytes. For a fork or genesis, creation requires absence;
for an advance M1 uses the original version token. Apply the outcome table in section 5.

`export_commit` opens an internal reader by id, sets EOA to EOF and streams `[0, EOF)` in order
through the same read path, in chunks of at most 1 MiB. Emit no page padding. Stop on the first
read or sink failure. A partial prefix is not a valid file; a file sink must discard it.

## 8. Reference trace T1

Use distinct nonzero patterns. For absolute byte offset `x`, `base(x) = 1 + ((37*x + 11) mod 127)`.
For write number `k` starting at 1 and byte index `i` starting at 0 in that write,
`wr(k,i) = 128 + ((53*k + 29*i + 5) mod 128)`. For example `base(0)=12`, `base(12288)=8`,
`wr(1,0)=186`, `wr(2,0)=239`. Use a 16384-byte base, `S = 4096`, default pack target and branch `main`.
The checksums below are independent reference values, not engine test results.

| Step | Operation | Required result |
| --- | --- | --- |
| 1 | Create base genesis, open branch writer | EOA 0, EOF and `B` 16384, height 0 |
| 2 | `SET_EOA 16384` | EOF and `B` unchanged |
| 3 | `WRITE 4090 32` with `wr(1,i)` | 6 bytes in page 0, 26 in page 1 |
| 4 | `FLUSH` | Pack A has pages 0 and 1, 8264 bytes. No dirty pages or ref update. |
| 5 | `READ 4080 64` | 10 base bytes, 32 written bytes, 22 base bytes |
| 6 | `SET_EOA 5000` | EOF still 16384 |
| 7 | `TRUNCATE` | EOF and `B` 5000, `mask_from` 2. Page 0 staged, page 1 dirty with `[904,4096)` zero. |
| 8 | `SET_EOA 16384` | EOF still 5000 |
| 9 | `READ 4990 100` | 10 base bytes then 90 zeros |
| 10 | `TRUNCATE` | EOF 16384, `B` 5000 |
| 11 | `WRITE 9000 17` with `wr(2,i)` | Page 2 starts from zeros. Pages 1 and 2 dirty. |
| 12 | `FLUSH` | Pack B has pages 1 and 2, 8264 bytes. Slots: 0 at A:64, 1 at B:64, 2 at B:4160. |
| 13 | `PUBLISH` | C1 has parent genesis, EOF 16384, `base_limit` 5000, height 1, slots 0 to 2 only. Ref advances once. |
| 14 | Exit writer process, reopen C1 in a new process | EOA 0, EOF 16384, `B` 5000 |
| 15 | `SET_EOA 16384` | Check reopened session reads against the reference. |
| 16 | `EXPORT` C1 | Exactly 16384 bytes, equal to the reference file. |

| Reference bytes | SHA-256 |
| --- | --- |
| Original base | `b18236e5186d9eab4c3a5955f8a5d193d4d998bdd04335e27f97f90ec9db571b` |
| Step 5 | `ec18200236eca7fdff064f9104d4abe43d6a97353c0ecfc68e1c99bdcf1c4fbd` |
| Step 9 | `574c235e2549cc0e140ec1fbf9be824cd23b1ca1da16ca785955f86444caf478` |
| C1 export | `a376499950b63ee5cdf9aac9cbb8d2e3b58102197466ba954d63ce2f4b50e5eb` |
| C2 export in T2 | `56aa8adb09f66f1cf0547b7b8ab6b7aee29dac214b11222499c842d497423e30` |

C1 keeps base bytes in `[0,4090)` and `[4122,5000)`, with the two writes at `[4090,4122)` and
`[9000,9017)`. All other bytes are zero. Inspect the root as well as the bytes: **page 3 must be
unmapped**. If publication incorrectly retains the original base limit, only `[12288,16384)`
reveals the defect. Page 1's suffix is protected by a mapping. Count two packs, one node, one
commit and one branch advance after genesis.

In a separate test after step 6, `READ 4990 20` must fail with `beyond_eoa` and leave a sentinel
buffer intact. `READ 4990 10` succeeds. Keep this error out of the positive publication trace.

## 9. Acceptance tests

Use independent fixtures unless explicitly continuing a trace. Set EOA before session I/O on each
open. Test damage through a store decorator or controlled test fixtures, not production backend access.

- **T1: reference and restart.** Run section 8 twice in fresh stores. Compare bytes, pack ids and
  root ids, not commit ids or tokens: operation ids and generations are fresh. Separately exit after
  staging without publishing. A new process opening the branch must still see genesis.
- **T2: inherited mapping.** Open a writer at C1. `SET_EOA 6000`, `TRUNCATE`, `SET_EOA 16384`,
  `READ 9000 17` gives zeros because EOF is 6000. `TRUNCATE` to grow, then **repeat the read**.
  Now only the mask hides the inherited bytes. Publish C2. Verify `base_limit` 5000, slots 0 and 1
  only, one new pack with page 1 and no mapping for page 2. Reopen in a fresh process. Check C2's
  export and the original C1 export against section 8. Test variants that omit the mask or retain
  the old base cutoff must fail the corresponding T2 or T1 check.
- **T3: refusal.** On a clean C1 writer set EOA to 8000 without truncating. Publication must return
  `refused` with `eoa_ne_eof`, no store writes, unchanged ref and token and no sticky error. Inspection
  works, retry and mutation fail, abort succeeds. Repeat with EOA above EOF. Separately fail a pack
  upload during flush, then let a later flush succeed. Publication still refuses with `sticky_error`.
  Inject a conflict and a ref failure before CAS separately. Check every transition in section 5.
- **T4: integrity.** Independently remove, shorten and corrupt a required commit, node, pack and
  base with cold caches. Require open or the affected read and export to fail without fallback.
  Missing C1 leaf: `not_found`. Flip a page 1 payload byte in pack B: page 1 gives `corrupt`, page 2
  still works. Remove the last four bytes instead: both pages give `short_object`, page 0 works.
  Shorten the genesis base by one byte: `short_object`. For same-size base corruption, record a
  digest and enable verification: `corrupt`. In trusted mode the flipped byte is returned. Every
  failed read leaves output untouched, including a failure on the second page of a request.
- **T5: isolation.** Pin a reader and two writers by branch at C1. One writer publishes C2 as in T2.
  The old reader still sees C1; a new reader sees C2. The second writer, with EOA 16384 and a distinct
  write, loses its single conditional update. Check `lost`, no retry and no change to C2.
- **T6: fork.** Count zero `put_immutable` calls and exactly one `put_ref` with `if_none_match_star_t`.
  The new branch reads C1. A duplicate fork loses. Write through the fork and verify the original
  branch is unchanged. Inject `unknown` for both creation and advance: one ref attempt, exact
  attempted head, no retry or rollback.

### Boundary and structure cases

| Case | Check |
| --- | --- |
| N1 | Read and write at `UINT64_MAX-3` with length 8 fail before I/O. |
| N2 | A write ending one byte beyond EOA fails without changing any page. |
| N3 | Zero length succeeds at EOA, fails above EOA and never extends EOF. |
| N4 | Lower EOA to 5000 on the base, overwrite byte 4999, raise EOA without truncating. Bytes 5000 to 8191 survive; EOF stays 16384. |
| N5 | Build a mapped page with nonzero slack and EOF 100 via M1. With EOA 200, `[100,200)` reads zero. Grow to 4096 and verify zeros again. Repeat by writing beyond page 0 rather than truncating. |
| N6 | Target below `64+S+4` or invalid genesis geometry gives `bad_config`. |
| N7 | `L=5`, no base, EOF and EOA 9600, height 1. Reading page 299 returns zero without any store reads. |
| N8 | Shrink to zero and publish: zero height, zero root and `B=0`. Test an empty genesis too. |
| N9 | At 4 KiB, target 12364 splits seven dirty pages into 3, 3 and 1. Default target holds 4091 pages (16773164 bytes); 4092 split. |
| N10 | Fail resolution of a partial write or truncate boundary. No new page or partial trim is installed; the error is sticky. |
| N11 | Shrink and regrow a base-only page spanning `B`. Verify prefix and zero suffix before and after publication with an empty map. |
| N12 | Rewrite a masked page, flush, shrink through that page, regrow and flush again. Only the latest surviving prefix remains. |

Compare radix edits with a `std::map` of slots around 255/256, 65535/65536, `2^32` and the highest
legal index for `L = 5` and 12. Test wrong levels, invalid high prefixes, identical slots built in
different orders, root growth and collapse, pruning and the four-node update in section 4.

### Replay and randomized testing

Use a bounded flat byte vector with a separate EOA. Shrink resizes it; growth and write gaps fill
with zeros. Flush does not change bytes. Keep independent copies of published vectors by snapshot.
Neither the model nor the ordinary reference file may use engine page, mask or lookup logic.
Compare sizes after each operation, every requested read, and entire exports at reopen, not only hashes.

Use `splitmix64` seeds 1 through 32 with at least 1024 mixed operations each. Include reads, writes,
allocation changes, truncation, flush and publication. At least every 256 operations, explicitly
truncate to reconcile sizes, publish, save the reference bytes and reopen with EOA zero. For deliberate
mismatches require refusal, abort, reopen and restore the last **published** vector, not the refused
changes. Record the seed and concrete operations including payloads. Support `OBJSTORE_SEED` and
trace replay. On failure report the prefix through first divergence, lengths and first differing byte.

## 10. Implementation and verification order

1. Define the interface, session state, build target and checked address helpers.
2. Build the independent flat model and replay runner. Reproduce the five reference hashes before
   using the engine. Cross-check with a temporary file using positional reads and writes, explicit
   truncation, and zero padding at EOF within the separately enforced EOA.
3. Implement and test persistent lookup, path copying and pruning against the slot model.
4. Implement genesis, pinning, `set_eoa` and reads. Check base-only and empty snapshots.
5. Implement writes and compare partial updates with the independent model.
6. Add pack staging and flush. Verify read-back and pack boundaries.
7. Add truncation, slack handling and masks. Run the first twelve steps of T1.
8. Add explicit publication, fork, export and restart. Run T1 through T6.
9. Run fault injection, boundary cases, isolation and seeded differential traces.
10. After successful out-of-tree builds run full CTest both without HDF5 (`OBJSTORE_WITH_HDF5=OFF`)
    and with the M0 and M1 suites enabled. Run Valgrind with child tracing, per-process logs and
    descriptor checks. Record commands, versions, seeds and results separately as exit evidence.

## 11. Limits

Dirty memory grows with changed pages until flush. Atomic reads require a scratch buffer as large
as the request. Export bounds each request but metadata caches still consume memory. With a digest
and verification enabled M1 hashes an unversioned base on every range read. Orphan packs accumulate.
The engine reports an unknown publication outcome but does not resolve it in M2.

The error and atomicity guarantees above apply to returned errors. M2 does not translate C++
allocation exceptions (such as `std::bad_alloc` or `std::length_error`) into engine errors or
promise rollback after an exception. Discard the affected session rather than resuming it. If an
exception escapes a call that can update a ref, treat the outcome as unknown, not as a refusal.
