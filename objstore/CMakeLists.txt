cmake_minimum_required(VERSION 3.20)
project(objstore_probe LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS OFF)

enable_testing()

# ---------------------------------------------------------------------------
# M1: HDF5-independent local object store and experimental format library
# ---------------------------------------------------------------------------
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)

option(OBJSTORE_ENABLE_TEST_HOOKS
  "Enable test hooks and additional store and transactional VFD tests" OFF)

# Grown step by step in section 8 (Step 1 starts with src/store/error.cpp only).
set(OBJSTORE_STORE_SOURCES
  src/store/error.cpp
  src/store/hash.cpp
  src/store/object_store.cpp
  src/store/format.cpp
  src/store/local_store.cpp
  src/store/store_io.cpp
  src/store/publication_journal.cpp
  src/store/publication_recovery.cpp
)

add_library(objstore_store STATIC ${OBJSTORE_STORE_SOURCES})
target_include_directories(objstore_store PUBLIC include PRIVATE src)
target_link_libraries(objstore_store PRIVATE OpenSSL::Crypto)
target_compile_options(objstore_store PRIVATE -Wall -Wextra)

option(OBJSTORE_WITH_S3 "Build the read-only S3 object store" OFF)
option(OBJSTORE_LIVE_S3_BENCH "Build the manual M7.9d S3 read benchmark (requires runtime opt-in)" OFF)
option(OBJSTORE_LIVE_S3_WRITE "Build the manual M7.8 S3 write qualifier (also requires runtime opt-in)" OFF)
option(OBJSTORE_LIVE_S3_SLOTS "Build the manual M7.8d slot qualifier (also requires runtime opt-in)" OFF)
if(OBJSTORE_LIVE_S3_SLOTS)
  if(NOT OBJSTORE_LIVE_S3_WRITE)
    message(FATAL_ERROR "OBJSTORE_LIVE_S3_SLOTS requires the OBJSTORE_LIVE_S3_WRITE test transport")
  endif()
  find_package(ZLIB 1.2.9 REQUIRED) # Bounded uncompress2 for the objperf loopback node bundle.
  target_sources(objstore_store PRIVATE src/store/s3_slot_store.cpp src/store/node_bundle.cpp)
  target_link_libraries(objstore_store PRIVATE ZLIB::ZLIB)
  target_compile_definitions(objstore_store PRIVATE OBJSTORE_LIVE_S3_SLOTS=1)
endif()
if(OBJSTORE_LIVE_S3_WRITE)
  if(NOT OBJSTORE_WITH_S3 OR NOT OBJSTORE_ENABLE_TEST_HOOKS)
    message(FATAL_ERROR "OBJSTORE_LIVE_S3_WRITE requires OBJSTORE_WITH_S3 and OBJSTORE_ENABLE_TEST_HOOKS")
  endif()
  target_compile_definitions(objstore_store PRIVATE OBJSTORE_LIVE_S3_WRITE=1)
endif()
if(OBJSTORE_WITH_S3)
  find_package(aws-c-s3 CONFIG REQUIRED)
  target_sources(objstore_store PRIVATE src/store/s3_store.cpp src/store/s3_transport.cpp)
  target_link_libraries(objstore_store PRIVATE AWS::aws-c-s3 Threads::Threads)
  target_compile_definitions(objstore_store PUBLIC OBJSTORE_WITH_S3=1)
endif()

