#!/bin/sh
# Run with sh after building bench_map (Linux, GNU linker, Ninja single config).
set -eu
src=$(realpath "$(dirname "$0")/..")
cd "$1"
h5=$(sed -n 's/^CMAKE_PREFIX_PATH:[^=]*=//p' CMakeCache.txt)
test -f "$h5/include/hdf5.h"
# The regular shared VFD has already bound its store references. Link its
# objects here instead so --wrap covers both the VFD and the smoke fixture.
"${CXX:-c++}" -std=c++23 -O2 -g -DNDEBUG -fno-omit-frame-pointer -Wall -Wextra \
    -DH5_BUILT_AS_DYNAMIC_LIB -D_FILE_OFFSET_BITS=64 -DOBJSTORE_NATIVE_PROFILE \
    -I"$src/include" -isystem "$h5/include" "$src/bench/map.cpp" \
    CMakeFiles/bench_map.dir/tests/native/smoke_fixture.cpp.o \
    CMakeFiles/objstore_vfd.dir/src/native/*.cpp.o libobjstore_engine.a libobjstore_store.a \
    -Wl,--wrap=fsync -Wl,-rpath,"$h5/lib" "$h5/lib/libhdf5.so" -lcrypto -pthread -o bench_map_native
