# Native map lookup profile (discovery, not a release claim)

Follow-ups: [Smaller heap direct blocks with checksums enabled](heap-block-report.md)
and [a datatype conversion no-op fast path](conversion-fastpath-report.md) measure two of
the candidates below. The observations in this original report describe the earlier baseline.

> **Historical method correction.** The measurements below were taken with an earlier
> version of the harness and were not rerun; the numbers are unchanged. In that version
> `GET` saved the returned bytes and verified them after the timed loop. `EXISTS` instead
> overwrote a single timed Boolean and then reissued an untimed lookup for every key. Those
> extra lookups gave later `EXISTS` passes additional metadata cache warming, and the
> reported hit statistics included both the timed and the untimed calls. The current harness
> saves and verifies every timed Boolean, and it snapshots the metadata cache statistics
> before verification, with no verification lookups between passes. The numbers in this
> report do not come from that method. Commands for the fixes and regression checks are in
> [test-fixes-report.md](test-fixes-report.md).

Branch `default-map`, base commit `0b341420908`. No library source in the worktree was
changed for this profile. The lookup harness `map_lookup_profile.c` and this report are
archived in the repository. All binaries, data files and raw profiler output live outside
the repository in `build/hdf5/profile/`.

## Question

`map_gdbm_bench` measured 2.39 us per lookup at 10k entries and 23.47 us at 100k entries for
the native map, against 0.40 us and 0.83 us for GDBM (8-byte keys, 64-byte values, random
keys, file reopened first). Where does the native time go?

## Method and environment

- Host: AMD EPYC virtual machine, 12 CPUs, nominal 2.8 GHz, GCC 15.2.0, Valgrind 3.26.0.
- Library: `build/hdf5/profile/rwdi`, RelWithDebInfo (`-O2 -g -DNDEBUG`), shared,
  `HDF5_ENABLE_MAP_API=ON`.
- Harness: `docs/native-map-bench/map_lookup_profile.c`. `build` writes a map; `lookup`
  reopens the file read-only and times only the `H5Mget` / `H5Mexists` calls. Same key
  sequence as `map_gdbm_bench`. Verification as run for the original measurements: `GET`
  saved the returned bytes and compared them after the timed loop. `EXISTS` overwrote a
  single timed Boolean, then reissued an untimed lookup for every key (see the historical
  method correction above).
- `perf` is blocked on this host. Callgrind (instruction counts, `Ir` only) works.
  Callgrind wall times in its logs are meaningless and are not used.
- Instrumented copy: `build/hdf5/profile/instr-src` (external copy of the source tree) and
  `build/hdf5/profile/instr-bld`. Its `H5Mnative.c` differs from the original only by `rdtsc`
  counters around the phases of `H5M__operate` (diff against `build/hdf5/profile/H5Mnative.c.orig`).
  Cycle numbers include about two `rdtsc` reads per phase (small, not subtracted) and assume
  the TSC runs at about 2.8 GHz (not checked).

## Result 1: the 23.47 us baseline is mostly a cold, undersized metadata cache

Release harness, 20000 random `get` per pass, default metadata cache, one open handle
(`build/hdf5/profile/run/lookup_default_rel.txt`, `lookup_mdc_sweep_rel.txt`):

| entries | pass 1 (cold) | passes 2 to 4 | notes |
|---|---|---|---|
| 10k | 3.20 us | 2.63, 2.52, 2.38 us | hit rate 1.0 |
| 100k | 22.2 us | 5.51, 4.95, 5.53 us | hit rate 0.959 then 0.968; cache grew 2 MiB to 8 MiB |

Fixed cache size, 100k entries, `get random` (same sweep file):

| cache | per op in passes 1 to 4 | hit rate |
|---|---|---|
| 1 MiB | 34.2, 33.3, 32.5, 35.6 us | 0.73 |
| 4 MiB | 21.0, 19.3, 19.9, 23.3 us | 0.83 |
| 32 MiB | 6.3, 3.7, 3.3, 4.4 us | 0.99 then 1.0 |
| 64 MiB | 5.0, 3.2, 3.6, 3.2 us | 0.99 then 1.0 |

The 100k file is 9.5 MB and the library default cache starts at 2 MiB. The 23.47 us baseline
is therefore the cold pass, where the cache is thrashing and then growing. Warm, with the
whole file cached, native is 3.2 to 3.6 us at 100k and about 2.0 to 2.7 us at 10k. GDBM is
0.83 us at 100k. So even fully warm the native map is about 4x slower, and cold it is about 28x.

## Result 2: callgrind at 100k with the default cache

`run/cg_100k_get_random.out`, `run/cg100k_default_incl_full.txt`: 10000 lookups (two passes of
5000), 1,729,760,303 Ir in total, about 173k Ir per lookup. Metadata cache hit rate was 0.765
and the cache stayed at 2 MiB (too few operations for the adaptive resize to trigger, unlike
the timed runs above, so this is the cold, thrashing regime only).

