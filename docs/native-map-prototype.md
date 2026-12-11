# Native map discovery prototype

This branch implements an experimental native VOL backend for the existing
`H5M` API. It tests whether the version 2 B-tree and fractal heap primitives
can implement a useful map without a new storage engine. It is not a release
proposal, and its files must not be used for long-term storage.

## Build and test

Run these commands from the workspace root. All build and test output stays
outside the source checkout.

```sh
cmake -S worktrees/hdf5/default-map -B build/hdf5/debug/default-map -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DHDF5_ENABLE_MAP_API=ON \
  -DBUILD_TESTING=ON -DHDF5_BUILD_TOOLS=OFF -DHDF5_BUILD_EXAMPLES=OFF
cmake --build build/hdf5/debug/default-map --parallel 6
ctest --test-dir build/hdf5/debug/default-map \
  -R '^H5TEST-native_map$' --output-on-failure
```

The test is registered only when the map API is enabled. Its cases cover tree
growth and removal of 2,000 entries, datatype conversion, replacement without
duplicates, multiple handles, reopen, read-only refusal, missing keys, iteration
stop/resume and callback errors, anonymous maps, hard links, live unlinks,
all three heap storage classes, getters, a 64-bit lookup3 collision, lazy empty
map storage across all four heap block caps (including `H5Freopen`, multi-handle
materialization, and empty or emptied copies), direct `H5O_msg_decode`
validation, alternate B-tree layouts with root growth and boundary root
collapse, generic object open/close, link rename, weak file close, refresh
refusal, unsupported file modes and types, capability flags and
optional-operation queries, file-wide enumeration of open maps, strong file
close, identifier-registration failure cleanup through both H5M and generic
object-open APIs, failed link insertion cleanup, object copying with independent
storage, and checksum-valid malformed storage. `testhdf5 -o checksum` checks
`H5_checksum_lookup3_64` against independent reference vectors, and
`H5TEST-map_heap_cap` checks serialized file reopen and the map-disabled
`H5E_UNSUPPORTED` optional-operation refusal.

Use `H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST)` for
experiments. Creation and map access require a latest-format high bound.
With the map API disabled, the new header message is treated as unknown and
its mandatory-unknown flag prevents opening the map object.

## Minimal use

Creating a map with the default settings does not require a heap-cap call.
After checking each returned identifier and status, the core operations are:

```c
hid_t fapl = H5Pcreate(H5P_FILE_ACCESS);
H5Pset_libver_bounds(fapl, H5F_LIBVER_LATEST, H5F_LIBVER_LATEST);
hid_t file = H5Fcreate("experiment.h5", H5F_ACC_TRUNC, H5P_DEFAULT, fapl);
hid_t map = H5Mcreate(file, "squares", H5T_STD_I32LE, H5T_STD_I32LE,
                      H5P_DEFAULT, H5P_DEFAULT, H5P_DEFAULT);
int key = 7, value = 49, result = 0;
H5Mput(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &value, H5P_DEFAULT);
H5Mget(map, H5T_NATIVE_INT, &key, H5T_NATIVE_INT, &result, H5P_DEFAULT);
H5Mclose(map);
H5Fclose(file);
H5Pclose(fapl);
```

This abbreviated example omits error handling. The regression tests include
checked calls and reopening the file before reading values.

## Native map heap cap

The [draft heap cap RFC](native-map-heap-cap-rfc.md) explains why the choice is
per map and asks for review of the connector contract and the release criteria.

With `HDF5_ENABLE_MAP_API=ON`, `hdf5.h` declares `H5Pset_map_heap_block_size`
and `H5Pget_map_heap_block_size`. They take a map creation property list and
use bytes. The native connector accepts 8, 16, 32, or 64 KiB as the maximum
size of a direct heap block. The default is still 64 KiB. The starting block
size and managed object limit do not change. The setting does not resize an
existing map. A different VOL connector can ignore this native storage setting.

