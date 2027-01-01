# Experimental: parent page reuse for identical partial writes

Status: experiment, off by default. Enabled only by compiling the engine with
`-DOBJSTORE_EXPERIMENTAL_PARENT_REUSE` (for example `-DCMAKE_CXX_FLAGS=-DOBJSTORE_EXPERIMENTAL_PARENT_REUSE`).
Without the macro the code is byte-for-byte the previous behaviour. Every consumer of the engine library must
be built with the same macro value, because it changes the private `session_impl_t` member signatures.

## Rule

The decision is deferred to flush (`stage_packs`, which `flush` and `publish` both run). `session_t::write`
makes no per-write decision. It keeps writing dirty pages as before, and additionally saves one copy of the
old page in `session_impl_t::originals` when all of these hold:

1. `resolve` (the existing partial-page resolution, no extra read) reports that the old bytes came from an
   inherited verified native slot (`slot_kind_t::page` or `native_extent`) of the pinned tree.
2. The page is not dirty, not staged and not pending in this call, and `page < mask_from` (not masked).
3. The whole page lies below the current EOF, so no hidden slack past EOF is involved.

At flush, before packing, a dirty page whose bytes are exactly equal to its saved original is dropped from
`dirty`, still unmasked and still wholly below EOF. The page keeps its parent mapping. Then `originals` is
cleared. The existing rule for identical writes to staged pages is unchanged.

## Safety argument

- No extra reads, no cache: the saved bytes are the buffer that the write already resolved.
- Repeated edits, changes that are later restored, and a changed final value all work on the one dirty page.
  Only the final bytes at flush matter. A changed page stays dirty and is packed as before.
- Truncate: pages at or above the cutoff lose their dirty bytes and their original. A boundary page that
  truncate rewrites with a zero suffix loses its original. A masked page (`page >= mask_from`) is compared
  against nothing, so zeros never match discarded parent bytes. The mask and EOF are checked again at flush.
- Errors: a failed resolve returns before anything is saved. An original is stored only after `copy_mapped`
  returned success, so pack and page checksum checks have run. A damaged inherited page fails the write.
- Overlay lifecycle: `abort` and `detach` clear `originals` with `dirty`. Replacing a page by a full-page
  write keeps its original, which is still the parent page and still valid. Full flush empties `originals`.
- Publication: a dropped page keeps the parent slot, so the tree built at publish refers to the same verified
  physical page and no pack is written for it. Bytes are identical, so a read of the new commit is unchanged.
- Pages that hold EOF, grow EOF, or are truncated are never saved and never reused.

## Memory cost

Each saved original costs one page (`page size` bytes) per distinct page that a transaction first edits
partially from a clean inherited native page, in addition to its dirty copy. Worst case the overlay is up to
twice as large as before until the next flush, which frees all originals. A flush that finds no eligible
original frees them too. There is no cap or cache. Large partial-write transactions without flush therefore
pay up to one extra page per dirty page.

## Limits

- Only the write path. Reads, full-page replacement, external or base pages and compact scoped-leaf details are untouched.
- A write still costs the page resolution (one page read when not cached). The gain is avoiding a new page in
  the next pack and a new leaf in the tree.
- Whether publication of an all-reused transaction is a no-op is not changed.
- The [live correction comparison](benchmark-results.md) found smaller edit uploads but more history
  requests. See the [performance guide](performance.md) for why reuse stays off.

## Tests

`tests/engine/test_engine_boundaries.cpp`: `parent_reuse` (fixed and scoped_adaptive policy; repeated partial writes with a read count, change then
restore, changed final; expectations switch with the macro), `parent_reuse_published` (published mapping, no pack),
`parent_reuse_masked`, `parent_reuse_error`.
