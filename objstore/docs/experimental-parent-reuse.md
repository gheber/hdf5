# Experimental: parent page reuse for identical partial writes

Status: experiment, off by default. Enabled only by compiling the engine with
`-DOBJSTORE_EXPERIMENTAL_PARENT_REUSE` (for example `-DCMAKE_CXX_FLAGS=-DOBJSTORE_EXPERIMENTAL_PARENT_REUSE`).
Without the macro the code is byte-for-byte the previous behaviour. Every consumer of the engine library must
be built with the same macro value, because it changes the private `session_impl_t` member signatures.

## Rule

`session_t::write` already resolves the old bytes of a partially covered page. With the macro, a patch piece
is dropped from the pending set (the page keeps its parent mapping) when all of these hold:

1. `resolve` reports that the old bytes came from an inherited verified native slot (`slot_kind_t::page` or
   `native_extent`) of the pinned tree. Dirty, staged, base and external slots never set that flag.
2. The page is not dirty, not staged and not pending in this call, and `page < mask_from` (not masked).
3. The whole page lies below the current EOF, so no hidden slack past EOF is involved.
4. Every byte of the piece equals the resolved bytes.

The existing rule for identical writes to staged pages is unchanged.

## Safety argument

- No extra reads, no cache: the comparison reuses the buffer that the write already resolved.
- Dirty data is never discarded: a dirty page is excluded by rule 2. A matching piece never replaces a dirty
  page, and a differing piece replaces it as before.
- Masks: pages at or above `mask_from` are excluded, so a masked page still starts from zeros.
- Integrity: the flag is set only after `copy_mapped` returned success. Pack and page checksum checks (and the
  warm-cache checks) run before it, so a damaged inherited page makes the write fail with a sticky error.
- Errors: a failed resolve returns before any decision, as before.
- Publication: a skipped page keeps the parent slot, so the tree built at publish refers to the same
  verified physical page. Bytes are identical, so a read of the new commit is unchanged.
- Pages that hold EOF, grow EOF, or are truncated are never reused.

## Limits

- Only the write path. Reads, full-page replacement, external or base pages and compact scoped-leaf details are untouched.
- A write that matches the parent still costs the page resolution (one page read when not cached). The gain is
  avoiding a new page in the next pack and a new leaf in the tree.
- A reused page keeps its parent slot, so a transaction can publish a commit that is bit-identical to its
  parent in the data pages. Whether publication of an all-reused transaction is a no-op is not changed.
- Not evaluated for performance here.

## Tests

`tests/engine/test_engine_boundaries.cpp`: `parent_reuse` (fixed and scoped_adaptive policy; expectations
switch with the macro), `parent_reuse_masked`, `parent_reuse_error`.
