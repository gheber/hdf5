#!/usr/bin/env bash
set -euo pipefail
unset CDPATH
if [[ $# != 2 && $# != 3 ]]; then
    echo 'usage: bash remote.sh EXTERNAL_BUILD_DIR CRT_INSTALL_PREFIX [HDF5_PREFIX]' >&2
    exit 2
fi
src=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd -P)
build=$(cd -- "$1" && pwd -P)/remote
crt=$(cd -- "$2" && pwd -P)
hdf5=
targets=(scoped-remote scoped)
if [[ $# == 3 ]]; then
    hdf5=$(cd -- "$3" && pwd -P)
    targets+=(scoped_vfd)
fi
mkdir -p "$build/src"
# Keep the experimental targets outside the production CMake project.
cat > "$build/src/CMakeLists.txt" <<'EOF'
cmake_minimum_required(VERSION 3.22)
project(scoped_remote LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 23)
add_subdirectory("${SCOPED}/../.." objstore EXCLUDE_FROM_ALL)
add_library(scoped_reader STATIC "${SCOPED}/codec.cpp" "${SCOPED}/reader.cpp")
target_link_libraries(scoped_reader PUBLIC objstore_store)
add_executable(scoped-remote "${SCOPED}/remote.cpp")
target_link_libraries(scoped-remote PRIVATE scoped_reader)
add_executable(scoped "${SCOPED}/main.cpp" "${SCOPED}/writer.cpp" "${SCOPED}/io.cpp")
target_link_libraries(scoped PRIVATE scoped_reader)
if(SCOPED_HDF5)
    set_target_properties(scoped_reader PROPERTIES POSITION_INDEPENDENT_CODE ON)
    add_library(scoped_vfd MODULE "${SCOPED}/h5_vfd.cpp")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND OBJSTORE_WITH_S3)
        # Keep CRT code mapped if HDF5 calls dlclose() before the AWS cleanup thread returns.
        target_link_options(scoped_vfd PRIVATE "LINKER:-z,nodelete")
    endif()
    target_include_directories(scoped_vfd PRIVATE "${SCOPED_HDF5}/include" "${SCOPED}/../../src")
    target_link_libraries(scoped_vfd PRIVATE scoped_reader "${SCOPED_HDF5}/lib/libhdf5.so")
    set_target_properties(scoped_vfd PROPERTIES OUTPUT_NAME scoped
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/../plugin")
    add_custom_command(TARGET scoped_vfd POST_BUILD COMMAND ${CMAKE_COMMAND} -E create_symlink
        libscoped.so "$<TARGET_FILE_DIR:scoped_vfd>/libh5fd_scoped.so")
endif()
EOF
cmake -S "$build/src" -B "$build" -DCMAKE_BUILD_TYPE=Release -DSCOPED="$src" \
    -DCMAKE_PREFIX_PATH="$crt" -DOBJSTORE_WITH_S3=ON -DSCOPED_HDF5="$hdf5"
cmake --build "$build" --parallel 4 --target "${targets[@]}"
TMPDIR="$build" python3 -B "$src/remote_test.py" "$build/scoped" "$build/scoped-remote"
