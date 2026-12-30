# Trusted host reference from atto-common-source 6b05bb0d5c5917d82156e5626f4c472027406e89.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/../native/include/atto/sharded_counter_v1.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/../native/tests/sharded_counter_v1.cpp")
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/../native/include/atto/sharded_counter_v1.hpp" ATTO_COUNTER_HEADER_SHA)
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/../native/tests/sharded_counter_v1.cpp" ATTO_COUNTER_TEST_SHA)
if(NOT ATTO_COUNTER_HEADER_SHA STREQUAL "e3e0858d86aaa4895961505fe5052042246e2b9361b604cdbdd9c97e03f04c67" OR
   NOT ATTO_COUNTER_TEST_SHA STREQUAL "5bde5c5b35b821b89cfb38c667473889d9ca3d941d2e7aa02cc4c87873f73045")
  message(FATAL_ERROR "Shared sharded counter source drift")
endif()
