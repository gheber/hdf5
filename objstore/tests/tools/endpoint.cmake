# Relink the reader for the HTTPS fixture only. No test CA or routing hook in the real plugin.
find_program(OBJSTORE_TEST_OPENSSL openssl)
if(OBJSTORE_TEST_OPENSSL)
  add_library(test_endpoint_plugin MODULE src/readonly_vfd.cpp tests/tools/endpoint_loopback.cpp)
  target_link_libraries(test_endpoint_plugin PRIVATE objstore_engine ${OBJSTORE_HDF5_TARGET} AWS::aws-c-s3)
  target_compile_options(test_endpoint_plugin PRIVATE -Wall -Wextra)
  target_link_options(test_endpoint_plugin PRIVATE "LINKER:--exclude-libs,ALL" "LINKER:-z,nodelete"
                      "LINKER:--wrap=aws_http_connection_manager_new"
                      "LINKER:--wrap=aws_credentials_provider_new_chain_default"
                      "LINKER:--wrap=aws_tls_ctx_options_init_default_client")
  set_target_properties(test_endpoint_plugin PROPERTIES OUTPUT_NAME h5fd_objstore
    LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/endpoint-test-plugins"
    CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)
  add_test(NAME readonly_vfd_endpoint COMMAND ${Python3_EXECUTABLE} -EB
           ${CMAKE_CURRENT_SOURCE_DIR}/tests/tools/test_endpoint.py ${OBJSTORE_TEST_OPENSSL}
           $<TARGET_FILE:h5objstore> $<TARGET_FILE_DIR:test_endpoint_plugin>
           $<TARGET_FILE:test_readonly_vfd> ${CMAKE_CURRENT_SOURCE_DIR}/../tools/test/testfiles/bounds_latest_latest.h5)
  set_tests_properties(readonly_vfd_endpoint PROPERTIES TIMEOUT 120)
endif()
