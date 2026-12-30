#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 || ! -d ${1:-} ]]; then
    echo 'usage: bash run.sh EXTERNAL_CODEC_BUILD_DIR' >&2
    exit 2
fi
unset CDPATH
src=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
build=$(cd -- "$1" && pwd -P)
archive=$build/libobjstore_store.a
if [[ ! -f $archive ]]; then
    echo "Missing codec archive: $archive" >&2
    exit 1
fi

scratch=$(mktemp -d "$build/scoped.XXXXXXXX")
trap 'rm -rf -- "$scratch"' EXIT
export TMPDIR="$scratch"
cd -- "$scratch"
flags=(-std=c++23 -O2 -I"$src/../../include")
g++ "${flags[@]}" -c "$src"/{codec,io,reader,writer}.cpp
for target in scoped qualify; do
    main=main.cpp
    if [[ $target == qualify ]]; then main=qualify.cpp; fi
    g++ "${flags[@]}" "$src/$main" codec.o io.o reader.o writer.o \
        "$archive" -lcrypto -lz -o "$build/$target"
done

python3 -B "$src/test.py" "$build/scoped"
"$build/qualify" "$scratch/store"
