# Should native maps expose the heap block cap at creation?

**Keep 64 KiB as the default. Pursue a per-map opt-in, but do not ship the
prototype as written.** A smaller cap helps a specific workload. The prototype
also changes the behavior of callers who did not select a smaller cap. Two
compatibility checks below explain why that matters. This is a design review,
not a change to the library or an adopted public API.

## Where the option pays

These are paired changes in elapsed time for **8 versus 64 KiB in the same
option library**, not the cost of adding the option. The random lookup case
has 100,000 entries, eight-byte keys, and 64-byte values. There were eight
trials per cap. See the [cap experiment](heap-block-option-report.md) for the
other sizes and workloads.

| Metadata cache or workload | What changed with an 8 KiB cap |
|---|---|
| Fixed 1 or 4 MiB cache | Random GET and EXISTS took 49–61% less time. |
| Fixed 64 MiB cache | GET took 15% longer; EXISTS took 24% longer. |
| File size | The 64-byte-value file grew 2.31%. With 4,096-byte key/value pairs, the file grew 64.12%: two such pairs plus the header do not fit in an 8 KiB block. |

The managed-object case at 4,096 bytes is not the huge-object case at 4,097
bytes. The tiny and huge controls do not justify changing the default. Nor is
this a general write optimization: updates on the 100,000-entry fixture took
52% less time with the adaptive cache, but 39% more time with a 64 MiB cache.
These timings used the pre-repair prototype. The compatibility checks below
used the corrected library.

## Contract worth implementing

- Set the **maximum direct-block size in bytes** on a caller-owned map creation
  property list. Accept 8,192, 16,384, 32,768, or 65,536 bytes. This is not the
  initial allocation size, a file-wide setting, or a hint to resize an existing
  map or its cache. Make “maximum” explicit in the eventual API name.
- Use 65,536 bytes for `H5P_DEFAULT` and for an untouched list. Honor the
  setting on named and anonymous creation. Validate before allocating storage
  or linking a name; changing or closing the list afterward must not affect
  the map. Leave the 1,024-byte starting block, checksums, and 4,096-byte
  managed-object limit alone. A 4 KiB cap cannot fit that limit plus overhead.
- On native reopen, `H5Mget_create_plist` must return the cap stored in the
  heap header. A native `H5Ocopy` by a supporting library must preserve it for
  empty and populated maps. No new disk field or change to GET or EXISTS is
  needed. Keep the getter's property list private until storage closes succeed;
  release it on failure. This is what the corrected prototype does.
- Scope the guarantee to the native connector. Do not promise that a different
  VOL connector implements fractal heaps. Specify what happens to an explicit
  unsupported request. Keep declarations and exports consistent with the
  map-enabled build; the experimental header is not the installed interface.

## Two blockers found on valid inputs

**1. An untouched list no longer travels back to the baseline library.**
`H5Pencode2` encodes all properties with an encoder, not just changed values.
The prototype registers `map_heap_max_direct_size` with size encoders.
`H5P__encode_cb` emits the **name** before calling the value encoder;
`H5P__decode` in the baseline rejects an unknown name. These are property-list
buffers passed to `H5Pdecode`, **not native map files**.

| Writer and map creation list | Encoded bytes | Baseline decoder | Corrected prototype decoder |
|---|---:|---|---|
| Baseline, untouched | 75 | Accepted | 65,536 bytes |
| Corrected prototype, untouched | 104 | Unknown property | 65,536 bytes |
| Corrected prototype, explicitly 65,536 | 104 | Unknown property | 65,536 bytes |
| Corrected prototype, explicitly 8,192 | 103 | Unknown property | 8,192 bytes |

**Release criterion:** omit both the name and value when the effective cap is
64 KiB; a missing property must mean 64 KiB. Check default and explicit-64
buffers in both directions. Preserve non-default caps between supporting
libraries and document older decoders' rejection of those opt-in buffers.
Dropping the encode callback altogether would silently lose non-default caps;
emitting a zero-length value would still leave the unknown name.

**2. A shared list can override later default creation.** The typed setter
rejects the built-in `H5P_MAP_CREATE_DEFAULT` list. Setting 8 KiB on a private
list leaves a subsequent `H5P_DEFAULT` map at 64 KiB, as intended. In the same
process, the generic `H5Pset` accepted a write of the property on the built-in
list. The next `H5P_DEFAULT` map stored **8 KiB**, confirmed by inspecting its
heap in a separate process. This diagnostic deliberately wrote to a shared
list. Ordinary private-list use did not change the default, and the experiment
did not change any production default.

**Release criterion:** the effective cap for the canonical default must not
depend on the contents of a mutable singleton. The map API resolves
`H5P_DEFAULT` to the built-in list before native creation. Handle that ID
explicitly for this setting, or prevent mutation of the setting there. Check
named and anonymous default creation and the reported cap after generic as
well as typed property calls. Do not change other property classes to fix a
map-specific setting.

**File compatibility is separate.** Both map-enabled libraries read the
smaller-cap fixtures. In a cross-file copy of a 10,000-entry map with an 8 KiB
cap, the baseline's `H5Ocopy` created a 64 KiB heap. The corrected prototype
preserved 8 KiB. The independent inspector saw 10,000 managed objects, direct
block checksums, and the same managed limit in both destinations. The baseline
here is this branch before the option, not every released HDF5 library.

## What still needs to pass

The full serial Debug regression on the unchanged and corrected libraries
passed all 2,640 enabled tests in **each** build (37 disabled in each). The
corrected library also passed 27 option test groups and six getter close-error
controls. Those tests did not cover the two compatibility contracts above.
Add them to permanent tests alongside validation, reopen, and copy; also test
the installed public API with map support enabled and a build with it off.

Set a default-user slowdown budget **before** testing the final implementation.
The [default-cap comparison](exists-parity-report.md) held the executable,
fixture, and 64 KiB geometry fixed and did not set the property. For EXISTS
with a 64 MiB cache, the corrected library's paired median was −0.14% over 20
trials (approximate 95% interval: −3.75% to +6.60%). The earlier +13.4% did
not reproduce; it is not an adoption threshold or proof of zero cost. If the
budget is 5%, this result does **not** clear it. Use a quieter host, a fixed
trial plan, balanced library order, and byte-identical controls. Test GET and
EXISTS with both the adaptive and fixed cache. The cap matrix and the Debug
suite cannot substitute for that comparison.

## Evidence and replay

The [C probe](map_heap_option_compat.c) builds against the unchanged map
library and the corrected prototype from the [cap experiment](heap-block-option-report.md).
It exchanges ordinary encoded lists, checks default isolation in a separate
process, and copies the same read-only source map with each library. The
retained run at `build/hdf5/release/heap-cap-review-20261207T111729Z/` contains
the two compiler commands, 21 command records, and `review-checks.json`.
The three baseline decode rejections above are expected observations, not
three failed builds or damaged files.

To replay on the Linux host with the retained artifacts, run from the workspace
root. Use a **new** output directory outside the checkout and the measured
artifact tree. The [runner](heap_option_compat.py) compiles only the probes;
it does not rebuild either library or run a performance benchmark.

```sh
BENCH=worktrees/hdf5/default-map/docs/native-map-bench
RETAINED=build/hdf5/release/heap-option-20261207T003300Z
python3 "$BENCH/heap_option_compat.py" --retained "$RETAINED" \
    --output "build/hdf5/release/heap-cap-review-$(date -u +%Y%m%dT%H%M%SZ)"
```
