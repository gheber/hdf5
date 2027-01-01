# Storage engine reference

The storage engine presents one byte address space over immutable objects. A writer sees its own
latest bytes. Every other session sees only the snapshot it opened. After the same sequence of
byte operations, a published snapshot exports exactly the contents and length of an ordinary file.
Publication does not copy untouched base pages and does not change earlier snapshots.

This page describes the code in `include/objstore/engine.hpp` and `src/engine/`. It is the current
reference. The first version of this page was a design plan written before the code existed. It is
kept unchanged, with a historical notice, in the [archived original](history/storage-engine.md).
The [charter and RFC revisions](../README.md#reproducibility-record) govern the experiment.

- [Architecture](architecture.md#example-one-byte-changed): follow one byte from a file offset to a pack and back.
- [Transactions](transactions.md): the caller's close and publication protocol.
- [Performance](performance.md) and [benchmark results](benchmark-results.md): tuning choices and measurements.

- [Store format](store-format.md): the object encodings and the typed store API in
  [`store_io.hpp`](../include/objstore/store_io.hpp). The engine uses them and does not change them.
- [Publication and recovery](publication-recovery.md): the journal, unknown outcomes, `reconcile`,
  `retry_exact` and `detach`.
- [Verified pages in a pinned reader](verified-page-cache.md) and
  [concurrent cold pack reads](history/concurrent-cold-pack-reads.md): measurements of the reader caches.
- [Transactional VFD](transactional-vfd.md) and [read-only VFD](readonly-vfd.md): the HDF5 adapters that sit on
  top of this engine.

## 1. Scope and invariants

The engine is C++23 and links to `objstore_store`, not to HDF5. It uses `object_store_t` and the
typed I/O of the store format. It never opens backend paths and never edits store files directly.
The engine has no garbage collection and no general write cache. A session accepts one call at a
time. The HDF5 close protocol belongs to the transactional VFD. The build target is `objstore_engine`.

Each session keeps these values:

| Quantity | Initial value | Meaning |
| --- | --- | --- |
| End of allocation (EOA) | 0 on **every** open | Exclusive limit for session I/O. It is never persisted. |
| End of file (EOF) | `commit.eof` | Logical length. It is not an object size. A write can extend it. |
| Base cutoff `B` | `commit.base_limit` | Only unmapped bytes below `B` can come from the base. It never increases. |
| `mask_from` | `ceil_page(EOF)` | First page whose inherited mapping is hidden. It never increases in a session. |
| Overlay | empty | At most one dirty page or one staged slot for each page index. |

`0 <= B <= EOF` always holds. When a base exists, `B <= base.size`. Without a base, `B = 0`.

The overlay overrides the mask. A shrink discards a suffix of the file. Therefore one page cutoff
plus the overlay is enough, even after repeated shrink, regrowth and sparse rewrites. The cutoff is
not persisted. Publication removes the discarded entries from the new tree and stores `B`.

Four operations change four different things, and the engine never combines them:

- `set_eoa` changes only EOA.
- `truncate` makes EOF equal to EOA.
- `flush` uploads dirty pages into packs. It does not truncate and does not move a branch.
- `publish` is the only call that can move a branch. It also stages any dirty pages first.

## 2. Interface and ownership

`include/objstore/engine.hpp` is the definition. Everything is in namespace `objstore`.

**Free functions**

| Function | Purpose |
| --- | --- |
| `create_genesis(store, journal, spec)` | Create the first commit and the branch ref. |
| `fork_branch(store, journal, commit, new_branch)` | Create a branch ref at an existing commit. |
| `export_commit(store, commit, config, sink)` | Stream `[0, EOF)` of a commit to a sink, in order. |
| `export_commit_parallel(store, commit, config, width, sink, segment_bytes)` | The same bytes as `(offset, bytes)` pieces from several threads. |

**Session factories and calls.** A `session_t` is made by one of three factories and is held in a
`std::unique_ptr`. It cannot be copied.

| Call | Purpose |
| --- | --- |
| `open_commit(store, id, config)` | Pin an exact commit. The session is a reader. |
| `open_branch_read(store, branch, config)` | Read the ref once, then pin its tip commit. A reader. |
| `open_branch_write(store, journal, branch, config)` | The same, plus a write session with a saved ref token. |
| `set_eoa`, `read`, `write`, `truncate`, `flush` | Byte operations. See section 6. |
| `publish`, `abort` | End a writer session. See sections 5 and 7. |
| `reconcile`, `retry_exact`, `detach` | Recovery after an unknown publication. See section 5. |
| `state`, `sticky_error`, `eoa`, `eof`, `base_limit`, `page_size`, `pinned_commit`, `stats`, `read_stats`, `index_stats` | Getters. They work in every state. |

`stats()` returns the number of dirty pages, the number of staged pages, `mask_from` and the
number of packs this session uploaded.

**Result types.** `eresult_t<T>` is `std::expected<T, engine_error_t>`. An `engine_error_t` holds an
store-format `errc_t` code, a `reason_t` and a message. The reason names the engine rule that failed. It is
`none` when the code and message come unchanged from the store layer. Section 5 lists the reasons.
`publish_result_t` holds a status, the attempted commit id and ref head, an error, the journal
operation id and, after an unknown delivery, the digest of the journaled intent.

**Configuration.** `engine_config_t` is copied into the session when it opens.

| Field | Default | Effect |
| --- | --- | --- |
| `pack_target_bytes` | 16 MiB | Target size of a pack object. Writers only. See section 6. |
| `base_verify` | `off` | `on` also checks a recorded base digest. See section 10. |
| `node_cache_max` | 1024 | Decoded nodes in the private node cache. Zero disables it. |
| `map_policy` | `fixed` | `hybrid` can create extents. `scoped` and `scoped_adaptive` opt into scoped maps. Readers follow the pinned commit. |
| `page_cache_max`, `page_cache_bytes`, `page_validation`, `page_locality` | 0, 0, `strict`, `normal` | Reader page cache. Both sizes are zero, so the cache is off. See section 10. |
| `pack_read_concurrency`, `hot_readahead` | 1, false | Optional S3 read optimizations. See section 10. |
| `shared_node_cache` | null | Second-level node cache shared by readers. See section 10. |
| `index_stats` | false | Collect bounded radix counters, private to the session. |

**Ownership.** The caller keeps the store alive longer than every session and every shared cache.
The caller serializes access as the store requires and serializes all calls that share one journal.
The journal is borrowed. It must outlive each publishing call and, for `open_branch_write`, the
session. A session owns its configuration, branch name, pin, decoded commit, overlay, node cache,
`pack_header_cache_t` and base verification states. A call borrows its buffers and sinks only for
the duration of the call. Destroying a session releases memory. It never flushes, never changes a
ref and never deletes an immutable object, even after an unknown result.

### Genesis and fork

`create_genesis` accepts a page size from 2^5 to 2^16 and uses 4 KiB by default. Other values give
`bad_config`. It also checks the branch name. With no base, EOF and `B` are zero. With a base, the
engine calls `stat_external` for the binding. A non-empty version must match. A size that is
smaller than the binding gives `short_object`. A larger size gives `corrupt`. An empty version is
the caller's promise that the key stays immutable. A digest alone cannot pin a mutable path. EOF
and `B` are set to the bound size. The commit has an empty map, no parent, a fresh nonzero
`op_id` and the supplied branch and provenance. The engine writes the commit and then creates the
ref. It never uploads base pages. An existing branch is not overwritten.

`fork_branch` reads the source commit with `read_commit` to prove it exists, then creates a ref
that requires absence. It writes no commit, node, pack or base bytes.

Both functions, and every other publishing call, persist the exact request in the journal before
it is sent. There is no path that skips the journal. A store without writable refs gives `refused`
with reason `ref_pre_cas` and code `unsupported` from `create_genesis` and `fork_branch`. All
publishing, including these two functions, also needs non-reusable ref tokens, and gives the same
result without them. `create_genesis` and `fork_branch` check only writable refs before they
prepare. The token check and the fenced-journal check happen later, when the request is submitted.
For genesis the commit upload comes before that check, so a refused genesis can leave an orphan
commit object in the store. `open_branch_write` makes both checks before it reads the ref.

### Opening a session

`open_commit` fails and never creates an empty file in its place when any of these is true:

- `hot_readahead` is set without `page_locality_t::probe` or without a direct S3 store that checks
  the pack size on every ranged GET (`bad_config`).
- `shared_node_cache` belongs to another store (`bad_config`).
- The commit is missing or invalid (the store's error code, reason `none`).
- The stored page size is outside 5 to 16 (`corrupt`).
- The commit has an Onion sidecar and `base_verify` is not `off`, unless it is `on` and the
  sidecar records a digest (`bad_config`).

`page_cache_bytes`, when nonzero, replaces `page_cache_max` with the byte budget divided by the
page size.

Branch opens call `read_ref` once and then `open_commit` on the tip. Only `open_branch_write`
makes a writer. It requires writable refs and non-reusable tokens, and a journal that is not
fenced. A fenced journal gives code `uncertain` with reason `journal_failed`. It saves the whole `loaded_ref_t`, including the opaque token, and never refreshes it. It
ignores `shared_node_cache`, and a writer never uses the page cache. It checks `pack_target_bytes`
against the pinned page size and gives `bad_config` when one page does not fit. The branch that
the writer publishes to can differ from the branch named in the pinned commit, for example after
a fork.

### Scoped creation and updates

Choose `engine_config_t::map_policy` on **each** `open_branch_write`. It controls what the
writer can build. Readers dispatch on the pinned commit version, not on the parent, the branch
name or a matching configuration option. A version is a format identifier, not a revision count.

| Commit version | Map | Writer policies |
| --- | --- | --- |
| 1 | Conventional, optionally over a base | `fixed` (default) or `hybrid`; either scoped policy can start from an empty native 4 KiB map. |
| 2 | Conventional with an Onion sidecar | `fixed` or `hybrid` |
| 3 | Scoped radix tree | `scoped` or `scoped_adaptive` |
| 4 | One scoped dense root, height 1 | `scoped_adaptive` only |

To start a scoped branch, use `create_genesis` with 4 KiB pages and no base. Neither scoped
policy accepts a node bundle, external binding, different page size or populated conventional
map (`bad_config`). An incompatible writer on a scoped tip gets `unsupported` with reason
`read_only`. Set EOA, write, and call `truncate` to include any trailing hole in EOF. Flush is
optional. Publish with EOA equal to EOF.

`scoped` writes a version 3 tree for a nonempty map. From an empty map or version 4,
`scoped_adaptive` tries a [dense root](store-format.md#version-4-scoped-dense-root) if every
page through EOF is mapped and the page count and encoding fit. A gap or size limit sends the
retained prefix and edits through the version 3 builder. A populated version 3 tree stays a tree
even if it later fits a dense root. If no mappings survive, both policies produce an empty
version 1 map, even for a nonzero EOF. That commit does not lock in a writer policy.

## 3. Geometry and checked ranges

Let `L` be `commit.page_log2` and `S = 1 << L`. For an absolute offset `x`, `p = x >> L` and
`d = x & (S-1)`. Page indexes are below `2^(64-L)`. All endpoints are unsigned 64-bit values and
all intervals are half-open. `page_geometry_t` can only be built for `L` from 5 to 16, so no shift
reaches 64.

A range check runs after the state check and in this order:

1. An unrepresentable length, or a length greater than `UINT64_MAX - addr`, gives `overflow`. The
   engine decides this before it forms `addr + len`.
2. `addr + len > EOA` gives `beyond_eoa`.
3. A length above the largest `std::vector` size gives `overflow`. This is the last check,
   because the engine needs a scratch buffer of that length.

None of these checks does I/O, changes data or sets the sticky error. A zero-length operation at
`addr <= EOA` succeeds at once, even above EOF, and it does not extend EOF. Above EOA it gives
`beyond_eoa`. A failed read leaves the caller's buffer unchanged.

Splits use `min(S - d, remaining)`. The page count of a length is `ceil_page(E) = (E >> L) +
((E & (S-1)) != 0)`. The code never forms `(p+1) << L` at the upper boundary.

## 4. Persistent radix map

Except for the version 4 dense root, the map is a 256-way radix tree keyed by logical page number. A tree of height `h` from 1 to 8 has
its root at level `h-1`. At level `k` the lookup digit is `(p >> (8*k)) & 255`. Level 0 holds page
slots. A page slot names a pack (or an external sidecar) and a byte offset. Higher levels point to
child nodes. A level-1 slot can instead be an extent that maps 256 consecutive pages. A writer creates extents
only for 4 KiB pages. The empty tree has height 0 and an all-zero root id. No node is ever
written with all slots empty.

**Conventional lookup.** If `h == 0`, or `h < 8` and `p >> (8*h) != 0`, the page is unmapped and the engine
reads no node. Otherwise it descends with `read_node_object`, which checks the object size and
SHA-256. The engine checks the node level on every step, even on a cache hit. An empty slot means
unmapped. A node that cannot be read is an error. It is never an empty slot. A node is rejected
as `corrupt` when it has the wrong level, is empty, or has an occupied slot whose prefix is
outside the page index domain. Leaf slots also need a valid binding. A native pack offset must be at least 64,
with `(offset - 64) % S == 0` and a nonzero pack id.

Conventional nodes use dense or bitmap encodings. A compact `X` leaf instead indexes a
dictionary of the packs it references, with the page count and complete checksum
table of each pack. The engine writes the dictionary when it fits in a node. A reader that uses it
can check a page without reading the pack header or trailer. The first time a pack id is seen, the
session remembers its dictionary fingerprint. A later leaf that disagrees is `corrupt`. See the
[compact leaf read contract](store-format.md#compact-leaf-read-contract-experimental-extension).

**Rebuild.** Publication supplies `radix_t::rebuild` with the pinned root, cutoff, policy, ledger and
sorted staged slots as edits. Rebuild applies the suffix trim at `mask_from` and the edits in one
pass:

- It starts with an empty private node cache.
- A subtree that lies wholly below the cutoff and has no edits keeps its old id. The engine does
  not read it and does not upload it. A subtree wholly at or above the cutoff is dropped without
  following its old child ids.
- Along every edited or trimmed path, the engine reads each inherited node through the verified
  reader. This applies even when the edit produces an identical id, because an unchanged parent
  does not prove that its edited child exists. A node that cannot be read makes the rebuild fail.
- Only one boundary path straddles the cutoff, so a trim reads at most one path.
- For a fully trimmed subtree that receives new edits, the engine rebuilds complete canonical
  nodes from the edits alone. It computes each node id bottom-up and probes it with a verified
  read. Only `not_found` allows the engine to upload the node again. Any other error refuses the
  publication.
- A node that is identical to its inherited version is reused. The engine records the reuse in the
  publication ledger without an upload.
- When the old tree is shorter than the new height, the engine wraps the old root in slot zero of
  new parents. Empty children are pruned.
- The engine writes changed nodes bottom-up, once for each affected path prefix.

**Conventional root.** A root whose only child is in slot zero collapses until that no longer holds.
For the highest mapped index `m`, the height is `max(1, (bit_width(m) + 7) / 8)`. The same page
slots give the same root id, in any edit order. Equal file bytes alone do not give equal ids,
because the packing can differ. Changing one leaf slot at height 4 writes four nodes. All sibling
subtrees stay shared.

With `map_policy_t::hybrid` and 4 KiB pages, a level-1 group of 256 staged pages that sit
contiguously in one pack at 4 KiB steps is stored as one extent slot. An inherited extent stays
one slot while all 256 pages remain below the cutoff and have no edits. Otherwise the engine
expands it into page slots. First it checks that the whole extent exists in the pack.

**Node leaf pack dictionary.** When rebuild writes a leaf, it drops dictionary entries that no
slot uses and merges the entries of the staged packs. Two entries for one pack that disagree are
`corrupt`. If the dictionary would exceed the node size limit, or a page slot has no dictionary
entry, the engine writes a conventional leaf. First it reads every inherited pack in full and
compares its checksums with the dictionary, so that the physical pack becomes the authority.

**Scoped checksums.** In both scoped formats a mapping supplies `(pack ID, page count N,
physical ordinal k, CRC-32C)`. The logical page selects the mapping, not the checksum index.
For example, if a leaf uses only ordinal 7 of a 20-page pack, it needs no checksums for the
other 19 pages. The reader checks `k < N`, consistent counts for the same pack and consistent
CRCs for the same `(pack ID, k)` across encountered claims. A cold read checks the exact
length `64 + N * (4096 + 4)` and verifies the entire page at `64 + k * 4096` against the
claim from the verified node. It need not fetch the physical header or trailer. This does not
verify the SHA-256 of the whole pack or certify any unmapped ordinal.

**Scoped rebuild.** A version 3 tree uses only child pointers above its [scoped leaves](store-format.md#version-3-trees).
Its height must cover the final EOF, including trailing holes. Rebuild verifies each touched directory
and leaf against the **pinned** EOF before applying the cutoff and the staged edits. It also checks
the old boundary on extension so that an invalid mapping past the old EOF cannot become visible.
An unchanged sibling keeps its id. The engine copies retained mappings, including their physical
ordinals and checksums, without reading those packs. It reads a mapped page for a partial write
or to clear hidden bytes at an unaligned boundary, not for a full page replacement. Publication
uses the same ledger, journal and conditional ref update as a conventional writer.

For version 4, `rebuild_dense` reads and verifies the old root again against the pinned page
count, even after a cache hit. It trims the inherited vector at `mask_from` before applying
sorted edits. It can reuse an identical root by digest. The [policy rules](#scoped-creation-and-updates)
determine when to build a tree instead.

## 5. Session states and errors

| State and mode | Calls allowed besides getters |
| --- | --- |
| open, writer | `set_eoa`, `read`, `write`, `flush`, `truncate`, `publish`, `abort` |
| open, reader | `set_eoa`, `read`, `abort` |
| refused | `read`, `set_eoa` (for inspection), `abort` |
| unknown | `reconcile`, `retry_exact`, `detach`, and only after an unknown result with an intent digest |
| published, lost, aborted, detached | none |

Any other call on an open reader gives `read_only`. Any call that the state does not allow gives
`bad_state`. Both use the code `invalid_argument`. A disallowed `publish` returns status `refused`
with that reason. Neither case changes the state. `abort` discards all private changes, restores
EOF, `B` and `mask_from` to the pinned values and enters `aborted`. It does no store I/O. During
`publish` the state is `unknown` until the call returns, so a callback from the store cannot call
back into the session.

**Sticky error.** The first operational failure of a writer's `write`, `flush` or `truncate`, or of
the flush inside `publish`, is stored. A later success cannot clear it. Argument and range errors
and plain reads never set it.

**Publication checks.** For an allowed `publish`, the engine checks the sticky error first and then
`EOA == EOF`, both before any upload. On a mismatch it does not truncate, repair or retry. The
mismatch alone is not a sticky error. The refused session can be inspected. To publish, the caller
must abort and open a new session. A refused session cannot publish again.

| Event | Status | Session state | Reason | Code |
| --- | --- | --- | --- | --- |
| Earlier sticky error | refused | refused | `sticky_error` | first stored code |
| EOA differs from EOF | refused | refused | `eoa_ne_eof` | `invalid_argument` |
| Pack, node or commit upload fails | refused | refused | `upload_failed` | writer's code |
| Immutable key exists with different bytes | refused | refused | `conflict` | `conflict` |
| Other preparation or lookup failure | refused | refused | `none` | underlying code |
| Request cannot be frozen, or the store lacks safe refs | refused | refused | `ref_pre_cas` | store-format code |
| Journal fenced by an earlier uncertain update | refused | refused | `journal_failed` | `uncertain` |
| Journal write failed with intent proven absent | refused | refused | `journal_failed` | journal's code |
| Journal outcome uncertain, nothing sent | `journal_uncertain` | unknown, no intent digest | `journal_uncertain` | `uncertain` |
| Ref failed before the conditional write, after the intent was journaled | unknown | unknown | `ref_pre_cas` | store-format code |
| Conditional write succeeded | published | published | `none` | `ok` |
| Conditional write definitely refused | lost | lost | `cas_lost` | `precondition_failed` |
| Conditional write outcome unknown | unknown | unknown | `cas_unknown` | `uncertain` |
| An exception crossed the sender | unknown | unknown | `exception` | `uncertain` |

`overflow`, `beyond_eoa`, `bad_config`, `bad_state` and `read_only` use `invalid_argument`. All
other failures keep the store-format code and message with reason `none` unless the table says otherwise.
Genesis and fork use the same result mapping without a session state.

For `published`, `lost`, `unknown` and `journal_uncertain` the result holds the exact attempted
commit id and head. For `refused` both are zero. A lost write did not change the ref. An unknown
write may have done so. The engine never retries, rebases, claims a rollback or infers success from
the attempted head. After `journal_uncertain` the state stays `unknown`, but the recovery calls
return `bad_state` because there is no intent digest. The journal must be inspected outside the
session (see [publication and recovery](publication-recovery.md)).

**Recovery after an unknown result.** After `publish` returns `unknown` with an intent digest:

- `reconcile(walk_limit)` loads the journal record and reads the ref head. It never writes. A
  proven `ok` or `lost` moves the session to `published` or `lost`. Otherwise the session stays
  `unknown`. `walk_limit` must be nonzero or the call gives `bad_config`.
- `retry_exact()` is the caller's explicit permission for at most one identical submission of the
  frozen request, and only if a fresh read shows that the original condition still holds.
- `detach()` first checks that the journal still holds the installed record. If that check fails,
  it returns code `uncertain` with reason `bad_state`, and the session stays `unknown` and
  unchanged. Otherwise it drops the overlay, the journal pointer and the ref token and enters
  `detached`. The journal keeps the intent for later recovery.

If the recovery code reports a backend violation, the session state does not change.

## 6. Byte operations and staging

### Read and effective mapping

After the state and range checks, the engine builds the result in a zeroed scratch buffer. It
copies to the caller only after the whole read succeeded. For each byte `x` it applies the first
rule that matches:

1. At or above EOF the byte is zero. This holds in the middle of a mapped page. The store is not
   consulted.
2. If the page has a dirty copy or a staged slot, use it.
3. If `p >= mask_from`, the byte is zero and no radix lookup happens.
4. Look up the pinned map. If the page is mapped, use the verified byte from the pack or sidecar.
5. Otherwise, the part of the page below `B` comes from the base. Every other byte is zero.

A required object that is missing, short or damaged fails the operation. The engine never falls
back to a lower rule after a failure. Section 10 describes how each source is verified.

For boundary decisions, a page is **mapped** if it is in the overlay or has an unmasked committed
mapping. A masked page without a replacement is unmapped. To **materialize** a boundary means to
keep its visible prefix and zero its suffix in a new full dirty copy. The engine does not
materialize a base-only page or an implicit zero page only to zero its tail.

### Write

The write resolves old bytes against the EOF from before the call, not against EOA. This keeps the
bytes beyond a temporarily lowered EOA in a partly overwritten page. The call validates the
caller's range first.

1. If the write starts on a page after the page that holds an unaligned old EOF, the engine
   first materializes that EOF page with its slack zeroed. A gap would otherwise expose the slack.
2. Pages that the write fully covers are replaced directly. For a partial page the engine
   resolves the old bytes below EOF, starts the rest at zero and applies the patch. A partial
   rewrite of a masked page therefore starts from zeros and never from its discarded contents.
   If the page is already staged in this transaction and every byte of the patch matches the
   resolved bytes below the old EOF, the staged slot stays in place. This comparison needs no
   additional store read. It does not apply to inherited pages or full page replacements.
3. All prepared pages are installed together. They replace any dirty or staged entry for the same
   page. `EOF = max(EOF, addr + len)`. `B` and `mask_from` do not change.

A failure during preparation installs nothing and is sticky. The memory for all pages of one write
is held at once.

### Truncate

`truncate` makes EOF equal to EOA. The engine prepares any boundary copy against the old view
before it changes anything. On failure it keeps the old overlay, EOF, `B` and mask, records the
sticky error and leaves EOA as set by the caller.

- **Shrink to `E = EOA < EOF`.** Drop dirty and staged entries at `p >= ceil_page(E)`. Set
  `mask_from = min(mask_from, ceil_page(E))` and `B = min(B, E)`. If `E = p*S + r` with
  `0 < r < S` and page `p` is mapped, replace it with a dirty copy that keeps `[0, r)` and zeros
  `[r, S)`. This supersedes a staged copy. For an unmapped boundary page, the clip of `B` is
  enough. Then set EOF to `E`.
- **Grow to `EOA > EOF`.** Materialize an unaligned, mapped old EOF page with its suffix zeroed.
  `B` and the mask do not change. Then set EOF to EOA. The engine allocates no gap pages.
- **Equal.** Nothing happens.

### Flush and packs

`flush` sorts the dirty pages by logical page number and splits them into groups. With pack target
`T >= 64 + S + 4`, one pack holds at most `min(floor((T - 64) / (S + 4)), 2^(28-L))` pages. The
count includes the 64-byte header and the 4-byte checksum of each page. The second term keeps the
payload at or below the 256 MiB limit of the store format. The default 16 MiB target holds 4091
pages of 4096 bytes. For each group the engine:

1. Encodes the pack (header, concatenated payloads, checksum table after **all** payloads) and
   computes its SHA-256.
2. Builds the leaf dictionary entry (header and checksum table) from the exact bytes it sends,
   when the pack qualifies for one. It does not fetch the pack again. Each staged slot keeps a
   reference to this entry. Scoped staging keeps even tables too large for a compact leaf. The
   scoped writer copies only the checksum of each mapped ordinal into the new leaf.
3. Calls `put_immutable` and checks the receipt: key, size and digest.
4. Records the object in the publication ledger, which asks the store for the stored size and
   version.
5. Only now replaces those dirty pages with staged slots `(pack_id, 64 + k*S)`, where `k` is the
   zero-based ordinal of the page in the pack.

A failed group stays dirty, earlier groups stay staged, processing stops and the error is sticky.
With no dirty pages, `flush` writes nothing. A superseded slice does not invalidate the rest of
its pack. After a sticky error a
later `flush` can still run, but it uses a throwaway ledger. The ledger of a vetoed publication is
never reused. The engine never deletes or reclaims orphan objects.

## 7. Publication, fork and export

`publish` runs these steps. A failure before the journal step leaves the ref and the store's
existing objects unchanged. The uploads of the earlier steps remain as unreferenced immutable
objects.

1. State and writer checks, then the sticky error and `EOA == EOF` checks (section 5).
2. Stage the remaining dirty pages as in `flush`.
3. Check suspect packs. A plain pack read that fails during the session is not sticky, but the
   writer remembers that pack id until the session ends. This holds even if a later read, a
   replacement or a trim hides the problem. When the suspect set is not empty, the engine first
   empties the physical header cache. Then, for each distinct `(pack_id, byte_offset)` that is still staged for a
   suspect pack, it calls `read_pack_page`. This includes aliases from different flushes and
   other offsets in the same pack. If any surviving slice fails, publication is refused with the
   underlying code. A damaged slice that no slot references does not block a verified sibling.
   The check reads no unrelated pack and does not scan inherited mappings. It cannot exclude
   inherited aliases of damaged bytes. It does not certify the whole snapshot.
4. Rebuild the tree from the pinned root with the staged slots (section 4).
5. Write the commit with `parent_id` equal to the pin (not the current branch tip), a fresh
   nonzero `op_id`, the writer's target branch, the inherited page size and base binding, the final
   EOF, the reduced `base_limit`, the new root and the height. For an Onion-imported commit the
   engine also keeps the sidecar binding, sets `external_pack_count` to 1 and copies the
   provenance. For other commits the provenance is empty.
6. Build the conditional ref request from the ref token saved at open.
7. Persist the request and ledger in the journal, then send the conditional write exactly once.

Old roots and old pack slices stay readable. The engine retains no information that lets one
session see another session's uncommitted bytes.

`export_commit` opens an internal reader on the commit, sets EOA to EOF and reads `[0, EOF)` in
order through the normal read path, in chunks of at most 1 MiB. It emits no page padding. It stops
at the first read failure or sink failure. A partial prefix is not a valid file, so a file sink must
discard it. The export ignores `shared_node_cache`, so a shared hit cannot hide node corruption.
The reader still uses the other configuration, such as the page cache. A missing sink gives
`invalid_argument`.

`export_commit_parallel` delivers the same bytes as `(offset, bytes)` pieces. The image is cut into
segments of `segment_bytes`, rounded up to the page size. The default is 8 MiB. With `width > 1`
each worker thread opens its own reader and takes segments from a shared counter. Each byte range
is delivered exactly once, in any order, and the sink must be thread-safe. The first error stops
new segments, all threads are joined and that error is returned. A worker that throws a
`std::exception` stops the export in the same way, and the error is `io_error` with the exception
text. Other exceptions are not caught in a worker. The bytes delivered by then are
incomplete. The call runs serially, in offset order, when `width <= 1`, when the image is one
segment or when the S3 store does not allow parallel pack reads. If a thread cannot start, the
remaining workers finish all segments.

## 8. Reference trace T1

The trace gives independent reference values. A checksum below comes from a plain file and a flat
byte model, not from the engine. For absolute byte offset `x`, `base(x) = 1 + ((37*x + 11) mod 127)`.
For write number `k` from 1 and byte index `i` from 0 in that write,
`wr(k,i) = 128 + ((53*k + 29*i + 5) mod 128)`. For example `base(0)=12`, `base(12288)=8`,
`wr(1,0)=186` and `wr(2,0)=239`. The trace uses a 16384-byte base, `S = 4096`, the default pack
target and branch `main`. The helpers are in `tests/engine/t1_trace.hpp`.

| Step | Operation | Required result |
| --- | --- | --- |
| 1 | Create base genesis, open branch writer | EOA 0, EOF and `B` 16384, height 0 |
| 2 | `SET_EOA 16384` | EOF and `B` unchanged |
| 3 | `WRITE 4090 32` with `wr(1,i)` | 6 bytes in page 0, 26 in page 1 |
| 4 | `FLUSH` | Pack A has pages 0 and 1, 8264 bytes. No dirty pages, no ref update. |
| 5 | `READ 4080 64` | 10 base bytes, 32 written bytes, 22 base bytes |
| 6 | `SET_EOA 5000` | EOF still 16384 |
| 7 | `TRUNCATE` | EOF and `B` 5000, `mask_from` 2. Page 0 staged. Page 1 dirty with `[904, 4096)` zero. |
| 8 | `SET_EOA 16384` | EOF still 5000 |
| 9 | `READ 4990 100` | 10 base bytes, then 90 zeros |
| 10 | `TRUNCATE` | EOF 16384, `B` 5000 |
| 11 | `WRITE 9000 17` with `wr(2,i)` | Page 2 starts from zeros. Pages 1 and 2 dirty. |
| 12 | `FLUSH` | Pack B has pages 1 and 2, 8264 bytes. Slots: 0 at A:64, 1 at B:64, 2 at B:4160. |
| 13 | `PUBLISH` | C1 has the genesis as parent, EOF 16384, `base_limit` 5000, height 1, slots 0 to 2 only. The ref advances once. |
| 14 | Exit the writer process, reopen C1 in a new process | EOA 0, EOF 16384, `B` 5000 |
| 15 | `SET_EOA 16384` | The reopened session reads match the reference. |
| 16 | `EXPORT` C1 | Exactly 16384 bytes, equal to the reference file |

| Reference bytes | SHA-256 |
| --- | --- |
| Original base | `b18236e5186d9eab4c3a5955f8a5d193d4d998bdd04335e27f97f90ec9db571b` |
| Step 5 | `ec18200236eca7fdff064f9104d4abe43d6a97353c0ecfc68e1c99bdcf1c4fbd` |
| Step 9 | `574c235e2549cc0e140ec1fbf9be824cd23b1ca1da16ca785955f86444caf478` |
| C1 export | `a376499950b63ee5cdf9aac9cbb8d2e3b58102197466ba954d63ce2f4b50e5eb` |
| C2 export in T2 | `56aa8adb09f66f1cf0547b7b8ab6b7aee29dac214b11222499c842d497423e30` |

C1 keeps base bytes in `[0, 4090)` and `[4122, 5000)`, with the two writes at `[4090, 4122)` and
`[9000, 9017)`. All other bytes are zero. Check the root as well as the bytes: **page 3 must be
unmapped**. If publication keeps the original base limit, only `[12288, 16384)` shows the defect.
The mapping of page 1 protects its suffix. After genesis there are two packs, one node, one commit
and one branch advance.

In a separate test, after step 6, `READ 4990 20` must fail with `beyond_eoa` and leave a sentinel
buffer intact. `READ 4990 10` succeeds. This failure is not part of the positive trace.

## 9. Acceptance conditions and tests

Each condition below must hold. Use independent fixtures unless a condition continues a trace. Set
EOA before session I/O on each open. Inject damage through a store decorator or a controlled
fixture, never through production backend access. This page does not report test results. The
tests are in `tests/engine/`, listed in `CMakeLists.txt` as `engine_*`, and run under ctest.

- **T1: reference and restart.** Run section 8 twice in fresh stores. Compare bytes, pack ids and
  root ids. Do not compare commit ids or tokens, because operation ids and generations are fresh.
  Separately exit after staging without publishing. A new process that opens the branch must still
  see the genesis.
- **T2: inherited mapping.** Open a writer at C1. `SET_EOA 6000`, `TRUNCATE`, `SET_EOA 16384`.
  `READ 9000 17` gives zeros because EOF is 6000. `TRUNCATE` to grow, then **repeat the read**.
  Now only the mask hides the inherited bytes. Publish C2. Check `base_limit` 5000, slots 0 and 1
  only, one new pack with page 1 and no mapping for page 2. Reopen in a fresh process. Check the
  export of C2 and of the original C1 against section 8. A variant that omits the mask or keeps
  the old base cutoff must fail the matching T2 or T1 check.
- **T3: refusal.** On a clean C1 writer, set EOA to 8000 without truncating. `publish` must return
  `refused` with `eoa_ne_eof`, make no store write, leave the ref and token unchanged and set no
  sticky error. Inspection works. A retry and a mutation fail. `abort` succeeds. Repeat with EOA
  above EOF. Separately fail a pack upload during flush and let a later flush succeed. Publication
  must still refuse with `sticky_error`. Inject a conflict, a ref failure before the conditional
  write, and each journal failure separately, and check every row of the table in section 5.
- **T4: integrity.** Remove, shorten and corrupt a required commit, node, pack and base object
  independently, with cold caches. The open, the affected read and the export must fail without
  fallback. A missing C1 leaf gives `not_found`. A flipped page 1 payload byte in pack B gives
  `corrupt` for page 1, and page 2 still reads. Removing the last four bytes of pack B gives
  `short_object` for both pages, and page 0 still reads. A base shortened by one byte gives
  `short_object`. For a same-size base corruption, record a digest and enable verification to get
  `corrupt`. In trusted mode the flipped byte is returned. Every failed read leaves the output
  untouched, including a failure on the second page of a request.
- **T5: isolation.** Pin one reader and two writers by branch at C1. One writer publishes C2 as in
  T2. The old reader still sees C1. A new reader sees C2. The second writer, with EOA 16384 and a
  different write, loses its single conditional update. Check `lost`, no retry and no change to C2.
- **T6: fork.** Check zero `put_immutable` calls and exactly one `put_ref` with
  `if_none_match_star_t`. The new branch reads C1. A duplicate fork loses. Write through the fork
  and check that the original branch is unchanged. Inject `unknown` for creation and for advance:
  one ref attempt, the exact attempted head, no retry and no rollback.

### Boundary and structure cases

| Case | Check |
| --- | --- |
| N1 | Read and write at `UINT64_MAX-3` with length 8 fail before any I/O. |
| N2 | A write that ends one byte beyond EOA fails and changes no page. |
| N3 | Zero length succeeds at EOA, fails above EOA and never extends EOF. |
| N4 | Lower EOA to 5000 on the base, overwrite byte 4999, raise EOA without truncating. Bytes 5000 to 8191 survive. EOF stays 16384. |
| N5 | Build a mapped page with nonzero slack and EOF 100 through the store format. With EOA 200, `[100, 200)` reads zero. Grow to 4096 and check zeros again. Repeat by writing beyond page 0 instead of truncating. |
| N6 | A pack target below `64+S+4`, or invalid genesis geometry, gives `bad_config`. |
| N7 | `L=5`, no base, EOF and EOA 9600, height 1. Reading page 299 returns zero with no store read. |
| N8 | Shrink to zero and publish: zero height, zero root and `B=0`. Test an empty genesis too. |
| N9 | At 4 KiB and target 12364, seven dirty pages split 3, 3 and 1. The default target holds 4091 pages (16773164 bytes). 4092 pages split. |
| N10 | Fail the resolution of a partial write or truncate boundary. No new page and no partial trim is installed. The error is sticky. |
| N11 | Shrink and regrow a base-only page that spans `B`. Check the prefix and the zero suffix before and after publication with an empty map. |
| N12 | Rewrite a masked page, flush, shrink through that page, regrow and flush again. Only the latest surviving prefix remains. |

Compare radix edits with a `std::map` of slots around 255/256, 65535/65536, `2^32` and the highest
legal index for `L = 5` and `L = 12`. Cover wrong levels, invalid high prefixes, identical slots
built in different orders, root growth and collapse, pruning and the four-node update of section 4.

### Replay and randomized testing

The model is a bounded flat byte vector with a separate EOA. A shrink resizes it. Growth and write
gaps fill with zeros. Flush does not change bytes. The test keeps an independent copy of every
published vector. Neither the model nor the plain reference file may use engine page, mask or
lookup logic. The test compares sizes after each operation, every requested read and every full
export at reopen.

The runner uses `splitmix64` seeds 1 to 32 with at least 1024 mixed operations each. The mix has
reads, writes, EOA changes, truncation, flush and publication. At least every 256 operations the
runner truncates to reconcile the sizes, publishes, saves the reference bytes and reopens with EOA
zero. After a deliberate mismatch it requires a refusal, then aborts, reopens and restores the last
**published** vector. It does not restore the refused changes. It records the seed and the concrete
operations with payloads. `OBJSTORE_SEED` selects one generated trace, and a trace file given as
the only argument replays a concrete trace. On a failure the runner reports the prefix up to the
first divergence, the lengths and the first differing byte.

## 10. Read verification and caches

### Verification of each source

| Source | What the engine checks before it returns bytes |
| --- | --- |
| Node | Object size, SHA-256 of the object, node level, slot validity (section 4). |
| Scoped leaf or dense root | Node digest, all slot bounds and consistency of encountered pack claims, exact pack size and full page CRC-32C from the mapping. No physical header or trailer read. |
| Native page with a dictionary entry (a scoped writer's staged slot, or a compact leaf) | Pack id binding, header bounds from the dictionary entry, the object size, the whole remaining extent for an extent slot, and the CRC-32C of each page against the dictionary checksums. The object size comes from a fresh `stat`. On a direct S3 store it comes from the `Content-Range` total of each ranged GET. |
| Native page without a dictionary entry (a conventional leaf) | The same checks, using the physical 64-byte pack header and the checksum table stored in the pack. |
| Base | Key and version, the bound size (`short_object` or `corrupt`), the range, and with `base_verify = on` and a recorded digest, the SHA-256 of the whole object. |
| Onion sidecar page | The same base checks, against the sidecar binding. |

A read never trusts a size check or a digest from an earlier access, except as described for the
caches below. A size smaller than expected gives `short_object`. A larger size, a CRC mismatch or
a digest mismatch gives `corrupt`. A missing object gives `not_found`. For extents the engine
checks the pack range up to the last page of the extent, even when the read ends sooner.

Base reads run one piece at a time, so a read that crosses pages makes one `stat_external` and one
ranged read for each page piece. With `base_verify = on` and a digest, the first read hashes the
whole object and copies the requested range from the same stream. For a versioned key the result
is remembered for the session, so later reads check only the version and size. For an unversioned
key the whole object is hashed on every read.

On the writer side, a failed pack read adds the pack to the suspect set (section 7). A writer
never uses the page cache. It reaches the store on every read of staged or inherited data.

### Node caches

- **Private cache.** Each session has a FIFO cache of decoded nodes, keyed by node id. Its size is
  `node_cache_max`. Every rebuild starts with a cold lookup. For version 3 the private budget is
  shared between directories and scoped leaves; the shared cache is not used. See the
  [scoped cache rules](store-format.md#version-3-trees).
- **Shared cache.** A `node_cache_t` is a thread-safe second level. Readers of one store can share
  it, so that a decoded node is kept once. Its key is the node id and the page size. A hit still
  checks, through the store, that the node exists and has the expected size. It checks the level
  and the slot rules again. It does not check the digest again, so a same-size change to a stored
  node is not detected. Writers and exports ignore it. See [shared index nodes](history/shared-index-nodes.md).

### Reader page cache

A reader with `page_cache_max != 0` (or a nonzero `page_cache_bytes`) keeps verified, complete
native pages. Only a page that passed all range and checksum checks can enter. Base pages and
sidecar pages never enter. Each reader starts empty and owns its pages. `read_stats()` reports
hits, misses, admissions, evictions, rejections, invalidations and the prefetch counters.

- **Placement.** `page_locality_t::normal` maps page `p` to slot `p % page_cache_max`, so a stride
  that is a multiple of the capacity evicts repeatedly. `prefix` keeps the lowest pages read on
  demand. `adaptive` admits every demanded page and evicts unused prefetched pages first, then the
  least recently used page. `probe` is `adaptive` with larger runs for explicit prefetch.
- **A hit.** The cached entry must carry the same pack id and the same byte offset as the current
  mapping. Under `page_validation_t::strict` every hit asks the store for the pack size and checks
  the remaining extent. Under `reuse` a verified warm hit checks only the cached header and the
  slice bounds. It does not notice a pack that was deleted, shortened or lengthened after it was
  cached. In both modes a same-size overwrite is never seen.
- **A failure.** A failed read or check drops every cached page and the cached header of that
  pack.
- **Runs.** Scoped reads can join consecutive physical ordinals across leaf boundaries even
  without a page cache. The normal limit is 1 MiB; explicit `probe` prefetch can reach 8 MiB.
  Only mapped pages with verified claims can supply data. Scoped reads do not use whole-pack
  prefetch or parallel S3 ranges. See the [scoped read rules](store-format.md#version-3-trees).
- **Conventional runs.** In one `read`, adjacent pages that are consecutive in one pack, share one mapping kind
  and are all warm or all cold form a run of at most 1 MiB. A run costs one size check and one or
  two ranged reads. The engine checks every CRC before it admits any page. The result goes to the
  caller only after the whole read succeeded.
- **Prefetch.** With `set_prefetching(true)`, a read of an aligned 8 MiB chunk, or of a whole
  snapshot of at most 8 MiB that fits the cache, can fetch one complete pack. This applies only
  when every page of the range is cold and the conventional mappings are consecutive from the
  first payload page of one pack. The engine then checks the whole-pack SHA-256 and every page
  CRC. If the mapping does not match, or the pack has a different size, it uses the ordinary path.
- **S3 options.** `pack_read_concurrency` (at most 4) overlaps cold runs in different packs and
  `hot_readahead` extends nearby cold reads. Both apply only to a direct S3 store, and
  `hot_readahead` also needs `probe`.

The pack header cache (`pack_header_cache_t`) belongs to the session. It holds decoded physical
headers, the leaf fingerprints and, in `reuse` mode on direct S3, up to 128 checksum tables of at
most 4096 bytes each and 64 KiB in total.

## 11. Limits

**Format limits.** A page size is 2^5 to 2^16 bytes. A tree has at most 8 levels. A pack payload is
at most 256 MiB. A writer creates extents only for 4 KiB pages. The publication ledger holds at most 4096
distinct immutable objects (uploaded or reused packs, nodes and the commit). A publication that
needs more is refused. The limit is `max_objects` in `src/store/publication_journal.cpp`.

**Memory.** Dirty pages stay in memory until `flush`. One write holds all its prepared pages. An
atomic read needs a scratch buffer as large as the request. A page cache holds at most
`page_cache_max` pages plus its bookkeeping. Export bounds each request to 1 MiB, but the
metadata caches still use memory. Parallel export uses one reader and one 1 MiB buffer for each
worker.

**Concurrency.** A session accepts one call at a time. The exceptions are the shared node cache,
which is thread-safe, and parallel export, which uses a separate reader for each worker. The store
must allow concurrent immutable reads for parallel export.

**Cost.** Base reads make one external `stat` per page piece. With a digest and verification on, an
unversioned base is hashed in full on every range read. Orphan packs and superseded pack slices
accumulate. There is no garbage collection and no compaction.

**Trust.** The reader caches assume immutable objects. A same-size overwrite is not detected by a
size check. `reuse` also hides deleted or truncated packs for pages that are already cached. Do
not use a cached reader to audit stored data for later changes. The suspect-pack check does not
certify a whole snapshot.

**Unresolved outcomes.** The engine reports an unknown publication and records it in the journal.
It resolves the outcome only when the caller calls `reconcile` or `retry_exact`. Destroying a
session never resolves it.

**Exceptions.** Allocation failures such as `std::bad_alloc` and `std::length_error` are not
translated into engine errors. They do not set the sticky error. After one, discard the session. The exception is parallel
export: a `std::exception` thrown in a worker, `std::bad_alloc` included, becomes `io_error`
and is returned, not rethrown.
In `publish`, an exception during preparation sets the state to `refused`, rethrows and sends
nothing. An exception from the sender is reported as `unknown` with reason `exception`.