if(OBJSTORE_ENABLE_TEST_HOOKS)
  target_sources(objstore_store PRIVATE src/store/test_hooks.cpp)
  target_compile_definitions(objstore_store PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
endif()

# Grown step by step in section 8 (Step 1 starts with an empty list).
set(OBJSTORE_STORE_TESTS
  store_hash
  store_codec_pack
  store_codec_node
  store_codec_commit
  store_codec_ref
  store_local_immutable
  store_local_refs
  store_ref_cas
  store_token_crash
  store_base
  store_integrity
  store_reopen
)
set(OBJSTORE_HOOK_TESTS)
if(OBJSTORE_ENABLE_TEST_HOOKS)
  set(OBJSTORE_HOOK_TESTS store_ref_race store_lineage_hooks)
  list(APPEND OBJSTORE_STORE_TESTS ${OBJSTORE_HOOK_TESTS})
endif()

foreach(st IN LISTS OBJSTORE_STORE_TESTS)
  add_executable(test_${st} tests/store/test_${st}.cpp)
  target_link_libraries(test_${st} PRIVATE objstore_store)
  target_include_directories(test_${st} PRIVATE tests/store)
  target_compile_definitions(test_${st} PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(test_${st} PRIVATE -Wall -Wextra)
  add_test(NAME ${st} COMMAND test_${st})
endforeach()
add_executable(test_head_trace_redaction tests/store/test_head_trace_redaction.cpp)
target_include_directories(test_head_trace_redaction PRIVATE src/store)
target_compile_options(test_head_trace_redaction PRIVATE -Wall -Wextra)
add_test(NAME head_trace_redaction COMMAND test_head_trace_redaction)
foreach(st IN LISTS OBJSTORE_HOOK_TESTS)
  target_compile_definitions(test_${st} PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
endforeach()

# Use an isolated OpenSSL context to exercise provider failures in the hash test.
target_link_libraries(test_store_hash PRIVATE OpenSSL::Crypto)

# Environment selection survives exec in the native restart and gate tests.
function(add_map_tests name target)
  foreach(policy fixed hybrid)
    add_test(NAME ${name}_${policy} COMMAND ${target} ${ARGN})
    set_tests_properties(${name}_${policy} PROPERTIES ENVIRONMENT "OBJSTORE_TEST_MAP=${policy}")
  endforeach()
endfunction()

# M2: Keep the model independent of the engine implementation.
add_library(objstore_engine STATIC
  src/engine/address.cpp
  src/engine/error.cpp
  src/engine/radix.cpp
  src/engine/session.cpp
  src/engine/publication.cpp
)
target_link_libraries(objstore_engine PUBLIC objstore_store)
target_compile_options(objstore_engine PRIVATE -Wall -Wextra)
if(OBJSTORE_LIVE_S3_SLOTS)
  target_compile_definitions(objstore_engine PRIVATE OBJSTORE_LIVE_S3_SLOTS=1)
endif()

foreach(t engine_address engine_radix engine_index_stats engine_session engine_extents engine_map_comparison
          engine_model_t1 engine_replay
          engine_differential engine_restart engine_isolation engine_publication engine_damage
          engine_boundaries engine_preparation engine_qualification engine_short_pack engine_spec_tuner
          engine_compact_leaf engine_dense_root)
  add_executable(test_${t} tests/engine/test_${t}.cpp)
  target_include_directories(test_${t} PRIVATE tests/store)
  target_compile_definitions(test_${t} PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(test_${t} PRIVATE -Wall -Wextra)
  if(t MATCHES "^engine_(replay|differential)$")
    add_map_tests(${t} test_${t})
  else()
    add_test(NAME ${t} COMMAND test_${t})
  endif()
endforeach()
target_link_libraries(test_engine_address PRIVATE objstore_engine)
target_include_directories(test_engine_radix PRIVATE src/engine)
target_link_libraries(test_engine_radix PRIVATE objstore_engine)
target_link_libraries(test_engine_index_stats PRIVATE objstore_engine)
target_include_directories(test_engine_index_stats PRIVATE src/engine)
target_link_libraries(test_engine_session PRIVATE objstore_engine)
target_link_libraries(test_engine_extents PRIVATE objstore_engine)
target_link_libraries(test_engine_short_pack PRIVATE objstore_engine)
target_link_libraries(test_engine_compact_leaf PRIVATE objstore_engine)
target_link_libraries(test_engine_dense_root PRIVATE objstore_engine)
target_include_directories(test_engine_spec_tuner PRIVATE src/engine)
target_link_libraries(test_engine_spec_tuner PRIVATE objstore_engine)
target_link_libraries(test_engine_map_comparison PRIVATE objstore_engine)
target_link_libraries(test_engine_differential PRIVATE objstore_engine)
target_link_libraries(test_engine_restart PRIVATE objstore_engine)
target_link_libraries(test_engine_isolation PRIVATE objstore_engine)
target_link_libraries(test_engine_publication PRIVATE objstore_engine)
target_link_libraries(test_engine_damage PRIVATE objstore_engine)
target_link_libraries(test_engine_boundaries PRIVATE objstore_engine)
target_link_libraries(test_engine_model_t1 PRIVATE objstore_store)
target_link_libraries(test_engine_replay PRIVATE objstore_engine)
target_link_libraries(test_engine_preparation PRIVATE objstore_engine)

if(OBJSTORE_ENABLE_TEST_HOOKS)
  target_compile_definitions(objstore_engine PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
  target_compile_definitions(test_engine_publication PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
  target_include_directories(test_engine_publication PRIVATE src/store)
endif()

target_link_libraries(objstore_engine PUBLIC Threads::Threads)

if(OBJSTORE_WITH_S3)
  add_executable(bench_s3_pack_reads bench/s3_pack_reads.cpp)
  target_link_libraries(bench_s3_pack_reads PRIVATE objstore_engine Threads::Threads)
  target_include_directories(bench_s3_pack_reads PRIVATE tests/store)
  target_compile_definitions(bench_s3_pack_reads PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(bench_s3_pack_reads PRIVATE -Wall -Wextra)
  add_test(NAME bench_s3_pack_reads COMMAND bench_s3_pack_reads)
  set_tests_properties(bench_s3_pack_reads PROPERTIES TIMEOUT 30)

  add_executable(test_store_s3 tests/store/test_store_s3.cpp)
  target_link_libraries(test_store_s3 PRIVATE objstore_engine Threads::Threads)
  target_include_directories(test_store_s3 PRIVATE tests/store tests/engine)
  target_compile_definitions(test_store_s3 PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(test_store_s3 PRIVATE -Wall -Wextra)
  foreach(case commit version ranges status readonly crc_merged crc_unmerged crc_integrity)
    add_test(NAME store_s3_${case} COMMAND test_store_s3 ${case})
    set_tests_properties(store_s3_${case} PROPERTIES TIMEOUT 30)
  endforeach()

  # M7.8a: opt-in read-only smoke check against a live S3 object. Off by default, so the offline
  # test set is unchanged. The test skips (exit 77) unless OBJSTORE_LIVE_S3_KEY is set.
  option(OBJSTORE_LIVE_S3_SMOKE "Build the live S3 read-only smoke test (needs credentials at run time)" OFF)
  if(OBJSTORE_LIVE_S3_SMOKE)
    add_executable(test_store_s3_live_smoke tests/store/test_store_s3_live_smoke.cpp)
    target_link_libraries(test_store_s3_live_smoke PRIVATE objstore_engine Threads::Threads)
    target_compile_options(test_store_s3_live_smoke PRIVATE -Wall -Wextra)
    add_test(NAME store_s3_live_smoke COMMAND test_store_s3_live_smoke)
    set_tests_properties(store_s3_live_smoke PROPERTIES TIMEOUT 60 SKIP_RETURN_CODE 77)
  endif()

  # M7.2: exact-commit exports through the loopback server; local sources only, no AWS.
  add_executable(test_store_s3_exact tests/store/test_store_s3_exact.cpp)
  target_link_libraries(test_store_s3_exact PRIVATE objstore_onion objstore_onion_fixtures Threads::Threads)
  target_include_directories(test_store_s3_exact PRIVATE tests/store tests/engine)
  target_compile_definitions(test_store_s3_exact PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(test_store_s3_exact PRIVATE -Wall -Wextra)
  foreach(case dense t1 onion_fixed onion_hybrid)
    add_test(NAME store_s3_exact_${case} COMMAND test_store_s3_exact ${case})
    set_tests_properties(store_s3_exact_${case} PROPERTIES TIMEOUT 30)
  endforeach()

  # M7.3: import Onion from a read-only S3 source into a local destination via routed_store_t.
  add_executable(test_store_s3_routed tests/store/test_store_s3_routed.cpp)
  target_link_libraries(test_store_s3_routed PRIVATE objstore_onion objstore_onion_fixtures Threads::Threads)
  target_include_directories(test_store_s3_routed PRIVATE tests/store tests/engine)
  target_compile_definitions(test_store_s3_routed PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
  target_compile_options(test_store_s3_routed PRIVATE -Wall -Wextra)
  foreach(case fixed hybrid)
    add_test(NAME store_s3_routed_${case} COMMAND test_store_s3_routed ${case})
    set_tests_properties(store_s3_routed_${case} PROPERTIES TIMEOUT 60)
  endforeach()

  # M7.6: test-only writable ref qualification against a loopback emulator. The conditional ref
  # exchange in the transport exists only under OBJSTORE_ENABLE_TEST_HOOKS.
  if(OBJSTORE_ENABLE_TEST_HOOKS)
    # The M7.8d transport supplies connect_slots; the benchmark itself is loopback only.
    if(OBJSTORE_LIVE_S3_SLOTS)
      add_executable(bench_s3_discovery bench/s3_discovery.cpp)
      target_link_libraries(bench_s3_discovery PRIVATE objstore_store Threads::Threads)
      target_include_directories(bench_s3_discovery PRIVATE tests/store src/store)
      target_compile_definitions(bench_s3_discovery PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
      target_compile_options(bench_s3_discovery PRIVATE -Wall -Wextra)
      add_test(NAME bench_s3_discovery COMMAND bench_s3_discovery)
      set_tests_properties(bench_s3_discovery PROPERTIES TIMEOUT 60)
    endif()

    add_executable(test_store_s3_immutable tests/store/test_store_s3_immutable.cpp)
    target_link_libraries(test_store_s3_immutable PRIVATE objstore_engine Threads::Threads)
    target_include_directories(test_store_s3_immutable PRIVATE tests/store tests/engine src/store)
    target_compile_definitions(test_store_s3_immutable PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_options(test_store_s3_immutable PRIVATE -Wall -Wextra)
    add_test(NAME store_s3_immutable COMMAND test_store_s3_immutable)
    set_tests_properties(store_s3_immutable PROPERTIES TIMEOUT 30)

    # Needs s3_slot_store, which is compiled only under OBJSTORE_LIVE_S3_SLOTS.
    if(OBJSTORE_LIVE_S3_SLOTS)
      add_executable(test_store_s3_sibling_heads tests/store/test_store_s3_sibling_heads.cpp)
      target_link_libraries(test_store_s3_sibling_heads PRIVATE objstore_engine Threads::Threads)
      target_include_directories(test_store_s3_sibling_heads PRIVATE tests/store src/store)
      target_compile_definitions(test_store_s3_sibling_heads PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
      target_compile_options(test_store_s3_sibling_heads PRIVATE -Wall -Wextra)
      foreach(case serial rendezvous fail_first fail_second
                   odd_serial odd_rendezvous odd_fail_first odd_fail_second)
        add_test(NAME store_s3_sibling_heads_${case} COMMAND test_store_s3_sibling_heads ${case})
        set_tests_properties(store_s3_sibling_heads_${case} PROPERTIES TIMEOUT 60)
      endforeach()
    endif()

    add_executable(test_store_s3_writable tests/store/test_store_s3_writable.cpp)
    target_link_libraries(test_store_s3_writable PRIVATE objstore_engine Threads::Threads)
    target_include_directories(test_store_s3_writable PRIVATE tests/store tests/publication src/store)
    target_compile_definitions(test_store_s3_writable PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_options(test_store_s3_writable PRIVATE -Wall -Wextra)
    foreach(case create compete aba protocol_counter protocol_content protocol_recycle
                 lost_reply journal_restart retry_race negative read_only)
      add_test(NAME store_s3_writable_${case} COMMAND test_store_s3_writable ${case})
      set_tests_properties(store_s3_writable_${case} PROPERTIES TIMEOUT 60)
    endforeach()
  endif()
endif()

target_link_libraries(test_engine_qualification PRIVATE objstore_engine Threads::Threads)
set_tests_properties(engine_qualification PROPERTIES TIMEOUT 30)

# M5 checkpoint 1: test-only emulator and ancestry oracle, independent of HDF5.
add_executable(test_publication tests/publication/test_publication.cpp)
target_link_libraries(test_publication PRIVATE objstore_store Threads::Threads)
target_include_directories(test_publication PRIVATE tests/store)
target_compile_definitions(test_publication PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(test_publication PRIVATE -Wall -Wextra)
foreach(case hold_release hidden_win sibling_win retry_exact retry_refusal retry_race)
  add_test(NAME publication_${case} COMMAND test_publication ${case})
endforeach()

# M5 checkpoint 2: journal and frozen request tests, independent of HDF5.
add_executable(test_publication_journal tests/publication/test_journal.cpp)
target_link_libraries(test_publication_journal PRIVATE objstore_store)
target_include_directories(test_publication_journal PRIVATE tests/store src/store)
target_compile_definitions(test_publication_journal PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
target_compile_options(test_publication_journal PRIVATE -Wall -Wextra)
foreach(case restart corruption receipts)
  add_test(NAME publication_journal_${case} COMMAND test_publication_journal ${case})
endforeach()
if(OBJSTORE_ENABLE_TEST_HOOKS)
  target_compile_definitions(test_publication_journal PRIVATE OBJSTORE_ENABLE_TEST_HOOKS=1)
  foreach(case failures crash)
    add_test(NAME publication_journal_${case} COMMAND test_publication_journal ${case})
  endforeach()
endif()

# M4: keep the range parser independently linkable without the byte engine.
add_library(objstore_onion_parser STATIC src/onion/parser.cpp)
target_include_directories(objstore_onion_parser PUBLIC src/onion include)
target_compile_options(objstore_onion_parser PRIVATE -Wall -Wextra)

add_library(objstore_onion STATIC src/onion/import.cpp)
target_include_directories(objstore_onion PRIVATE src/engine)
target_link_libraries(objstore_onion PUBLIC objstore_engine objstore_onion_parser)
target_compile_options(objstore_onion PRIVATE -Wall -Wextra)

# The wire writer and flat byte oracles have no parser, engine or HDF5 dependency.
add_library(objstore_onion_fixtures STATIC tests/onion/onion_fixtures.cpp)
target_include_directories(objstore_onion_fixtures PUBLIC tests/onion)
target_compile_definitions(objstore_onion_fixtures PRIVATE
  ONION_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles")
target_compile_options(objstore_onion_fixtures PRIVATE -Wall -Wextra)

foreach(t onion_parser onion_import onion_corpus)
  add_executable(test_${t} tests/onion/test_${t}.cpp)
  target_include_directories(test_${t} PRIVATE tests/store)
  target_compile_definitions(test_${t} PRIVATE
    OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    ONION_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles")
  target_compile_options(test_${t} PRIVATE -Wall -Wextra)
  add_test(NAME ${t} COMMAND test_${t})
endforeach()
target_link_libraries(test_onion_parser PRIVATE objstore_onion_parser objstore_store)
target_include_directories(test_onion_import PRIVATE tests/engine src/engine)
target_link_libraries(test_onion_import PRIVATE objstore_onion)
target_include_directories(test_onion_corpus PRIVATE tests/engine)
target_compile_definitions(test_onion_corpus PRIVATE
  ONION_MANIFEST="${CMAKE_CURRENT_SOURCE_DIR}/tests/onion/corpus.sha256")
target_link_libraries(test_onion_corpus PRIVATE objstore_onion objstore_onion_fixtures)

# ---------------------------------------------------------------------------
# Optional HDF5 integration (AUTO | ON | OFF)
# ---------------------------------------------------------------------------
set(OBJSTORE_WITH_HDF5 "AUTO" CACHE STRING "Build the M0 probe, M3 transactional VFD and M4 stock comparison: AUTO, ON, or OFF")
set_property(CACHE OBJSTORE_WITH_HDF5 PROPERTY STRINGS AUTO ON OFF)

if(NOT OBJSTORE_WITH_HDF5 MATCHES "^(AUTO|ON|OFF)$")
  message(FATAL_ERROR "OBJSTORE_WITH_HDF5 must be AUTO, ON, or OFF (got '${OBJSTORE_WITH_HDF5}')")
endif()

set(OBJSTORE_BUILD_PROBE OFF)
if(NOT OBJSTORE_WITH_HDF5 STREQUAL "OFF")
  # Hint with -DCMAKE_PREFIX_PATH=<hdf5 install> or -DHDF5_ROOT=<hdf5 install>.
  if(HDF5_ROOT)
    list(APPEND CMAKE_PREFIX_PATH "${HDF5_ROOT}")
  endif()
  if(OBJSTORE_WITH_HDF5 STREQUAL "ON")
    find_package(HDF5 CONFIG REQUIRED COMPONENTS C shared)
    set(OBJSTORE_BUILD_PROBE ON)
  else() # AUTO
    find_package(HDF5 CONFIG QUIET COMPONENTS C shared)
    if(HDF5_FOUND)
      set(OBJSTORE_BUILD_PROBE ON)
    else()
      message(STATUS "HDF5 not found (OBJSTORE_WITH_HDF5=AUTO); skipping the M0 probe, M3 transactional VFD and M4 stock comparison")
    endif()
  endif()
endif()

if(OBJSTORE_LIVE_S3_BENCH AND NOT (OBJSTORE_BUILD_PROBE AND OBJSTORE_WITH_S3 AND OBJSTORE_ENABLE_TEST_HOOKS))
  message(FATAL_ERROR "OBJSTORE_LIVE_S3_BENCH requires shared HDF5, OBJSTORE_WITH_S3 and OBJSTORE_ENABLE_TEST_HOOKS")
endif()

if(OBJSTORE_LIVE_S3_WRITE AND (NOT OBJSTORE_BUILD_PROBE OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux"))
  message(FATAL_ERROR "OBJSTORE_LIVE_S3_WRITE requires shared HDF5 and Linux (/proc/self/exe)")
endif()

if(OBJSTORE_BUILD_PROBE)
  if(TARGET hdf5::hdf5-shared)
    set(OBJSTORE_HDF5_TARGET hdf5::hdf5-shared)
  elseif(TARGET hdf5-shared)
    set(OBJSTORE_HDF5_TARGET hdf5-shared)
  else()
    message(FATAL_ERROR "no shared HDF5 C target found")
  endif()

  add_executable(h5objstore tools/h5objstore.cpp)
  target_link_libraries(h5objstore PRIVATE objstore_engine ${OBJSTORE_HDF5_TARGET})
  target_compile_options(h5objstore PRIVATE -Wall -Wextra)
  if(OBJSTORE_WITH_S3)
    target_sources(h5objstore PRIVATE tools/upload.cpp)
    # Resolve store crypto against the selected OpenSSL before the CRT's static archive.
    target_link_libraries(h5objstore PRIVATE objstore_store OpenSSL::Crypto AWS::aws-c-s3)
  endif()
  install(TARGETS h5objstore)

  find_package(Python3 3.7 QUIET COMPONENTS Interpreter)
  if(Python3_Interpreter_FOUND)
    add_test(NAME list_commits
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_list_commits.py
                     $<TARGET_FILE:h5objstore> ${CMAKE_CURRENT_SOURCE_DIR}/tools/list_commits.py
                     ${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles)
    set_tests_properties(list_commits PROPERTIES TIMEOUT 60)
    set(cli_modes local)
    if(OBJSTORE_WITH_S3)
      list(APPEND cli_modes loopback)
    endif()
    foreach(mode IN LISTS cli_modes)
      add_test(NAME h5objstore_${mode}
               COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_h5objstore.py
                       $<TARGET_FILE:h5objstore> ${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles ${mode})
      set_tests_properties(h5objstore_${mode} PROPERTIES TIMEOUT 60)
    endforeach()
  endif()

  # M4: only this comparison needs stock HDF5, not the importer or wire corpus.
  add_executable(test_onion_stock tests/onion/test_onion_stock.cpp)
  target_include_directories(test_onion_stock PRIVATE tests/store)
  target_compile_definitions(test_onion_stock PRIVATE
    OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}"
    ONION_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles")
  target_link_libraries(test_onion_stock PRIVATE objstore_onion objstore_onion_fixtures ${OBJSTORE_HDF5_TARGET})
  target_compile_options(test_onion_stock PRIVATE -Wall -Wextra)
  add_test(NAME onion_stock COMMAND test_onion_stock)

  # M3: keep the storage engine private to the installed C adapter.
  include(GNUInstallDirs)
  set_target_properties(objstore_store objstore_engine PROPERTIES POSITION_INDEPENDENT_CODE ON)
  if(HDF5_VERSION VERSION_EQUAL "2.4.0")
    add_library(objstore_vfd_plugin MODULE src/readonly_vfd.cpp)
    target_link_libraries(objstore_vfd_plugin PRIVATE objstore_engine ${OBJSTORE_HDF5_TARGET})
    target_compile_options(objstore_vfd_plugin PRIVATE -Wall -Wextra)
    set_target_properties(objstore_vfd_plugin PROPERTIES
      OUTPUT_NAME h5fd_objstore
      LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/plugins"
      CXX_VISIBILITY_PRESET hidden
      VISIBILITY_INLINES_HIDDEN YES)
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
      target_link_options(objstore_vfd_plugin PRIVATE "LINKER:--exclude-libs,ALL")
      if(OBJSTORE_WITH_S3)
        # The AWS cleanup thread can still be returning from its shutdown callback
        # when HDF5 calls dlclose(). Keep the statically linked CRT code mapped.
        target_link_options(objstore_vfd_plugin PRIVATE "LINKER:-z,nodelete")
      endif()
    endif()

    if(Python3_Interpreter_FOUND)
      add_executable(test_readonly_vfd tests/tools/test_readonly_vfd.c)
      target_link_libraries(test_readonly_vfd PRIVATE ${OBJSTORE_HDF5_TARGET})
      add_dependencies(test_readonly_vfd objstore_vfd_plugin h5objstore)
      set(readonly_vfd_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_readonly_vfd.py)
      set(readonly_vfd_args $<TARGET_FILE:h5objstore> $<TARGET_FILE_DIR:objstore_vfd_plugin>
                           ${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles/twithub.h5)
      add_test(NAME readonly_vfd_api COMMAND ${Python3_EXECUTABLE} -EB ${readonly_vfd_test}
               ${readonly_vfd_args} api $<TARGET_FILE:test_readonly_vfd>)
      set_tests_properties(readonly_vfd_api PROPERTIES TIMEOUT 60)

      if(OBJSTORE_WITH_S3 AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        include(tests/tools/endpoint.cmake)
      endif()

      # Do not pick up unrelated stock tools from PATH.
      set(readonly_tools_match TRUE)
      foreach(tool h5dump h5stat)
        set(readonly_${tool} "${HDF5_TOOLS_DIR}/${tool}${CMAKE_EXECUTABLE_SUFFIX}")
        if(NOT CMAKE_CROSSCOMPILING AND HDF5_TOOLS_DIR AND EXISTS "${readonly_${tool}}")
          execute_process(COMMAND "${readonly_${tool}}" -V RESULT_VARIABLE result
                          OUTPUT_VARIABLE version OUTPUT_STRIP_TRAILING_WHITESPACE
                          ERROR_QUIET TIMEOUT 5)
          if(NOT result STREQUAL "0" OR NOT version STREQUAL "${tool}: Version ${HDF5_VERSION}")
            set(readonly_tools_match FALSE)
          endif()
        else()
          set(readonly_tools_match FALSE)
        endif()
      endforeach()
      if(readonly_tools_match)
        set(readonly_modes local)
        if(OBJSTORE_WITH_S3)
          list(APPEND readonly_modes loopback)
        endif()
        foreach(mode IN LISTS readonly_modes)
          add_test(NAME readonly_vfd_${mode} COMMAND ${Python3_EXECUTABLE} -EB ${readonly_vfd_test}
                   ${readonly_vfd_args} ${mode} "${readonly_h5dump}" "${readonly_h5stat}")
          set_tests_properties(readonly_vfd_${mode} PROPERTIES TIMEOUT 60)
        endforeach()
      else()
        message(STATUS "Matching HDF5 tools unavailable; skipping stock objstore VFD tool tests")
      endif()
    endif()
  endif()

  add_library(objstore_vfd SHARED src/native/vfd.cpp src/native/transaction.cpp)
  target_include_directories(objstore_vfd PUBLIC include)
  target_link_libraries(objstore_vfd PUBLIC ${OBJSTORE_HDF5_TARGET} PRIVATE objstore_engine)
  if(OBJSTORE_WITH_S3)
    # Native real H5Dread through os_store_open_s3; objstore_store (PUBLIC OBJSTORE_WITH_S3) is
    # linked into the adapter via objstore_engine, so the adapter is built with the S3 code.
    target_link_libraries(test_store_s3_routed PRIVATE objstore_vfd)
    target_compile_definitions(test_store_s3_routed PRIVATE OBJSTORE_NATIVE_S3_READ=1)

    # Only the separate loopback control goes into CTest. The live executable has no default bucket.
    if(OBJSTORE_LIVE_S3_WRITE)
      foreach(target qualify_s3_write test_native_s3_qualification)
        add_executable(${target} tests/native/s3_qualification.cpp)
        target_link_libraries(${target} PRIVATE objstore_vfd objstore_engine Threads::Threads)
        target_include_directories(${target} PRIVATE tests/store src/store)
        target_compile_definitions(${target} PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
      endforeach()
      target_compile_definitions(qualify_s3_write PRIVATE OBJSTORE_LIVE_S3_WRITE=1)
      add_test(NAME native_s3_qualification COMMAND test_native_s3_qualification)
      set_tests_properties(native_s3_qualification PROPERTIES TIMEOUT 60)
    endif()
    if(OBJSTORE_LIVE_S3_SLOTS)
      target_compile_definitions(objstore_vfd PRIVATE OBJSTORE_LIVE_S3_SLOTS=1)
      target_include_directories(objstore_vfd PRIVATE src/store)
      foreach(target qualify_s3_slots test_native_s3_slots)
        add_executable(${target} tests/native/s3_slots.cpp)
        target_link_libraries(${target} PRIVATE objstore_vfd objstore_engine Threads::Threads)
        target_include_directories(${target} PRIVATE tests/store src/store)
        target_compile_definitions(${target} PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
      endforeach()
      target_compile_definitions(qualify_s3_slots PRIVATE OBJSTORE_LIVE_S3_SLOTS=1)
      if(Python3_Interpreter_FOUND)
        add_test(NAME native_s3_slots_contract
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_s3_contract.py)
        set_tests_properties(native_s3_slots_contract PROPERTIES TIMEOUT 60)
      endif()
      foreach(case guards protocol publication protected budget discovery native restart_missing restart_delayed restart_lost
                   restart_compete restart_evidence race race_lost_reply readback bounded)
        add_test(NAME native_s3_slots_${case} COMMAND test_native_s3_slots ${case})
        set_tests_properties(native_s3_slots_${case} PROPERTIES TIMEOUT 60)
      endforeach()
    endif()

    # M7.8a: opt-in live read of the routed native fixture. Off by default, so the offline test set
    # is unchanged. The test skips (exit 77) unless OBJSTORE_LIVE_S3_KEY is set.
    # Linux only: the fresh-process reader re-executes /proc/self/exe. The script needs the AWS CLI.
    option(OBJSTORE_LIVE_S3_READ "Build the live S3 routed native read test (needs credentials at run time)" OFF)
    if(OBJSTORE_LIVE_S3_READ AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
      message(FATAL_ERROR "OBJSTORE_LIVE_S3_READ requires Linux (/proc/self/exe)")
    endif()
    if(OBJSTORE_LIVE_S3_READ)
      add_executable(test_store_s3_live_read tests/store/test_store_s3_live_read.cpp)
      target_link_libraries(test_store_s3_live_read PRIVATE objstore_onion objstore_onion_fixtures objstore_vfd
                                                            Threads::Threads)
      target_include_directories(test_store_s3_live_read PRIVATE tests/store)
      target_compile_definitions(test_store_s3_live_read PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
      target_compile_options(test_store_s3_live_read PRIVATE -Wall -Wextra)
      add_test(NAME store_s3_live_read COMMAND test_store_s3_live_read all)
      set_tests_properties(store_s3_live_read PROPERTIES TIMEOUT 120 SKIP_RETURN_CODE 77)
    endif()
  endif()
  target_compile_options(objstore_vfd PRIVATE -Wall -Wextra)
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Do not export the statically linked store and engine as adapter APIs.
    target_link_options(objstore_vfd PRIVATE "LINKER:--exclude-libs,ALL")
  endif()
  if(OBJSTORE_ENABLE_TEST_HOOKS)
    target_sources(objstore_vfd PRIVATE src/native/native_hooks.cpp)
    target_compile_definitions(objstore_vfd PUBLIC OBJSTORE_ENABLE_TEST_HOOKS=1)
    target_include_directories(objstore_vfd PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src/native>)
  endif()
  install(TARGETS objstore_vfd)
  install(FILES include/objstore_vfd.h DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})

  # objperf: paired reads and transactional writes. Needs an HDF5 whose ROS3 VFD header and library are present.
  include(CheckCXXSourceCompiles)
  set(CMAKE_REQUIRED_INCLUDES ${HDF5_INCLUDE_DIRS} ${HDF5_INCLUDE_DIR})
  set(CMAKE_REQUIRED_QUIET ON)
  check_cxx_source_compiles("
    #include <hdf5.h>
    #ifndef H5_HAVE_ROS3_VFD
    #error no ROS3
    #endif
    #include <H5FDros3.h>
    #if H5FD_CURR_ROS3_FAPL_T_VERSION != 1
    #error incompatible ROS3 fapl version
    #endif
    int main() { H5FD_ros3_fapl_t fa{}; fa.version = H5FD_CURR_ROS3_FAPL_T_VERSION; fa.authenticate = false; (void)fa.aws_region; return 0; }"
    OBJSTORE_HDF5_HAS_ROS3)
  unset(CMAKE_REQUIRED_INCLUDES)
  unset(CMAKE_REQUIRED_QUIET)
  if(OBJSTORE_HDF5_HAS_ROS3)
    add_executable(objperf tools/objperf.cpp tools/objperf_write.cpp)
    target_link_libraries(objperf PRIVATE objstore_vfd objstore_engine ${OBJSTORE_HDF5_TARGET})
    target_compile_options(objperf PRIVATE -Wall -Wextra)
    if(OBJSTORE_LIVE_S3_SLOTS)
      target_compile_definitions(objperf PRIVATE OBJSTORE_LIVE_S3_SLOTS=1)
    endif()
    if(TARGET objstore_vfd_plugin AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
      # Export just the optional telemetry binding, not the executable's static store or CRT.
      target_compile_definitions(objstore_vfd_plugin PRIVATE OBJSTORE_METRICS_HOST=1)
      target_link_options(objperf PRIVATE "LINKER:--export-dynamic-symbol=objperf_vfd_metrics_v1")
      add_dependencies(objperf objstore_vfd_plugin)
    endif()
    target_compile_definitions(objperf PRIVATE OBJPERF_BUILD_TYPE="$<CONFIG>")
    find_package(Python3 QUIET COMPONENTS Interpreter)
    if(Python3_FOUND)
      add_test(NAME objperf_cli
               COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_objperf.py
                       $<TARGET_FILE:objperf>)
      set_tests_properties(objperf_cli PROPERTIES TIMEOUT 300
                           ENVIRONMENT "OBJPERF_SCHEMA=${CMAKE_CURRENT_SOURCE_DIR}/docs/objperf.schema.json")
      if(OBJSTORE_LIVE_S3_SLOTS)
        add_test(NAME objperf_writer_s3_loopback
                 COMMAND ${Python3_EXECUTABLE} -EB ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_objperf_writer_s3.py
                         $<TARGET_FILE:objperf>)
        set_tests_properties(objperf_writer_s3_loopback PROPERTIES TIMEOUT 90
                             ENVIRONMENT "OBJPERF_SCHEMA=${CMAKE_CURRENT_SOURCE_DIR}/docs/objperf.schema.json")
        add_test(NAME objperf_nodepack_loopback
                 COMMAND ${Python3_EXECUTABLE} -EB ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_objperf_nodepack.py
                         $<TARGET_FILE:objperf>)
        set_tests_properties(objperf_nodepack_loopback PROPERTIES TIMEOUT 300)
      endif()
      if(OBJSTORE_WITH_S3 AND TARGET objstore_vfd_plugin AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
        add_test(NAME objperf_http_loopback
                 COMMAND ${Python3_EXECUTABLE} -EB ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_objperf_http.py
                         $<TARGET_FILE:objperf> $<TARGET_FILE:h5objstore> $<TARGET_FILE_DIR:objstore_vfd_plugin>
                         ${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles/bounds_latest_latest.h5)
        set_tests_properties(objperf_http_loopback PROPERTIES TIMEOUT 60)
      endif()
    endif()
  else()
    message(STATUS "HDF5 lacks a compatible ROS3 VFD; skipping objperf")
  endif()

  # Offline engine-level loopback writer control; built only with OBJSTORE_LIVE_S3_SLOTS.
  include(bench/objperf_slots.cmake)

  add_executable(workload_child bench/workload_child.cpp)
  target_link_libraries(workload_child PRIVATE objstore_vfd objstore_store)
  target_compile_options(workload_child PRIVATE -Wall -Wextra)

  add_executable(test_native_smoke tests/native/smoke.c tests/native/smoke_fixture.cpp)
  target_link_libraries(test_native_smoke PRIVATE objstore_vfd objstore_engine)
  target_compile_options(test_native_smoke PRIVATE -Wall -Wextra)
  add_map_tests(native_smoke test_native_smoke)
  if(Python3_Interpreter_FOUND)
    add_test(NAME native_index_stats COMMAND ${Python3_EXECUTABLE} -B
             ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_index_stats.py $<TARGET_FILE:test_native_smoke>)
  endif()

  # Opt-in Shaw workload suite (bench/shaw): native runner plus h5py controls. Off by default, adds no
  # dependency and no CTest entry (runs take minutes and write GiBs). Run: cmake --build <b> --target shaw_bench
  option(OBJSTORE_BUILD_SHAW_BENCH "Build the Shaw workload runner and the shaw_bench target" OFF)
  if(OBJSTORE_BUILD_SHAW_BENCH)
    if(NOT Python3_Interpreter_FOUND)
      message(FATAL_ERROR "OBJSTORE_BUILD_SHAW_BENCH requires a Python 3 interpreter (controls need h5py and numpy)")
    endif()
    add_executable(shaw_append bench/shaw/append.cpp)
    target_link_libraries(shaw_append PRIVATE objstore_vfd objstore_engine ${OBJSTORE_HDF5_TARGET})
    target_compile_options(shaw_append PRIVATE -Wall -Wextra)
    add_custom_target(shaw_bench
      COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/bench/shaw/run.py
              --native $<TARGET_FILE:shaw_append> --out-root ${CMAKE_CURRENT_BINARY_DIR}/shaw-runs
      DEPENDS shaw_append
      USES_TERMINAL
      COMMENT "Running the six Shaw workloads (native and Python controls)")
  endif()

  option(OBJSTORE_BUILD_MAP_BENCH "Build local native map benchmark (without hooks)" OFF)
  if(OBJSTORE_BUILD_MAP_BENCH)
    if(OBJSTORE_ENABLE_TEST_HOOKS)
      message(FATAL_ERROR "Use an uninstrumented build for the map benchmark")
    endif()
    add_executable(bench_map bench/map.cpp tests/native/smoke_fixture.cpp)
    target_link_libraries(bench_map PRIVATE objstore_vfd objstore_engine)
    target_compile_options(bench_map PRIVATE -Wall -Wextra)
    add_test(NAME bench_map_smoke COMMAND bench_map)
    set_tests_properties(bench_map_smoke PROPERTIES ENVIRONMENT "OBJSTORE_TRIALS=1")

    add_executable(bench_store_trace bench/store_trace.cpp)
    target_link_libraries(bench_store_trace PRIVATE objstore_onion objstore_onion_fixtures Threads::Threads)
    target_compile_definitions(bench_store_trace PRIVATE
      ONION_FIXTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles")
    target_compile_options(bench_store_trace PRIVATE -Wall -Wextra)
    add_test(NAME bench_store_trace_smoke COMMAND bench_store_trace "${CMAKE_CURRENT_BINARY_DIR}/store-smoke")
    set_tests_properties(bench_store_trace_smoke PROPERTIES ENVIRONMENT "OBJSTORE_TRIALS=1;OBJSTORE_QUICK=1")
  endif()

  if(OBJSTORE_ENABLE_TEST_HOOKS)
    if(OBJSTORE_WITH_S3)
      # M7.9d: only the loopback binary can be run by CTest, even in a live build.
      function(add_s3_characterization target)
        add_executable(${target} bench/s3_characterize.cpp)
        target_link_libraries(${target} PRIVATE objstore_vfd objstore_engine Threads::Threads)
        target_include_directories(${target} PRIVATE tests/store src/store)
        target_compile_definitions(${target} PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
        target_compile_options(${target} PRIVATE -Wall -Wextra)
      endfunction()
      add_s3_characterization(bench_s3_loopback)
      add_test(NAME bench_s3_loopback COMMAND bench_s3_loopback)
      set_tests_properties(bench_s3_loopback PROPERTIES TIMEOUT 60)
      find_package(Python3 COMPONENTS Interpreter)
      if(Python3_FOUND AND CMAKE_BUILD_TYPE STREQUAL "Release" AND OBJSTORE_WITH_HDF5 STREQUAL "ON"
         AND NOT OBJSTORE_LIVE_S3_BENCH AND NOT OBJSTORE_LIVE_S3_READ AND NOT OBJSTORE_LIVE_S3_SMOKE)
        add_test(NAME bench_s3_report
                 COMMAND ${Python3_EXECUTABLE} -B ${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/test_s3_report.py
                         ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(bench_s3_report PROPERTIES TIMEOUT 210)
      endif()
      if(OBJSTORE_LIVE_S3_BENCH)
        add_s3_characterization(bench_s3_live)
        target_compile_definitions(bench_s3_live PRIVATE OBJSTORE_LIVE_S3_BENCH=1)
      endif()

      add_executable(test_native_s3_publish tests/native/s3_publish.cpp)
      target_link_libraries(test_native_s3_publish PRIVATE objstore_vfd objstore_engine Threads::Threads)
      target_include_directories(test_native_s3_publish PRIVATE tests/store src/store)
      target_compile_definitions(test_native_s3_publish PRIVATE OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
      target_compile_options(test_native_s3_publish PRIVATE -Wall -Wextra)
      add_test(NAME native_s3_publish COMMAND test_native_s3_publish)
      set_tests_properties(native_s3_publish PROPERTIES TIMEOUT 60)
    endif()

    add_library(native_replay STATIC tests/native/replay.cpp)
    target_link_libraries(native_replay PUBLIC objstore_vfd objstore_engine)
    target_include_directories(native_replay PUBLIC tests/store)
    target_compile_definitions(native_replay PUBLIC OBJSTORE_TEST_DIR="${CMAKE_CURRENT_BINARY_DIR}")
    target_compile_options(native_replay PRIVATE -Wall -Wextra)

    # M7.9a.2: offline native read and update accounting. The check mode compares two runs.
    add_executable(bench_native_traffic bench/native_traffic.cpp)
    target_link_libraries(bench_native_traffic PRIVATE native_replay)
    target_include_directories(bench_native_traffic PRIVATE tests/native)
    target_compile_options(bench_native_traffic PRIVATE -Wall -Wextra)
    foreach(policy fixed hybrid)
      add_test(NAME bench_native_traffic_${policy} COMMAND bench_native_traffic check)
      set_tests_properties(bench_native_traffic_${policy} PROPERTIES TIMEOUT 120
                           ENVIRONMENT "OBJSTORE_TEST_MAP=${policy}")
    endforeach()

    # M7.9a.5: end-to-end regression of the consolidated offline report runner (stdlib Python).
    if(OBJSTORE_LIVE_S3_SLOTS AND NOT OBJSTORE_LIVE_S3_BENCH)
      if(Python3_FOUND)
        add_test(NAME bench_offline_report
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/bench/test_offline_report.py
                         ${CMAKE_CURRENT_SOURCE_DIR}/bench/offline_report.py ${CMAKE_CURRENT_BINARY_DIR}
                         ${CMAKE_CURRENT_BINARY_DIR}/offline-report-test)
        set_tests_properties(bench_offline_report PROPERTIES TIMEOUT 300)
      endif()
    endif()

    add_executable(test_native_mixed_types tests/native/mixed_types.cpp)
    target_link_libraries(test_native_mixed_types PRIVATE native_replay)
    target_compile_options(test_native_mixed_types PRIVATE -Wall -Wextra)
    foreach(policy fixed hybrid)
      add_test(NAME native_mixed_types_${policy} COMMAND test_native_mixed_types ${policy})
    endforeach()

    add_executable(test_native_restart tests/native/restart.cpp tests/native/aligned.cpp
                                       tests/native/traffic.cpp tests/native/synthetic.cpp)
    target_link_libraries(test_native_restart PRIVATE native_replay)
    target_compile_options(test_native_restart PRIVATE -Wall -Wextra)
    foreach(case n1_strict n1_flush n3_staged n3_exit n3_shrink_mapped n3_shrink_base
                 n3_slack_truncate n3_slack_write)
      add_map_tests(native_${case} test_native_restart ${case})
    endforeach()

    add_executable(test_native_n2 tests/native/reuse.cpp tests/native/aligned.cpp tests/native/traffic.cpp)
    target_link_libraries(test_native_n2 PRIVATE native_replay)
    target_compile_options(test_native_n2 PRIVATE -Wall -Wextra)
    foreach(direction raw_to_meta meta_to_raw)
      foreach(map single dichotomy)
        add_map_tests(native_n2_${direction}_${map} test_native_n2 ${direction} ${map})
      endforeach()
    endforeach()

    add_executable(test_native_n4 tests/native/damage.cpp tests/native/aligned.cpp)
    target_link_libraries(test_native_n4 PRIVATE native_replay)
    target_compile_options(test_native_n4 PRIVATE -Wall -Wextra)
    foreach(object commit node pack base)
      foreach(damage missing short corrupt)
        add_map_tests(native_n4_${object}_${damage} test_native_n4 ${object} ${damage})
      endforeach()
    endforeach()

    add_executable(test_native_gates tests/native/gates.cpp tests/native/lifetime.cpp
                                     tests/native/publication.cpp)
    target_link_libraries(test_native_gates PRIVATE objstore_vfd objstore_engine)
    target_compile_options(test_native_gates PRIVATE -Wall -Wextra)
    foreach(case n5_bounds n5_reader n5_short n5_short_update
                 n6_zero_commit n6_zero_branch n6_zero_update n6_fapl n6_admission
                 n6_defaults n6_alignment n6_reinit n6_armed_name n6_armed_mode
                 n6_degree n6_binding n6_group n6_reopen n6_ref n6_file_id
                 n6_swmr n6_intent_open n6_intent_close n6_veto n6_fork_veto
                 n5_n7_low n5_n7_high n7_write n7_flush n7_truncate n7_range
                 n7_write_untraced n7_flush_untraced n7_truncate_untraced
                 n7_late_error n7_late_throw
                 n7_closing_flush n7_closing_truncate n7_library n7_engine_throw
                 n7_pack n7_node n7_commit n7_receipt_size n7_receipt_digest
                 n7_live_update_ok n7_live_update_lost n7_live_update_retry
                 n7_live_fork_ok n7_live_fork_lost n7_live_fork_retry
                 n7_ref_throw n7_ref_unknown n7_fork_throw n7_fork_unknown n7_publish)
      add_map_tests(native_${case} test_native_gates ${case})
    endforeach()
  endif()

  option(OBJSTORE_PROBE_FSYNC "flush callback calls fsync" OFF)
  set(OBJSTORE_PROBE_DEFAULT_FLMAP "DICHOTOMY" CACHE STRING "default fl_map: DICHOTOMY or SINGLE")
  set_property(CACHE OBJSTORE_PROBE_DEFAULT_FLMAP PROPERTY STRINGS DICHOTOMY SINGLE)

  add_library(objstore_probe STATIC src/probe_core.cpp src/probe_vfd.cpp)
  target_include_directories(objstore_probe PUBLIC include PRIVATE src)
  target_link_libraries(objstore_probe PUBLIC ${OBJSTORE_HDF5_TARGET})
  target_compile_options(objstore_probe PRIVATE -Wall -Wextra)
  if(OBJSTORE_PROBE_FSYNC)
    target_compile_definitions(objstore_probe PRIVATE OBJSTORE_PROBE_FSYNC=1)
  endif()
  if(OBJSTORE_PROBE_DEFAULT_FLMAP STREQUAL "SINGLE")
    target_compile_definitions(objstore_probe PRIVATE OBJSTORE_PROBE_DEFAULT_FLMAP=1)
  endif()

  foreach(t lifecycle fapl_counts close_degree cmp_binding mem_types semi_close_release sticky_errors eof_eoa bounds)
    add_executable(test_${t} tests/test_${t}.cpp)
    target_link_libraries(test_${t} PRIVATE objstore_probe)
    target_include_directories(test_${t} PRIVATE tests)
    target_compile_options(test_${t} PRIVATE -Wall -Wextra)
    add_test(NAME ${t} COMMAND test_${t})
  endforeach()

  add_executable(test_reuse tests/test_reuse.cpp)
  target_link_libraries(test_reuse PRIVATE objstore_probe)
  target_include_directories(test_reuse PRIVATE tests)
  target_compile_options(test_reuse PRIVATE -Wall -Wextra)
  add_test(NAME reuse_raw_to_meta COMMAND test_reuse raw_to_meta)
  add_test(NAME reuse_meta_to_raw COMMAND test_reuse meta_to_raw)
endif()