Pass a caller-owned list to the setter, then use it in `H5Mcreate` or
`H5Mcreate_anon`. Read the stored cap from the list that `H5Mget_create_plist`
returns, including for unmaterialized empty maps and after reopen or `H5Ocopy`.
Bits 0 and 1 of the map message's layout flags byte record the cap so empty maps
preserve it before a fractal heap exists; once storage is materialized on the
first successful `H5Mput`, the fractal heap header stores the same
`max_direct_size` and map open verifies that they match.

With map support off, neither typed function is declared or exported. Both
builds can copy, encode and decode the property list. At 64 KiB the encoding
omits the cap, so older readers still accept the list. Smaller caps require
a reader that knows the property.

`H5TEST-map_heap_cap` tests both configurations. To check an installation on
Linux, run the matching public client and export check (use `off` for a library
built without maps):

```sh
python3 test/check_map_heap_cap_install.py on "$prefix/include" "$prefix/lib/libhdf5.so"
```

## Storage design

A newly created native map writes only its object header and embedded map
message, with both storage addresses set to `HADDR_UNDEF`. Its key and value
datatypes are embedded in the map message; separate datatype messages would
interfere with the existing detection of named datatypes and datasets. The
version 2 B-tree and fractal heap are created lazily on the first successful
`H5Mput`, which inserts the first pair and publishes both storage addresses in
the map message.

Each index record is 24 bytes: a 64-bit `lookup3` hash
(`H5_checksum_lookup3_64`, Bob Jenkins' `hashlittle2` with a zero secondary
seed, storing `((uint64_t)b << 32) | c`) and a 16-byte heap identifier.
The heap object contains the converted key bytes followed by the converted
value bytes. The comparator first compares the 64-bit hashes, then compares all
key bytes when the hashes match. Distinct keys with the same hash remain
distinct.

The heap's existing tiny-object encoding stores sufficiently small pairs inside
the identifier itself. This gives an inline small-pair case without another
B-tree record class. Larger pairs use managed or huge heap objects.

Replacement inserts a new heap object, publishes its identifier in the existing
index record, then releases the old heap object. This also works for tiny
objects, which `H5HF_write` does not support rewriting. It is not a transaction:
a failure after publication can leave an update applied or old space unreclaimed.

Mutable tree and heap handles are opened for each operation. Separate map
handles share storage through the metadata cache. Whenever a handle still sees
`HADDR_UNDEF` storage addresses, it refreshes them from the live object header
so materialization through another handle or `H5Freopen` becomes visible
immediately. Once materialized, the heap and index header addresses do not move.
The existing open-object tracking delays deletion of an unlinked map until its
final handle closes.

`H5Mget_count` returns zero without opening a B-tree for an unmaterialized map,
and otherwise uses the B-tree's stored total record count. Iteration uses
`H5B2_iterate_range` to collect records in bounded batches (up to 96 records,
capped by key and pair size), releasing all protected B-tree nodes and
prefetching each batch's keys before invoking an application callback.
The order is 64-bit hash order with a bytewise key tie break, not numeric key
order or insertion order. Restart positions assume that the map has not been
modified. Do not modify the map, or close participating identifiers, in an
iteration callback.

## Experimental format

The map message uses experimental identifier `0x001c` and the
`H5O_MSG_FLAG_FAIL_IF_UNKNOWN_ALWAYS` flag. Identifier `0x001b` remains unknown
so that existing unknown-message test fixtures keep their meaning.
The B-tree class uses experimental identifier 13. Neither identifier is a
published allocation. A release would
need assigned identifiers and an explicit file-format compatibility policy;
this discovery branch does not add a new superblock version or library bound.

The map message body is encoded as follows. Integers use the HDF5 metadata
encoding, and addresses use the containing file's address width.

