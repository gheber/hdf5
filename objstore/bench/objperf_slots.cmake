# Engine-level WRITER loopback control for sibling node HEADs (offline only, no HDF5 data).
# Intended use: include(bench/objperf_slots.cmake) from objstore/CMakeLists.txt after the
# OBJSTORE_LIVE_S3_SLOTS block that defines objstore_engine, or from a wrapper project that has
# add_subdirectory()ed objstore. Nothing is built unless OBJSTORE_LIVE_S3_SLOTS is ON.
if(OBJSTORE_LIVE_S3_SLOTS)
  if(NOT OBJSTORE_ENABLE_TEST_HOOKS OR NOT OBJSTORE_WITH_S3 OR NOT OBJSTORE_LIVE_S3_WRITE)
    message(FATAL_ERROR "objperf_slots needs OBJSTORE_ENABLE_TEST_HOOKS, OBJSTORE_WITH_S3 and OBJSTORE_LIVE_S3_WRITE")
  endif()
  get_filename_component(_objperf_slots_root "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)
  # objperf_jsonl.hpp includes <hdf5.h>. Inside objstore/CMakeLists.txt the target already exists.
  if(NOT OBJSTORE_HDF5_TARGET)
    find_package(HDF5 CONFIG REQUIRED COMPONENTS C shared)
    if(TARGET hdf5::hdf5-shared)
      set(OBJSTORE_HDF5_TARGET hdf5::hdf5-shared)
    else()
      set(OBJSTORE_HDF5_TARGET hdf5-shared)
    endif()
  endif()
  find_package(Threads REQUIRED)
  add_executable(objperf_slots ${_objperf_slots_root}/bench/objperf_slots.cpp)
  target_link_libraries(objperf_slots PRIVATE objstore_engine ${OBJSTORE_HDF5_TARGET} Threads::Threads)
  target_include_directories(objperf_slots PRIVATE
    ${_objperf_slots_root}/tests/store ${_objperf_slots_root}/src/store)
  target_compile_definitions(objperf_slots PRIVATE
    OBJSTORE_LIVE_S3_SLOTS=1 OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    OBJPERF_BUILD_TYPE="$<CONFIG>")
  target_compile_options(objperf_slots PRIVATE -Wall -Wextra)
  # Deliberately no add_test: a timing control is run by hand (see the header of objperf_slots.cpp).
endif()
