# Storage access review before M7

Decision at `a63b9ee38f1`: proceed with an exact-commit, read-only S3 baseline. Keep the scalar store interface as the reference. The first optimization experiment should combine adjacent external ranges **within one engine read**. Do not change the format, switch map defaults, weaken validation or enable remote publication. This review proposes experiments, not changes to the M1–M6 contracts.

## What the traces support

Use [M6.4 store profiles](m64-store.md) and `bench/store_trace.cpp::read_workload`. Counts include opening the commit. They are engine calls, not HTTP requests. In the first zero-delay `ops.csv`, group by scenario, preserve sequence, select `letter=E` and start a run when the key changes or the offset differs from the preceding end. The fixtures have no version changes. Both maps give:

| Pinned Onion, first 4096 bytes | External ranges today | Physically adjacent runs | Total calls today | Model: one stat and one range per run, plus existing metadata |
|---|---:|---:|---:|---:|
| Revision 0 | 128 | 1 | 257 | 3 |
| Revisions 1–6, each | 128 | 4 | 259 | 11 |

Revision 6 runs have lengths 96, 32, 672 and 3296. This is a trusted-read model without overfetch, not measured performance. Do not assume all 128 pages are sidecar data. Conversely the generated adjacent and scattered sequences use **32 separate reads**. A planner confined to one call cannot combine them. Add a single 128 KiB read over the same bytes as a control; retain the original pattern to measure cache effects separately.

## Where to combine reads

1. In the engine, resolve each requested span against the pinned mapping, preserving holes, base limits, EOF clipping and destination offsets. Start with read-only sessions. Form ordered runs only for contiguous source and destination bytes with identical store, source role, key, retained version, size, digest and verification policy. Break at holes, different bindings, gaps or the configured byte limit. Check arithmetic before allocating. Do not sort around errors or fetch gaps. Neither map policy nor HDF5 memory type determines byte identity.
2. Use `read_base_range` once per run, not a speculative cache beneath `get_external_range`. Keep size and version checks before verification reuse. With a digest and verification enabled, an empty version disables reuse, **not hashing**: deliver bytes captured from the same verified stream. Preserve v2 digest requirements. Trusted import must stay metadata-only; never prefetch through payloads during parsing. See [Onion pins and verification](../onion-compatibility.md) and `src/store/store_io.cpp`.
3. Bound plan entries and scratch storage. Stream plans in windows into private result storage and expose output only after complete success. Reject failed or partial reads without base fallback. A failed optimized read must not retry via a less strict path.

## Packs: avoid a false economy

The [pack format](../store-format.md) stores a 64-byte header, all payloads, then four CRC bytes per page. In `fixed/dense/cold_4k`, the payload starts at 172096 and its CRC at 1048808. One enclosing range would transfer **876716 bytes instead of 4100**. The RFC's one ranged pack read is not the measured cold path. Do not make it a request-count target at any cost.

For a run of consecutive physical pages in one pack, trial two bounded ranges: payloads and the corresponding CRC slice. Check header, geometry, exact total size and every page CRC before delivery. Do not treat the pack key as verification of a partial response. Keep checks on header-cache hits. A future adapter could use the total from a validated range response instead of a separate HEAD on a miss, but only with a contract that returns the observed identity and total and preserves error classification. The existing byte-only range API cannot prove this to the caller. Do not silently memoize `stat_immutable` or `stat_external`.

## Repeated reads and writes

The dense repeat case costs 52/51 calls for fixed/hybrid. With a verified page hit and a fresh size check per hit, the model is 7/6 initial calls plus 15 checks, or 22/21. This still incurs latency. A hit cannot detect a same-size change to backing bytes. Keep the scalar integrity path available and unchanged; require explicit cache semantics before enabling this experiment. Never claim a hit validates current storage.

Use a session-owned byte budget with eviction, explicit reset and zero to disable. Start with clean verified native pages keyed by store namespace, pack ID, page geometry and physical ordinal. Never reuse across sessions or for dirty/staged data, publication validation, recovery or scrub. Check the binding on each affected read; invalidate on mismatch or failure. Keep external digest state separate. Do not introduce a shared cache or a cache of branch heads. Preserve fresh staged-object validation even for identical pack IDs and aliases.

Defer duplicate digest work and local synchronization changes. `write_object` computes the name and checks an independent store receipt. Echoing the supplied digest loses that check. The [native profiles](m64-native.md) do not justify changing durability or recovery semantics for remote reads.

## M7 admission and evidence

- Follow the RFC `poc/CHARTER.md` M7 split. Stage immutable fixtures separately, preserving IDs. Bind external inputs by retained immutable keys or exact retained versions, never latest on a mutable key. Record new IDs for imports that encode new version bindings. Allow only immutable nodes and commits during zero-copy import. Deny writable sessions and ref changes before sending requests.
- Require exact ranged responses: check status, start, end, total, body length and requested version. Reject ignored ranges, short bodies, changed totals and wrong versions. Enforce class limits before whole-object allocation. Do not equate a permission failure with absence. Count retries and bytes actually received separately from logical requests.
- Differentially check both maps against the scalar reader and known exports. Test base/sidecar transitions, gaps, sparse holes, last partial page, pack boundaries, wrong CRC in a later page, missing objects, truncation and trailing bytes after warm-up, wrong version, digest mismatch, eviction and failed final runs with sentinel output. Require unchanged bytes, error contract and import write set before timing.
- Report cold and warm HDF5 and engine cache states independently. Compare direct ranges and ROS3 where applicable. Vary transfer unit and pack target independently. Record GET/HEAD counts, retries, wire and useful bytes, latency distributions, throughput and peak memory. Separate local, emulated and S3 results. A lower call count alone is not a win.
- Remote publication stays blocked until documented strong consistency, atomic conditional create/replace and permanently non-reusable tokens plus conditional-write, receipt and recovery probes satisfy M7. A bare ETag does not establish non-reuse. Read success is not writable qualification.