| Field | Bytes |
|---|---:|
| Message version, currently 0 | 1 |
| Hash algorithm, currently 1 for 64-bit `lookup3` (`H5_checksum_lookup3_64`) | 1 |
| Heap identifier length, currently 16 | 1 |
| Layout flags: bits 0–1 encode heap block cap (`0` = 64 KiB, `1` = 8 KiB, `2` = 16 KiB, `3` = 32 KiB); bits 2–7 reserved zero | 1 |
| Hash seed, currently written as zero | 4 |
| Encoded key datatype length | 4 |
| Encoded value datatype length | 4 |
| Fractal heap header address (`HADDR_UNDEF` when unmaterialized) | File address width |
| B-tree header address (`HADDR_UNDEF` when unmaterialized) | File address width |
| Key datatype encoding | Key datatype length |
| Value datatype encoding | Value datatype length |

Both storage addresses must be defined or both must be `HADDR_UNDEF`; a
half-defined pair is rejected on decode, encode, storage open, and delete.
`H5O__map_decode` enforces exact payload consumption (rejecting trailing bytes
in version 2 object headers and allowing only zero-filled `H5O_ALIGN_OLD`
alignment padding in version 1 object headers), rejects committed datatypes and
nonzero reserved layout flag bits, verifies that each embedded datatype's
declared byte length matches its re-encoded `H5O_msg_raw_size`, and applies the
same datatype validator (`H5M_native_check_type`) used at creation, open, and
copy.

New map B-trees are created with 4,096-byte nodes, 24-byte records, a split
threshold of 100 percent, and a merge threshold of 40 percent. On open and root
growth (`H5B2__split_root`), `H5B2__valid_map_layout` validates structural
capacity rather than requiring those fixed creation defaults: 24-byte records,
node sizes from 512 bytes to 1 MiB, depths up to 16, valid split and merge
percentages (`1 <= split_percent <= 100`,
`1 <= merge_percent < split_percent / 2`), and per-level capacity satisfying
`merge_nrec >= 1`, `split_nrec >= 2 * merge_nrec + 1`, and
`max_nrec >= 2 * merge_nrec + 2` without cumulative record overflow. Header,
internal node, and leaf node decoding enforce `node_nrec <= split_nrec`, root
consistency (including `all_nrec >= 2 * node_nrec + 1` for defined internal
roots), and per-child pointer bounds during internal node decode. Both removal
paths defer root collapse whenever merging would exceed the child level's
`split_nrec`. Map open validates the actual heap identifier width, verifies that
the heap header's `max_direct_size` matches the map message's layout flags, and
uses `H5B2_open_checked` to reject an unexpected class before constructing that
class's callback context. These checks are not a complete audit of the reused
decoders.

## Supported datatype contract

Keys and values can be fixed-length integers, floating-point numbers,
bitfields, or strings. Numeric datatypes must use their full storage precision,
have a zero bit offset, and fit within HDF5 datatype message encoding limits
(at most `UINT16_MAX / 8` bytes for numeric precision, and byte-sized field
positions and widths plus a 32-bit exponent bias for floating-point types).
Fixed-length strings bypass those numeric encoding limits; the combined stored
key and value size is limited to one MiB. Memory and file datatypes may differ;
conversion uses separate buffers and never modifies the caller's buffer.

Key equality is equality of all bytes after conversion to the map's stored
key datatype. It is deliberately not language-level numeric or string equality.
For example, positive and negative floating-point zero are distinct if their
converted encodings differ. NaN payloads are not normalized. Same-type fixed
strings include their trailing bytes in identity; callers must initialize the
whole buffer. Compound padding and variable-length serialization remain outside
this checkpoint.

## Map inspection tools

Build with `HDF5_BUILD_TOOLS=ON` as well as `HDF5_ENABLE_MAP_API=ON`.
For the focused inspection tests, also enable `BUILD_TESTING=ON` and
`HDF5_TEST_TOOLS=ON`. For example, from the workspace root:

