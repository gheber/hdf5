#!/bin/bash
# Run from the configured Ninja build directory with current engine/store archives.
set -euo pipefail
bench=$(cd "$(dirname "$0")" && pwd)
build=$PWD
commands=$(ninja -t commands bench_store_trace)
compile=$(grep ' -c .*/bench/store_trace.cpp$' <<<"$commands")
link=$(grep ' -o bench_store_trace ' <<<"$commands")
obj=CMakeFiles/bench_store_trace.dir/bench/store_trace.cpp.o
compile=${compile//$obj/memory.o}
compile=${compile% -c *}
link=${link//$obj/memory.o}
link=${link//CMakeFiles\/bench_store_trace.dir\/link.d/memory.link.d}
link=${link/ -o bench_store_trace / -o bench_memory }
bash -ec "$compile -c \"\$1\"" _ "$bench/memory.cpp"
bash -ec "$link"

out=$(mktemp -d "$build/memory.XXXXXXXX")
echo "$out/raw.csv"
echo 'trial,operation,map,dense_mib,depth,pid,peak_kib,new_calls,new_bytes' > "$out/raw.csv"
measure() {
    local row
    row=$("$build/bench_memory" "$1" "$map" "$size" "$2")
    echo "$trial,$row" >> "$out/raw.csv"
}
for trial in 1 2 3; do
    maps=(fixed hybrid)
    if ((trial == 2)); then maps=(hybrid fixed); fi
    for map in "${maps[@]}"; do
        for case in 1:0 4:0 16:0 4:1 4:16 4:64; do
            size=${case%:*}
            depth=${case#*:}
            dir="$out/$trial-$map-$size-$depth"
            mkdir "$dir"
            cd "$dir"
            "$build/bench_memory" init "$map" "$size" 0 >/dev/null
            if ((depth == 0)); then
                if ((size == 1)); then size=0 measure empty 0; fi
                measure dense 0
            else
                "$build/bench_memory" dense "$map" "$size" 0 >/dev/null
                measure history "$depth"
                measure tip "$depth"
            fi
            "$build/bench_memory" verify "$map" "$size" "$depth" >/dev/null
        done
    done
done
mv "$out/raw.csv" "$out/memory.csv"
echo "Verified: $out/memory.csv"
