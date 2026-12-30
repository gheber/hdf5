#!/bin/sh
# Standalone build of append.cpp outside git. Uses the existing Release libraries of merge-adaptive-576ee7f and
# the matching HDF5 prefix. Run from anywhere: sh append_build.sh   (compile is single-threaded; max -j4 rule)
set -eu
HERE=$(cd "$(dirname "$0")" && pwd)
OBJ=$(cd "$HERE/../.." && pwd)
WS=${WORKSPACE:-$(cd "$HERE" && while [ "$(basename "$PWD")" != worktrees ] && [ "$PWD" != / ]; do cd ..; done; cd ..; pwd)}
LIBS=${LIBS:-$WS/build/objstore/release/merge-adaptive-576ee7f}
OUT=${OUT:-$WS/build/objstore/release/shaw-002846-native}
H5=${H5:-$HOME/.local}
mkdir -p "$OUT"
c++ -O3 -DNDEBUG -std=c++23 -Wall -Wextra -I"$OBJ/include" -isystem "$H5/include" \
  "$HERE/append.cpp" -o "$OUT/append" \
  -Wl,-rpath,"$LIBS" -Wl,-rpath,"$H5/lib" \
  "$LIBS/libobjstore_vfd.so" "$LIBS/libobjstore_engine.a" "$LIBS/libobjstore_store.a" \
  "$H5/lib/libhdf5.so" -lcrypto