```sh
cmake -S worktrees/hdf5/default-map -B build/hdf5/debug/default-map-inspection -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DHDF5_ENABLE_MAP_API=ON -DHDF5_BUILD_TOOLS=ON \
  -DBUILD_TESTING=ON -DHDF5_TEST_TOOLS=ON -DHDF5_BUILD_EXAMPLES=OFF
cmake --build build/hdf5/debug/default-map-inspection --parallel 6
ctest --test-dir build/hdf5/debug/default-map-inspection \
  -L map_inspection --output-on-failure
```

The fixtures are generated in the build tree. No binary map files are needed
in the source tree. Inspection does not change the experimental file format.

`h5dump experiment.h5` prints maps in mixed files, including key and value
datatypes, entry count, attributes, and entries. `h5dump -H experiment.h5`
prints metadata without reading the entries. Use
`h5dump -N /squares experiment.h5` to select a map, `-n` for a contents listing,
or `-a /squares/units` for an attribute. Multiple hard links are shown as
aliases. External links to maps use the external file's object identity tables.
`h5ls experiment.h5` lists maps and their entry counts. Its verbose mode also
prints the key and value datatypes. It does not dump map entry data.

The provisional text format is:

```text
MAP "squares" {
   KEY_DATATYPE H5T_STD_I32LE;
   VALUE_DATATYPE H5T_STD_I32LE;
   COUNT 1;
   DATA {
      KEY 7 VALUE 49;
   }
}
```

There is no map dataspace. Entry order is the backend's hash order, not
numeric or insertion order; group sorting options do not sort map entries.
Entries are streamed with reusable buffers, so memory use does not grow with
the number of entries. Lookup uses the original stored key bytes; a separate
copy is converted for display. The text is for inspection, not a lossless or
importable map serialization. In particular, distinct fixed string keys can
have the same printed text when only their trailing bytes differ. Floating
point text does not preserve NaN payloads.

XML output and raw or binary map export are refused with a nonzero status.
`h5stat` reports maps as their own object class; it is described in the next
section. `h5repack` is described in a later section. Ordinary objects still use
their existing tool paths.
Builds without the map API continue to reject the mandatory unknown map message.

## Map statistics

`h5stat` counts maps as a separate object class. Maps are no longer refused,
and they are not counted as groups, datasets, or "other" objects. With the map
API disabled, `h5stat` still refuses a file that contains a map, because the
library cannot open the map message.

```sh
h5stat experiment.h5        # whole report; map sections appear if there are maps
h5stat -M experiment.h5     # map counts and map metadata only
```

The logical statistics are:

- `# of unique maps`: a map reached by several hard links is counted once. The
  traversal identifies objects by token, so it needs no special case here. Soft
  and external links are counted as links, as before.
- `# of empty maps`, `Total # of map entries` and `Max. # of entries in a map`.
  Entry counts come from `H5Mget_count`, which reads the B-tree's stored record
  count. `h5stat` never iterates entries.

The storage accounting uses the native object information that already exists
for groups and datasets, so no new public function is needed. A private
object-class callback sums these parts for each unique map:

- object header size and unused header space, shown as `Maps` beside the other
  object header lines and in the map metadata section;
- the map's version 2 B-tree, as `B-tree` (0 bytes for an unmaterialized empty
  map);
- the fractal heap, as `Heap` (0 bytes for an unmaterialized empty map). For
  materialized maps, this is the library's own heap size, which includes the
  heap header, direct blocks, indirect blocks, huge object storage and the huge
  object index, and the heap's free space manager.

Map attributes are included in the existing attribute statistics. Their B-tree
and heap are counted once per unique map, with the attributes of other objects.
Map storage is added to the "File metadata" total of the `-S` summary.

Key and value pairs are stored in the heap, or, for pairs small enough for the
heap identifier, inside the B-tree records. The heap size therefore already
includes the pair data, and the tiny case adds nothing there. A map whose pairs
are all tiny grows only the B-tree. `h5stat` does not report a separate "raw
data" figure for maps and does not count pair bytes again.