Inclusive Ir under `H5M__operate` (99.3% of the run):

| function | Ir | share |
|---|---|---|
| `H5C_protect` (all cache misses and hits) | 1,647.8 M | 95.3% |
| `H5HF__man_dblock_protect` (fractal heap direct block) | 1,378.7 M | 79.7% |
| `H5_checksum_lookup3` via `H5HF__cache_dblock_verify_chksum` | 1,155.3 M | 66.8% |
| `H5HF__cache_dblock_deserialize` (memcpy of the block) | 196.8 M | 11.4% |
| `H5B2__protect_leaf` (B-tree leaf) | 262.7 M | 15.2% |
| of which `H5B2__cache_leaf_verify_chksum` | 184.6 M | 10.7% |
| of which `H5B2__cache_leaf_deserialize` | 61.3 M | 3.5% |

Callee counts from `callgrind_annotate --tree=caller`: 7,564 direct block loads at about 152.7k
Ir per checksum verification, plus about 26k Ir per block copy; 9,064 leaf loads at about 20.4k
Ir per verification. Seven and a half thousand direct block loads for 10000 lookups means 0.76
heap block loads per lookup.

Interpretation: a 72-byte pair lookup forces the cache to load and checksum a whole fractal
heap direct block. The direct block size cap is `H5O_FHEAP_MAN_MAX_DIRECT_SIZE` (64 KiB,
`src/H5Oprivate.h`), and the map sets `hc.checksum_dblocks = true` (`src/H5Mnative.c`, two
places). The per-load cost of about 153k Ir is consistent with a 64 KiB block at roughly 2.3 Ir
per byte; I did not measure the actual block size of the loaded blocks.

The tie-break path is not the problem: `H5M__bt2_compare` is called 158,158 times but reaches
`H5HF_op` only 10,000 times, once per lookup, for the final key comparison on the matching
hash. That single `H5HF_op` is where the direct block load lands.

## Result 3: warm instruction cost is flat from 10k to 100k

Differences between one-pass and two-pass callgrind runs with a 64 MiB cache
(`run/cg_ss_*_p1.log`, `*_p2.log`, hit rate 1.0 in pass 2):

| entries | pass 2 Ir | per lookup |
|---|---|---|
| 10k | 90,784,384 - 48,710,188 = 42.07 M | 8.4k Ir |
| 100k | 156,934,373 - 110,300,653 = 46.63 M | 9.3k Ir |

The warm instruction count per lookup is about the same at both sizes. The warm time
difference between 10k and 100k (below) is therefore memory stalls on a 9.5 MB working set
(deeper tree and more distinct pages), not extra library work. This is an inference from
instruction counts only; no cache-miss counters were available.

## Result 4: where the fixed per-lookup cost goes

Callgrind, 10k entries, 64 MiB cache, 10000 lookups (`run/cg10k_incl_full.txt`), inclusive Ir,
share of the whole run. Cold fill of 142 cache entries is included but small.

| function | share |
|---|---|
| `H5B2_find` (including `H5AC_protect`, 21.0%, and `H5B2__locate_record`, 21.0%) | 33.1% |
| `H5M__convert`, two calls per lookup (`H5T_path_find` 6.2%, `H5T_convert` 3.8%) | 21.8% |
| `H5HF_op` (single key comparison) | 14.5% |
| `H5M__pair_read` (`H5HF_read` 8.9%) | 9.9% |
| `H5AC_unprotect` | 7.5% |
| `H5_checksum_lookup3` (hash of the 8-byte key, about 600 Ir) | 6.6% |
| `H5B2_open_checked` + `H5HF_open` + closes, repeated on every call | about 12% |

Cycle breakdown from the instrumented copy, cycles per `H5Mget` inside `H5M__operate`
(`run/pass4_*`, `run/pass1_*`, and the earlier `run/instr_*`):

| phase | 10k, default cache (4 passes) | 100k, 64 MiB (4 passes) | 100k, default (4 passes) |
|---|---|---|---|
| pre (checks, verify, calloc) | 294 | 310 | 317 |
| `convert_key` | 864 | 885 | 865 |
| heap open + id length | 427 | 433 | 435 |
| B-tree open (checked) | 511 | 343 | 365 |
| hash + `H5B2_find` | 2,844 | 7,946 | 25,131 |
| `pair_read` | 679 | 792 | 823 |
| `convert_value` | 876 | 922 | 1,099 |
| B-tree close | 82 | 173 | 176 |
| heap close + free | 221 | 228 | 241 |
| total in `H5M__operate` | 6,994 | 12,183 | 29,607 |

Single pass of 20000 (pass 1, includes cold misses): 100k default cache `H5B2_find` 60,441
cycles (65,695 total, 23.5 us at 2.8 GHz, matching the 24.2 us wall time of that pass); 100k with
64 MiB 10,178 (14,032 total); 10k default 2,905 (6,672 total).

