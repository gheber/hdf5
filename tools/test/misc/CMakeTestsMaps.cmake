# Generated fixtures remain in the build tree. No binary map fixtures are committed.
if (HDF5_ENABLE_MAP_API)
  add_executable (map_gentest ${HDF5_TOOLS_TEST_MISC_SOURCE_DIR}/map_gentest.c)
  target_include_directories (map_gentest PRIVATE "${HDF5_TOOLS_ROOT_DIR}/lib;${HDF5_SRC_INCLUDE_DIRS};${HDF5_SRC_BINARY_DIR}")
  if (HDF5_BUILD_STATIC_TOOLS)
    TARGET_C_PROPERTIES (map_gentest STATIC)
    target_link_libraries (map_gentest PRIVATE ${HDF5_TOOLS_LIB_TARGET} ${HDF5_LIB_TARGET})
  else ()
    TARGET_C_PROPERTIES (map_gentest SHARED)
    target_link_libraries (map_gentest PRIVATE ${HDF5_TOOLS_LIBSH_TARGET} ${HDF5_LIBSH_TARGET})
  endif ()
  set_target_properties (map_gentest PROPERTIES FOLDER tools)
  add_executable (map_compare_gentest ${HDF5_TOOLS_TEST_MISC_SOURCE_DIR}/map_compare_gentest.c)
  target_include_directories (map_compare_gentest PRIVATE "${HDF5_SRC_INCLUDE_DIRS};${HDF5_SRC_BINARY_DIR}")
  if (HDF5_BUILD_STATIC_TOOLS)
    TARGET_C_PROPERTIES (map_compare_gentest STATIC)
    target_link_libraries (map_compare_gentest PRIVATE ${HDF5_LIB_TARGET})
  else ()
    TARGET_C_PROPERTIES (map_compare_gentest SHARED)
    target_link_libraries (map_compare_gentest PRIVATE ${HDF5_LIBSH_TARGET})
  endif ()
  set_target_properties (map_compare_gentest PROPERTIES FOLDER tools)
  if (HDF5_TEST_SERIAL)
    set (map_compare_dir "${CMAKE_CURRENT_BINARY_DIR}/map_comparison")
    file (MAKE_DIRECTORY "${map_compare_dir}")
    add_test (NAME H5TOOLS-map-compare-generate COMMAND $<TARGET_FILE:map_compare_gentest>)
    set_tests_properties (H5TOOLS-map-compare-generate PROPERTIES
        WORKING_DIRECTORY "${map_compare_dir}" FIXTURES_SETUP map_comparison LABELS "map_comparison")
    foreach (case order mixed changed missing disjoint empty collision tails zeros nans
                  tolerances values types attributes links quiet count subset)
      add_test (NAME H5TOOLS-map-compare-${case}
          COMMAND ${CMAKE_COMMAND} -DCASE=${case} -DH5DIFF=$<TARGET_FILE:h5diff>
              -P ${HDF5_TOOLS_TEST_MISC_SOURCE_DIR}/map_compare.cmake)
      set_tests_properties (H5TOOLS-map-compare-${case} PROPERTIES
          WORKING_DIRECTORY "${map_compare_dir}" FIXTURES_REQUIRED map_comparison LABELS "map_comparison")
    endforeach ()
    foreach (case roundtrip noattr parents same existing root)
      add_test (NAME H5TOOLS-map-copy-${case}
          COMMAND ${CMAKE_COMMAND} -DCASE=${case}
              -DH5COPY=$<TARGET_FILE:h5copy> -DH5DIFF=$<TARGET_FILE:h5diff>
              -DH5DUMP=$<TARGET_FILE:h5dump>
              -P ${HDF5_TOOLS_TEST_MISC_SOURCE_DIR}/map_copy.cmake)
      set_tests_properties (H5TOOLS-map-copy-${case} PROPERTIES
          WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/map_inspection"
          FIXTURES_REQUIRED map_inspection LABELS "map_copy")
    endforeach ()
    set (map_test_dir "${CMAKE_CURRENT_BINARY_DIR}/map_inspection")
    file (MAKE_DIRECTORY "${map_test_dir}")
    add_test (NAME H5TOOLS-map-generate COMMAND $<TARGET_FILE:map_gentest>)
    set_tests_properties (H5TOOLS-map-generate PROPERTIES
        WORKING_DIRECTORY "${map_test_dir}" FIXTURES_SETUP map_inspection LABELS "map_inspection")
    foreach (case dump header select relative alias nested contents attrs noattrs empty collision tails
                  escaped zero large external ls ls_verbose ls_alias ls_external xml binary raw
                  diff diff_selected diff_follow repack repack_merge repack_merge_group repack_merge_cycle
                  repack_preserve repack_latest repack_attrs repack_global repack_target_filter
                  repack_target_layout repack_old_format repack_merge_old_format copy copy_soft copy_ext copy_group copy_expand_soft copy_expand_ext
                  copy_shallow copy_shallow_map copy_preserve_soft copy_preserve_ext copy_soft_cycle
                  copy_ext_cycle copy_dangling plain_dump plain_diff plain_repack plain_copy plain_stat)
      add_test (NAME H5TOOLS-map-${case}
          COMMAND ${CMAKE_COMMAND}
              -DCASE=${case}
              -DH5DUMP=$<TARGET_FILE:h5dump> -DH5LS=$<TARGET_FILE:h5ls>
              -DH5DIFF=$<TARGET_FILE:h5diff> -DH5REPACK=$<TARGET_FILE:h5repack>
              -DH5COPY=$<TARGET_FILE:h5copy> -DH5STAT=$<TARGET_FILE:h5stat>
              -P ${HDF5_TOOLS_TEST_MISC_SOURCE_DIR}/map_inspection.cmake)
      set_tests_properties (H5TOOLS-map-${case} PROPERTIES WORKING_DIRECTORY "${map_test_dir}"
          FIXTURES_REQUIRED map_inspection LABELS "map_inspection")
    endforeach ()
    foreach (case mixed alias storage tiny default summary repack plain)
      add_test (NAME H5TOOLS-map-stat-${case}
          COMMAND ${CMAKE_COMMAND} -DCASE=${case}
              -DH5STAT=$<TARGET_FILE:h5stat> -DH5REPACK=$<TARGET_FILE:h5repack>
              -P ${HDF5_TOOLS_TEST_MISC_SOURCE_DIR}/map_stat.cmake)
      set_tests_properties (H5TOOLS-map-stat-${case} PROPERTIES WORKING_DIRECTORY "${map_test_dir}"
          FIXTURES_REQUIRED map_inspection LABELS "map_inspection;map_stat")
    endforeach ()
  endif ()
endif ()