Limitations:

- The heap figure is not split into tiny, managed and huge storage, because the
  existing internal size function returns one total. Free space inside the map's
  own heap blocks is not reported separately.
- The report does not include a histogram of entries per map, key or value
  datatype statistics, or entry-size statistics.
- Like the existing group and dataset figures, these are file space totals. They
  do not predict the size of a repacked file. `h5repack` rebuilds each index
  and heap, so counts are preserved while the byte figures can change.
- Files without maps print exactly the report they printed before. `-M` on such
  a file prints zero counts.

Run the generated-fixture tests with:

```sh
ctest --test-dir build/hdf5/debug/default-map-inspection \
  -R 'H5TOOLS-map-stat' --output-on-failure
```

The cases cover a mixed file, empty maps (verifying identical B-tree and heap
totals between fixtures that differ only by an unmaterialized empty map),
hard-link aliases against an alias-free copy of the same maps, tiny, managed and
huge storage, the default report, the storage summary, `h5repack` round trips,
and files without maps.
They compare numbers with each other rather than with fixed byte sizes, so
they do not depend on the heap and header layout.

## Map comparison

`h5diff first.h5 second.h5 /squares /squares` compares maps by key. A whole-file
or group comparison also compares maps alongside ordinary objects. Insertion
order, tree layout and heap addresses do not affect equality. Hard links and
followed soft or external links use the same comparison path.

The stored key datatypes must satisfy `H5Tequal`. Lookup and both iteration
passes use that stored datatype without native conversion. This preserves
signed zero, NaN payloads, fixed-string trailing bytes and hash collisions.
Numeric tolerances never apply to key identity.

Values use the existing `h5diff` scalar comparator, including absolute and
relative tolerances, system epsilon and NaN handling. Integer value types must
have the same sign; numeric value types must have the same class and a common
supported native representation. Endianness and width may differ. Verbose mode
warns about different stored value types. Fixed-string value datatypes must be
identical; their contents follow the existing string comparison rules, not the
bytewise key rules. Bitfield values use the existing byte comparison.

A key found in only one map counts as one difference. Value differences use
the existing scalar comparison counts. The `-n` limit applies across entries
of each map. Attributes use the existing attribute comparator and exclusion
options. As with datasets, attributes have their own comparison counts.

Report and verbose modes identify each missing key or changed value with
`key bytes 0x...`, in stored byte order, before value details. Default mode
prints difference counts; quiet mode prints nothing. Exit status is 0 for
no differences, 1 for differences, and 2 for comparison errors or unsupported
map comparisons. Different key types, incompatible value types, a map compared
with another object class, and dataset subset notation on a map are rejected,
not treated as equal. Map comparison requires an enabled map API.

Comparison makes a forward pass for absent keys and common values, then a
reverse pass for additional keys. It keeps two reusable value buffers rather
than collecting or sorting keys. Memory use for entries is independent of the
entry count, apart from the library metadata cache. Attribute traversal retains
its existing memory behavior. This checkpoint does not change the file format.

Run its generated-fixture tests with:

```sh
ctest --test-dir build/hdf5/debug/default-map-inspection \
  -L map_comparison --output-on-failure
```

## Map copying

`H5Ocopy` copies native maps within one file or between files. For an
unmaterialized or zero-entry source map, it preserves the datatypes, hash seed,
and heap block cap without allocating a destination fractal heap or B-tree. For
a populated map, it creates a new fractal heap (preserving the heap block cap)
and B-tree, reads each stored pair without datatype conversion, and inserts it
with a new destination heap identifier. The stored key and value bytes, datatype
definitions, heap block cap, and hash seed are preserved. The map message is
encoded using the destination file's address width and datatype versions.

