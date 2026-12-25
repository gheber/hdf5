# M8.9e: adaptive radix storage

From the workspace root, with shared HDF5 installed under `$HOME/.local`:

```sh
b=build/hdf5/release/m89-175442
cmake -S worktrees/hdf5/test/m89-175442/objstore -B "$b" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_PREFIX_PATH="$HOME/.local" \
  -DOBJSTORE_WITH_HDF5=ON -DOBJSTORE_ENABLE_TEST_HOOKS=ON -DOBJSTORE_WITH_S3=OFF
cmake --build "$b" -j4 --target bench_native_traffic
(cd "$b" && ./bench_native_traffic adaptive >adaptive.csv && \
  ./bench_native_traffic adaptive >repeat.csv && cmp adaptive.csv repeat.csv && cat adaptive.csv)
```

Each case starts with an empty local store and a 10 MiB native engine image
(2,560 pages of 4 KiB). The first commit writes either 512 distinct pages
(`std::mt19937(89)` modulo 2,560, discard duplicates, write in address order)
or the entire image. The second overwrites the lowest mapped page. Both
snapshots pass full readback. Hybrid promotes ten 1 MiB extents; the edit
demotes one. The other cases use fixed mapping.

Two runs produced identical CSV. All sizes below are radix object bytes only.

| Workload | Tip nodes | Tip actual / dense | History nodes | History actual / dense |
|---|---:|---:|---:|---:|
| Random 20% | 11 | 25,760 / 135,520 | 13 | 29,152 / 160,160 |
| Dense | 11 | 123,744 / 135,520 | 13 | 136,608 / 160,160 |
| Hybrid native extents | 2 | 12,864 / 24,640 | 3 | 13,408 / 36,960 |

Tip counts unique node IDs reachable from the final root. History takes the
union across both roots, including the tip, and checks its count and bytes
against the node directory. Actual sizes come from store metadata. Dense is
12,320 bytes per ID **at the same tree shape**, not a second writer run.
The sparse tip saves 81.0%. For dense data only the root shrinks. Hybrid also
avoids nine full leaves compared with fixed mapping; that is separate from
codec savings. Packs, commits, journal files and request traffic are excluded.
