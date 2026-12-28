# M6.4 local engine memory

From the workspace root, with the existing Ninja archives current:

```sh
probe=$PWD/worktrees/hdf5/feature-object-store-vfd/objstore/bench/memory.sh
cd build/hdf5/release/m64-store-011548
ninja -n bench_store_trace
bash "$probe"
```

The script reuses `ninja -t commands bench_store_trace` (GCC 15.2, -O2 -g -DNDEBUG), redirecting source, object, dependency and binary names. It schedules three trials. The time limit interrupted trial two; use only trial one in `memory.n37TBjPS/raw.csv` under this build. A complete script run renames raw.csv to memory.csv. All 20 first-trial processes had distinct IDs. Separate processes created genesis and verified EOF and every page after each case. Each publication must succeed.

Fixed / hybrid, one sample each:

| Operation | Peak RSS KiB | new calls | Requested bytes |
|---|---:|---:|---:|
| Empty branch open/close |9216 / 9204|27 / 27|7222 / 7230|
| Dense 1 MiB |12412 / 12260|860 / 860|3225388 / 3225399|
| Dense 4 MiB |15408 / 15468|3228 / 3191|9735211 / 9681978|
| Dense 16 MiB |28100 / 28104|12661 / 12516|35720126 / 35509449|
| 1 edit |9648 / 9624|133 / 126|154927 / 105449|
| 16 edits |9620 / 9660|1768 / 1747|2383833 / 2235377|
| 64 edits |9692 / 9692|7000 / 6972|9516297 / 9318352|
| Tip after 1 |9220 / 9216|47 / 47|65648 / 65656|
| Tip after 16 |9236 / 9248|47 / 47|65656 / 65664|
| Tip after 64 |9248 / 9264|47 / 47|65656 / 65664|

Dense writes stream 4 KiB stack pages into one publication with 256 pages per pack. History starts from a separately built 4 MiB image. Edit i (zero based) publishes one byte at offset 5 of page 37i modulo 1024 in a new session. Tip opens the branch in another process and checks the last edited page. Depth counts publications, not distinct changes: write 53 (zero based) stores the original value 0x35, so the 64-publication case changes 63 bytes.

Dense peak rose with size for both maps. History allocation traffic grew with edit count, but peak stayed near 9.5 MiB and tip calls stayed flat. Linux `/proc/self/status` VmHWM includes startup and libraries. Ordinary global C++ new/new[] counters cover store open through teardown, including writer journal and path strings, not aligned allocation or direct malloc. Bytes are cumulative, not live. Path lengths differ. No baseline subtraction, HDF5 layer, cache eviction or statistical claim about small differences.