Source storage headers and pair lengths are validated before copying their
contents. Each record's hash must match its stored key. Copying keeps a single
pair buffer, bounded by the existing one MiB pair limit, rather than collecting
all entries. The destination index is rebuilt; physical layout is not preserved.

Attributes and hard-link aliases use the normal object-copy machinery. The
`H5O_COPY_WITHOUT_ATTR_FLAG` option omits attributes, not entries. Shallow group
copy includes all entries of immediate maps but does not copy the contents of
deeper groups. Nested soft and external links are preserved or expanded according
to the ordinary copy flags. A selected source link is resolved as before.

`h5copy` now uses this support directly. For example:

```sh
h5copy -i experiment.h5 -s /squares -o copied.h5 -d /squares
h5diff experiment.h5 copied.h5 /squares /squares
```

The map API must be enabled. Both files must satisfy the prototype's serial,
non-SWMR and latest-format-high-bound restrictions. Copying
to a file does not make its format bounds more permissive. Existing destinations
are not replaced. The callback releases its partial storage on failure; later
message failures and failed insertion of the copied map's final link also
release that map's new storage. This is not a transaction or a guarantee of
rollback for an entire copied group hierarchy.

Library tests cover empty maps, tree growth, all three heap storage classes,
compact and dense attributes, different address widths, source deletion,
independent updates, collision keys, trailing string bytes, signed zero and NaN
payloads. Repeated failure tests check that map storage does not accumulate.
The copy tests also exercise a short soft-link cycle whose expanded hard link
needs more message space than the original soft link.

Run the command-line copy cases with:

```sh
ctest --test-dir build/hdf5/debug/default-map-inspection \
  -L 'map_copy|map_inspection' --output-on-failure
```

## Map repacking

`h5repack` copies each map with `H5Ocopy`, so keys, values, datatypes and the
hash seed are preserved and the destination index is rebuilt. Attributes are
copied by the existing repack attribute code, so object references and committed
datatypes in map attributes are recreated for the new file. Hard-link aliases of
a map are recreated. With `--merge`, maps reached through external links are
copied in place of the links, as for datasets.

```sh
h5repack experiment.h5 repacked.h5
h5diff experiment.h5 repacked.h5
```

Filter, layout and native-type options describe datasets and do not apply to
maps:

- A global option (`-f SHUF`, `-l CHUNK=4`, `-n`) changes datasets and leaves
  maps as they are.
- An option that names a map (`-f /squares:SHUF`, `-l /squares:CONTI`) is
  refused with a nonzero status before the destination is created or truncated.
- A format high bound below the latest (`--high=N`) is refused before the
  destination is created when the source contains a map, including a map reached
  through `--merge`, because maps need the latest format in the destination.
  `-L` is accepted.

Other failures, such as a failed copy part way through, can leave a partial
output file, as for ordinary repack. `H5Iget_file_id` accepts map identifiers so
that attribute copying can find the destination file.

Run the command-line repack cases with:

```sh
ctest --test-dir build/hdf5/debug/default-map-inspection \
  -R 'H5TOOLS-map-repack' --output-on-failure
```

## Lifecycle checkpoint results

The capability flags, optional-operation queries, file-wide enumeration and
strong close were checked in two separate Debug builds (Ninja, GCC), one with
`-DHDF5_ENABLE_MAP_API=ON` and one with it `OFF`:

| Build | Tests run | Result |
|---|---|---|
| Map API on | `native_map` (22 cases), `vol`, `testhdf5` (base, file, select), `links`, `links_env`, plugin `vol_plugin` | 14 of 14 CTest tests passed |
| Map API off | `vol`, `testhdf5` (base, file, select) and their clear/clean steps | all passed |

Notes on reproducing:

- With the API off, `native_map` is not a target; the `vol` test checks that no
  map capability flag is set in that build.
- A map-disabled build tree must run `ninja test/HDF5_TEST_LIB_files` before
  `testhdf5-base`, or `H5Fopen` of the `testfiles/*.h5` fixtures fails. That
  failure came from missing fixtures in the build tree, not from the library.