Steady state derived from the cumulative 4-pass and the 1-pass numbers, as
(4 x four-pass average - pass 1) / 3: 100k default cache about 13.4k cycles in `H5B2_find` and
17.6k total (6.3 us, wall time 6.6 us); 100k with 64 MiB about 7.2k in `H5B2_find` and 11.6k
total (4.1 us, wall time 4.4 to 4.7 us); 10k default about 7.1k total (2.5 us, wall time 2.8
to 3.2 us). Instrumented wall times are higher than the release harness because of the
counters.

Everything except `H5B2_find` and the final key comparison, that is the per-call setup and
teardown of the heap and B-tree objects, two datatype conversions, the pair read and the cache
unprotect, costs about 4.1k cycles (about 1.5 us) at every size. That fixed part alone is
about twice GDBM's total lookup time at 100k (0.83 us).

## Findings, in order of size

1. Cold or undersized metadata cache: 100k default-cache cost per op is 22 to 25 us on pass 1
   and 5 to 7 us once the cache has grown. Each miss loads and checksums a direct block of up
   to 64 KiB plus a 4096-byte B-tree leaf. Checksum verification is 67% (direct blocks) plus
   11% (leaves) of all instructions in the thrashing run, copying the block another 11%.
2. Warm cost at 100k with a cache that holds the file is 3.2 to 3.6 us. Instruction count is
   flat against 10k, so the gap is memory stalls plus a deeper `H5B2_find`.
3. Fixed per-call overhead of about 1.5 us at every size: reopening the heap and B-tree on
   every call, two `H5T_path_find` plus conversions (even though key and value are byte-identical
   types in this benchmark), and `H5HF_read` of a pair that was just visited by `H5HF_op`.
4. `H5Mexists` measured slightly cheaper than `get` at 10k (about 2.0 us against 2.4 to 2.6 us
   in passes 2 to 4). I did not read the code path to confirm why, and it was not profiled.

## Candidate changes at the time of this profile

These were hypotheses from the original profile. Smaller blocks have since been measured
in [the heap report](heap-block-report.md), with checksums kept enabled. The identical-type
conversion candidate has also been measured in [the conversion report](conversion-fastpath-report.md).
The other library optimizations below remain unimplemented.

- Turn off `checksum_dblocks` for map heaps, or checksum smaller blocks. Targets about 67% of
  instructions in the cold regime. Costs integrity checking, and the setting is stored in the
  file, so this is a format decision.
- Lower `max_direct_size` so one miss loads less than 64 KiB for a 72-byte pair.
- Cache the open heap and B-tree objects in the map handle instead of reopening them per call.
- Skip `H5T_path_find` and conversion when the file type and memory type are equal.
- Reuse the key bytes that `H5HF_op` already sees instead of a second `H5HF_read` of the pair.
- For the benchmark: report pass 1 and passes 2 to 4 separately, and state the metadata cache
  size, since the current single number mixes a cold start with the warm cost.

## Limitations

- Instruction counts (`Ir`) only. No cache-miss, branch or IPC data (`perf` blocked).
- Callgrind default-cache run covers only 10000 lookups at the initial 2 MiB cache, so it
  describes the thrashing regime, not the grown 8 MiB cache of the timed runs.
- Timing noise: single runs on a shared virtual machine; no repeated trials with a spread.
  The earlier sweep shows pass-to-pass variation of 10 to 20% at the same setting.
- The harness comment says the instrumented counters are zeroed before every pass, but the
  4-pass runs reported `ops=80000`, so the counters were cumulative in those runs. The steady
  state numbers above are derived from the 1-pass and 4-pass dumps for that reason. The
  harness file was not changed.
- The earlier `run/instr_*` files do not record how many passes they covered
  (`ops=20000` each); they agree roughly with the fresh runs and are used only as a cross-check.
- No GDBM profile was taken; GDBM figures are from the earlier baseline
  (`run/base_10k.txt`, `run/base_100k.txt`). GDBM's header is absent on this host, so its entry
  points are declared by hand in `map_gdbm_bench.c`.
- Direct block size per loaded block, and tree depth at 100k, were not read from the file.
- No change was made to library source. This report and its harness archive the experiment.

## Artifacts

All under `build/hdf5/profile/` unless noted.

- `run/base_10k.txt`, `run/base_100k.txt`: GDBM comparison baseline.
- `run/lookup_default_rel.txt`, `run/lookup_mdc_sweep_rel.txt`: release harness timings.
- `run/cg_*.out`, `run/cg_*.log`: callgrind data and logs.
- `run/cg10k_incl_full.txt`, `run/cg100k_default_incl_full.txt`,
  `run/cg100k_mdc64_incl_full.txt`, `run/cg10k_caller.txt`: annotated inclusive profiles.
- `run/instr_*.txt`, `run/pass4_*.txt`, `run/pass1_*.txt`: rdtsc phase breakdowns.
- `instr-src/`, `instr-bld/`, `H5Mnative.c.orig`: instrumented external copy and its original.
- Repository: `docs/native-map-bench/map_lookup_profile.c`, this report.
