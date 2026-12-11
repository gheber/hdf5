# Draft RFC: A per-map cap on native HDF5 heap blocks

**Status:** Request for comments, 7 December 2026. [Implemented on the discovery branch](https://github.com/gheber/hdf5/commit/23943a2d56a); not an accepted HDF5 interface or a release commitment.

**Decision requested:** Let applications choose the maximum direct block size of a native map's fractal heap when they create the map. Keep **64 KiB** for callers that do nothing. This proposal is about one creation property. It does not propose enabling maps by default or approving the [experimental native map file format](native-map-prototype.md#experimental-format).

## Why offer a choice?

A native map indexes its keys in a B-tree and stores key/value pairs in a fractal heap. The metadata cache holds entire direct heap blocks. An application reading scattered small values with a limited cache can benefit from smaller blocks. Another application may have enough cache for the same map, or may store pairs that pack poorly into smaller blocks.

The [cap experiment](native-map-bench/heap-block-option-report.md) compared 8 KiB with 64 KiB **in the same prototype library**. For 100,000 entries with 8-byte keys and 64-byte values, eight paired trials gave these median changes in random lookup time. Negative means faster.

| Fixed metadata cache | GET | EXISTS |
|---|---:|---:|
| 1 MiB | −59.7% | −61.3% |
| 4 MiB | −48.8% | −52.9% |
| 64 MiB | +15.4% | +23.8% |

The 8 KiB setting also made that file 2.31% larger. In a separate fixture with 4,096-byte **pairs**, the file grew 64.12%: two such pairs plus the block header do not fit in 8 KiB. These results argue against changing the default. They do not measure the cost of adding the API to the library.

## Proposed C interface

The [public header](../src/H5Ppublic.h) declares these functions through `hdf5.h` when `H5_HAVE_MAP_API` is defined. A build with `HDF5_ENABLE_MAP_API=OFF` neither declares nor exports them.

```c
herr_t H5Pset_map_heap_block_size(hid_t mcpl_id, size_t max_block_size);
herr_t H5Pget_map_heap_block_size(hid_t mcpl_id, size_t *max_block_size);
```

- **Units and errors.** The argument is a maximum in **bytes**: 8192, 16384, 32768, or 65536. It is not an allocation request. Both functions return a negative value on error. The setter rejects other sizes without changing the list. The getter requires a map creation property list (MCPL) and a non-null output pointer.
- **Scope and lifetime.** Set the cap on a caller-owned MCPL, such as one made with `H5Pcreate(H5P_MAP_CREATE)`, and pass it to `H5Mcreate` or `H5Mcreate_anon`. The native connector validates it at creation and records it in the map message's layout flags byte before any heap is allocated. Changing or closing the list later does not alter the map. At creation, `H5P_DEFAULT` means 65536 bytes. The getter accepts `H5P_MAP_CREATE_DEFAULT`; neither the setter nor generic property operations may change the cap on that shared list.
- **What the native connector guarantees.** `H5Mget_create_plist` reports the stored cap, including for unmaterialized empty maps and after reopen (verifying the fractal heap header once storage is materialized on the first `H5Mput`). Native `H5Ocopy` preserves it when it copies an empty map or rebuilds a populated map. The starting block remains 1,024 bytes, direct blocks retain their checksums, and the managed-object limit remains 4,096 bytes. A 4 KiB cap would leave too little room for the largest managed object and its header.
- **Other connectors.** A different Virtual Object Layer (VOL) connector may ignore this native storage property. Success from the setter means the list contains the request, not that an arbitrary connector uses a fractal heap. No new VOL operation is required.

## Compatibility: a property list is not a map file

`H5Pencode2` omits the entire cap entry at 64 KiB, including for an explicit 64 KiB setting or a list reset from a smaller value. On decode, absence of the field means 64 KiB. A smaller cap travels as the named property `map_heap_max_direct_size`.

| Reader | Encoded MCPL at 64 KiB | Encoded MCPL at 8, 16, or 32 KiB | Native map file |
|---|---|---|---|
| This implementation, maps on | Reads the pre-option representation | Reads and preserves the cap | Reads the stored cap and preserves it on native copy |
| This implementation, maps off | Reads and can re-encode | Reads and can re-encode | Cannot open the native map object |
| Map-enabled discovery branch **before** this option | Reads the unchanged bytes | Rejects the unknown property | Incompatible with the current experimental format (hash algorithm 1 and layout flags) |

With lazy empty map storage, empty maps have no fractal heap header until the first successful `H5Mput`. Bits 0 and 1 of byte 3 (layout flags, previously reserved zero) in the experimental map message therefore store the cap (`0` = 64 KiB, `1` = 8 KiB, `2` = 16 KiB, `3` = 32 KiB) so empty maps preserve it across reopen and copy; once materialized, the fractal heap header stores the same `max_direct_size` and map open checks that they match. At 64 KiB, those flag bits are zero. The last row is **not** a claim about released HDF5 versions. Likewise, an older map-enabled installation may define `H5_HAVE_MAP_API` without having these two functions; clients targeting both versions should check for the functions at configure time.

## Alternatives

Keeping 64 KiB with **no public control** avoids a new API commitment. It leaves applications that cannot enlarge their metadata cache without a way to choose a smaller block. Changing the global default to 8 KiB imposes the measured packing and lookup costs on other maps. A file access property could tune the cache for an open file, but could not describe two maps with different stored layouts in that file. A creation property lets the creator make that choice once.

## Evidence and decision before release

On the public API commit, the [map test](../test/map_heap_cap.c) and [installed-client and symbol check](../test/check_map_heap_cap_install.py) passed on Linux with maps on and off. All four caps survived encoding in an enabled build, decoding and re-encoding in a disabled build, and decoding again in an enabled build. The [earlier full serial Debug run](native-map-bench/heap-block-option-review.md#full-regression-on-the-repaired-prototype) passed 2,640 enabled tests on the **repaired prototype**, not on the public API commit. Run the full configured suite on the release candidate; repeat the installation checks on supported platforms.

**Proposed performance criterion, not an agreed budget:** For callers that never set the property, require the upper end of the 95% interval for the paired median slowdown to be at most **+5%** in *each* of four cases: GET and EXISTS, each with the adaptive cache and a fixed 64 MiB cache. The [earlier default-cap comparison](native-map-bench/exists-parity-report.md) found −0.14% for EXISTS at 64 MiB, with an approximate 95% interval of −3.75% to +6.60%. It did not reproduce the earlier +13.4% observation, but it cannot clear a 5% budget. Neither run timed the public API commit.

Before measuring, agree on the budget, trial count, and interval method. Compare the release candidate with the pre-option library using the same optimized build settings, executable, 64 KiB fixture, and verified lookup results. Balance library order on a quiet host and include a byte-identical library control. If the control cannot resolve the budget, report the run as inconclusive. Do not average away a failing case or widen the budget after seeing the results.

**Feedback requested from API and VOL maintainers:** Are the function names clear that the size is a *maximum*? Is it acceptable for other connectors to ignore an explicit cap? Is +5% the right limit for unchanged applications? Agreement on those points would justify testing a release candidate, not shipping the discovery branch.