- The map-disabled build emitted 14 compiler warnings. All are in code this
  checkpoint does not modify (`const` qualifier discards in `H5system.c`,
  `H5FDfamily.c`, `H5FDsplitter.c`, `H5trace.c`, `tvlstr.c` and the `H5_GET_LAST_DELIMITER` macro use in `H5Fint.c`; always-true
  `assert` pointer comparisons in `H5Bdbg.c`, `H5B2dbg.c` and `H5Doh.c`).
  They were not changed here.
- The tests above were not run with MPI, with sanitizers, or in Release mode.

## Benchmark: native map and GDBM

`docs/native-map-bench/map_gdbm_bench.c` is a small, single-threaded program
that loads the same deterministic fixed-size byte keys and values into a native
map and into a GDBM file. It then reopens each file read-only, times random
lookups, and times one full key iteration. Every fetched value is compared with
the expected bytes, and the iteration count must equal the entry count, so a
wrong result aborts the run. Keys are 8 bytes (`H5T_STD_B64LE`, hashed
key values from splitmix64); values are fixed-length byte strings (default 64).
The program is bounded: at most 1,000,000 entries, 9 repeats and 4,096 value
bytes. It is not built by CMake.

GDBM comes from the host's installed runtime library (`libgdbm6t64` 1.26, the
`gdbm_version` string reports 1.26). No GDBM development header is installed on
the measuring host, so the program declares the six GDBM functions it uses
itself and links the shared library by path. Where the header is installed,
the declarations can be replaced by `#include <gdbm.h>`.

Reproduce from the workspace root:

```sh
cmake -S worktrees/hdf5/default-map -B build/hdf5/release/default-map-bench -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DHDF5_ENABLE_MAP_API=ON -DBUILD_TESTING=OFF \
  -DHDF5_BUILD_TOOLS=OFF -DHDF5_BUILD_EXAMPLES=OFF -DBUILD_STATIC_LIBS=OFF
cmake --build build/hdf5/release/default-map-bench --parallel 8 --target hdf5-shared
B=$PWD/build/hdf5/release/default-map-bench; S=$PWD/worktrees/hdf5/default-map
mkdir -p build/hdf5/release/bench-run
gcc -O2 -Wall -Wextra -I$S/src -I$S/src/H5FDsubfiling -I$B/src \
  -o build/hdf5/release/bench-run/map_gdbm_bench \
  $S/docs/native-map-bench/map_gdbm_bench.c -L$B/bin -lhdf5 -Wl,-rpath,$B/bin \
  /usr/lib/x86_64-linux-gnu/libgdbm.so.6
cd build/hdf5/release/bench-run
timeout 40  ./map_gdbm_bench . 10000  10000 3 64
timeout 100 ./map_gdbm_bench . 100000 20000 3 64
```

Measured on one host (AMD EPYC processor, 12 logical CPUs, ext4 on `/dev/sda1`, GCC 15.2, HDF5 Release `-O3 -DNDEBUG`, GDBM 1.26). Times are the
median of 3 repeats, in seconds. The machine was not idle (load average about
1.6 during the runs). Each file had just been written, so the page cache was
probably warm and lookup times probably do not include disk reads; this was
not verified.

| Entries | Lookups | Store | Insert (s) | Lookup (s) | Per lookup (µs) | Iterate (s) | File size (bytes) |
|---:|---:|---|---:|---:|---:|---:|---:|
| 10,000 | 10,000 | native map | 0.0491 | 0.0275 | 2.75 | 0.0085 | 972,966 |
| 10,000 | 10,000 | GDBM | 0.0435 | 0.0048 | 0.48 | 0.0020 | 1,351,680 |
| 100,000 | 20,000 | native map | 0.7490 | 0.4601 | 23.00 | 0.1371 | 9,519,067 |
| 100,000 | 20,000 | GDBM | 0.6990 | 0.0183 | 0.92 | 0.0294 | 15,781,888 |

