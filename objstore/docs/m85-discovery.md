# M8.5: finding the newest publication

`native_s3_slots_discovery` compares the experimental `s3_slot_store_t::get_ref_fast`
with the original `get_ref` scan. Only the offline fixture opts in. Publication,
recovery and the public read-only driver do not switch to the new search.

The search assumes strongly consistent reads and a single branch lineage. Writers
must create consecutive slots starting at 1 and retain them permanently. An optional
hint is a slot number, not evidence that the slot exists. The client reads that slot,
expands the search upward if occupied, and narrows the interval by binary search.
An absent hint gives an upper bound, not a branch tip. The reader checks the
candidate's predecessor when present and requires a definite missing successor
observed after the candidate. If the successor has appeared, discovery continues.
A later publication can of course advance the branch after that observation.

The search checks the records it reads, including lineage consistency between
sampled records. It cannot detect every gap or corrupt record in skipped history.
It is not a substitute for inspecting the whole history or reconciling a journal.
An ambiguous error or exhausted request budget is not evidence of absence.

## Loopback measurements

These are GET requests for discovery alone on a fresh client, including missing
keys but excluding setup and admission. They are not latency or live S3 results.

| Published slots | Full scan | Fast, no hint | Fast, current hint |
| ---: | ---: | ---: | ---: |
| 1 | 2 | 2 | 2 |
| 2 | 3 | 4 | — |
| 16 | 17 | 11 | 3 |
| 64 | 65 | 15 | — |
| 512 | 513 | 21 | 3 |

At depth 512 a stale hint of 505 took 9 GETs and an overshoot to 4096 took 25.
A poor hint or short history can cost more than a scan. At depth 64 a budget of
15 discovery requests sufficed for the fast search but not the scan. With only
14 requests neither returned a tip.

Use the [M8.4 build configuration](m84-transport.md) and run
`ctest -V -R '^native_s3_slots_discovery$'` from the build directory for the counts.
