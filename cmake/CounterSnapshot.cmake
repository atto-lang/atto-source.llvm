# Trusted host reference from atto-common-source 2c1b75c370f30aadc93e80fc9df2eb0db6e3bde8.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_LIST_DIR}/../native/include/atto/sharded_counter_v1.hpp"
    "${CMAKE_CURRENT_LIST_DIR}/../native/tests/sharded_counter_v1.cpp")
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/../native/include/atto/sharded_counter_v1.hpp" ATTO_COUNTER_HEADER_SHA)
file(SHA256 "${CMAKE_CURRENT_LIST_DIR}/../native/tests/sharded_counter_v1.cpp" ATTO_COUNTER_TEST_SHA)
if(NOT ATTO_COUNTER_HEADER_SHA STREQUAL "0acfadb4ae2da60bd670c4e05a670c501ff2bb9bf9feb8fe9b4bc1eb92a4ed3d" OR
   NOT ATTO_COUNTER_TEST_SHA STREQUAL "0b2043b9c0247948ecbea27bf27e06b8e3b0a625ebd30eb69191f249c8955019")
  message(FATAL_ERROR "Shared sharded counter source drift")
endif()
