# Should native maps expose the heap block cap at creation?

**Keep 64 KiB as the default.** The [repaired prototype](#compatibility-fixes)
resolves both problems found in the original review: default creation lists
travel back to the pre-option library, and the shared default cannot select a
smaller cap. The [installation checks](#installed-interface) found that the
experimental declarations and exports did not agree with the map build option.
The public API on the discovery branch now fixes that mismatch. For the
proposed contract and the remaining release decisions, see the
[draft heap cap RFC](../native-map-heap-cap-rfc.md). The measurements below
are from the prototype, not the public API commit.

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
These timings predate both the getter cleanup repair and the compatibility fixes.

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

These are the **original** results, obtained after the getter repair but before
the encoding and default-isolation fixes. The baseline is the map-enabled
library on this branch before the option, not every released HDF5 library.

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
block checksums, and the same managed limit in both destinations.

## Compatibility fixes

**Encoding.** The new prototype filters only map creation lists. On both the
size query and the write, it skips the cap *before* the ordinary encoder
counts or writes its name when its value is 65,536. The property stays
registered with its `size_t` encoder and decoder, so a smaller cap is not lost.
A missing field on decode takes the registered 64 KiB default. Other list
classes use the original encoder.

| List encoded by the repaired prototype | Bytes in these builds | Pre-option decoder | Supporting decoder |
|---|---:|---|---|
| Untouched, explicitly 64 KiB, or reset from 8 to 64 KiB | 75 | Accepted; identical bytes to the baseline | 64 KiB |
| Built-in default after attempted writes | 75 | Accepted; identical bytes to the baseline | 64 KiB |
| Explicitly 8, 16, or 32 KiB | 103 each | Rejects the unknown property, as expected | The requested cap |

The test compares the *whole buffer*, not just its length. It repeats the
exchange with a non-default inherited attribute setting and checks that setting
on decode. The baseline also writes lists for the new reader. In a separate
exchange, the earlier and repaired option libraries read all four caps from
each other. Rejection of an opt-in **property list** by the pre-option library
is not rejection of the **map file**.

**Default isolation.** The cap's set and delete callbacks reject changes on
`H5P_MAP_CREATE_DEFAULT`. The delete check also prevents `H5Pcopy_prop` from
replacing the cap there. These checks use the list ID, not the class: a caller
can still change a private list, including a copy of the built-in one. No
lookup code or heap format changed.

In both Debug and RelWithDebInfo builds, typed and generic writes failed on
the shared list. Named and anonymous maps created with either `H5P_DEFAULT`
or the explicit built-in ID all stored **65,536 bytes**. A separate process
using the pre-option library inspected the heap headers of all nine maps;
it saw 8 KiB on a map created from a decoded list and the selected caps on
private copies. A supporting reader reopened each map, encoded its creation
list, and exchanged that buffer with both readers.

All **48 expected decode outcomes per build** passed. So did the three native
map test programs, 27 creation-option test groups, and six getter close-error
controls in each build. The Debug generic property tests (`testhdf5 -o genprop`)
also passed. The build records and focused test logs are under
`build/hdf5/{debug,release}/heap-cap-compat-20261207T115003Z/`; the exchange
and inspection records are in `heap-cap-compat-final-20261207T115839Z/` beside
each build. The older libraries still reproduce both original failures.

## Full regression on the repaired prototype

All **2,640 enabled tests passed** on the repaired prototype. The map-enabled,
serial Debug build had assertions on. The JUnit results matched the configured
inventory by test name: 37 tests disabled by configuration, no runtime skips,
and no missing tests. The build used a fresh archive of `5c4ed68f9de`. All four
generated sources and both experimental headers matched the inputs to the
focused compatibility checks. The 27 creation-option groups and six getter
cleanup controls also passed on this build. The baseline inventory was the same;
the baseline itself was not rerun. This was not a performance test.

## Installed interface

This section records the pre-API experiment. For the current installed functions
and their regression test, see [Native map heap cap](../native-map-prototype.md#native-map-heap-cap).
Use the pre-API revision `7686626e710` to replay the isolated experiment below.

A C client compiled with only the map-enabled installation's `hdf5.h` created
and reopened a default map. Its creation list reported **65,536 bytes** through
`H5Pget`. The shared library exported the experimental cap setter and getter,
but neither function was declared by the installed headers. Compiling a client
that took their addresses failed at those two names. A working prototype
symbol is not yet a public interface.

The **map-disabled** build and staged install also succeeded. An ordinary C
client created a file. `H5Mcreate` was absent from the shared library, as
expected, but the library still exported **both cap functions** and registered
`map_heap_max_direct_size` on map creation lists. Registration and public
function availability are separate decisions: the existing map iteration
hints in `src/H5Pmapl.c` register properties even with maps disabled, but
guard their typed functions with `H5_HAVE_MAP_API`.

A client that used only the generic property-list API decoded and re-encoded a
list in three processes: first with maps enabled, then disabled, then enabled
again. All four caps survived. The 64 KiB buffer stayed byte-identical to the
75-byte baseline. For 8, 16, and 32 KiB, the first re-encode moved the cap field
to a different position. The field and all other data were unchanged. Relaying
a list does not require the ability to open a map.

The build, JUnit file and staged install checks are under
`build/hdf5/debug/heap-cap-compat-full-20261207T121538Z/`. See
`repaired-suite.json` for the suite counts, `map-on-observed.json` and
`map-off-observed.json` for the installed interfaces, and `relay/verified.json`
for the exchanged buffers. The map-disabled build had install and client
checks, not a full test run.

## What still needs to pass

For an adoption patch, follow that precedent. Declare and export the typed
cap functions only when map support is enabled. Keep the list representation
readable without map operations. Add permanent tests that compile a consumer
against the installed header, check the disabled symbol table, and exercise
the default encoding and shared-list isolation. Specify what a connector that
does not support a smaller cap must do. No public API name is committed here.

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

**To test the fixes** on Linux from the workspace root, use a fresh external
build directory. No historical fixture or performance run is required. Use
`--mode Debug` on the `baseline` stage for the assertion-enabled variant.

```sh
BENCH=worktrees/hdf5/default-map/docs/native-map-bench
OUT=build/hdf5/release/heap-cap-$(date -u +%Y%m%dT%H%M%SZ)
for stage in baseline prototype tools; do
    python3 "$BENCH/heap_block_option.py" "$stage" --output "$OUT" || exit 1
done
python3 "$BENCH/heap_option_compat.py" --candidate "$OUT" --output "${OUT}-checks"
```

**To reproduce the original findings**, use `--retained` instead. The
[C probe](map_heap_option_compat.c) builds against the unchanged map library and
the getter-corrected prototype from the [cap experiment](heap-block-option-report.md).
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