A single 2,000 entry smoke run gave the same ordering. What the numbers show:

- Insert time is within about 15 percent of GDBM at both sizes.
- Random lookup is about 6 times slower than GDBM at 10,000 entries and about
  25 times slower at 100,000 entries. The native map's per lookup cost grew
  about 8 times for a 10 times larger map, while GDBM's grew about 2 times.
  The cause was not investigated. Possible contributors are the per operation
  open of the tree and heap handles described above and the default metadata
  cache size, but neither was tested here.
- Full iteration is about 4 to 5 times slower, consistent with the
  `H5B2_index` per key traversal described above.
- The native map file was 28 to 40 percent smaller than the GDBM file for
  these fixed 8 byte keys and 64 byte values. GDBM's size depends on its block
  size, which was left at the default. The reason for the difference was not
  investigated.

Limitations of these results:

- One host, one run of the whole procedure, 3 repeats per size, no confidence
  intervals. Treat differences under about 20 percent as noise.
- Only one key size, one value size, one random access pattern and one
  insert order were measured. No deletes, replacements, mixed read and write
  loads, concurrent access, large values, or maps larger than 100,000 entries
  were measured.
- The insert time includes file creation and the final close for both stores.
  The program does not call `fsync` itself. What either library does to flush
  on close was not checked, so insert times may or may not include device flush.
- HDF5 used default file access and metadata cache properties. No tuning of
  either library was attempted. The HDF5 library was built with the map API
  and without the test and tools targets.
- This is a measurement of a discovery prototype against a mature library.
  It does not establish a general ranking, and it does not support a claim of
  performance parity with GDBM.

## Limits and non-goals

- The backend is serial only. It rejects MPI file drivers and files opened in
  single-writer/multiple-reader mode.
- Strong file close closes any open map identifiers, as it does for other
  objects. Weak close keeps the file open until map handles close.
  File-wide object enumeration (`H5Fget_obj_count`, `H5Fget_obj_ids`) reports
  open maps through `H5F_OBJ_MAP` (`0x0040u`), which is part of `H5F_OBJ_ALL`
  (`0x005fu`) in both map-enabled and map-disabled builds (the legacy `0x001fu`
  all-files sentinel is still accepted). With map support disabled,
  `H5F_OBJ_MAP` queries return zero and the native connector rejects
  `H5VL_MAP_*` optional operations with `H5E_UNSUPPORTED`.
- Variable-length types, references, compound types, arrays, enums and opaque
  datatypes are not supported as keys or values.
- The native connector advertises `H5VL_CAP_FLAG_MAP_BASIC` and
  `H5VL_CAP_FLAG_MAP_MORE` only when the map API is enabled. It answers
  optional-operation queries for the new `H5VL_SUBCLS_MAP` subclass, using the
  `H5VL_MAP_*` operation numbers. `H5VL_MAP_OPTIONAL` is unused and is refused.
  Other connectors are not affected.
- Heap filters are not supported.
- `H5Orefresh` is refused before closing the caller's map handle.
- There is no crash recovery, journal, transaction guarantee or new durability
  promise. Flush remains subject to ordinary HDF5 and file-driver behavior.
- Command-line tool integration covers `h5dump`, `h5ls`, `h5diff`, `h5copy`,
  `h5repack` and `h5stat`; other tools have not been checked. There is no
  compact map storage, insertion-order index, dedicated inline record class,
  bulk API or parallel metadata protocol.
- The hash is not a security boundary. No collision-resistance or performance
  superiority over GDBM has been established by this prototype. The benchmark
  above measured it slower than GDBM for lookup and iteration.

The main implementation files are `src/H5Mnative.c`, `src/H5Mbtree.c`, and
`src/H5Omap.c`. The focused tests are in `test/native_map.c`.
