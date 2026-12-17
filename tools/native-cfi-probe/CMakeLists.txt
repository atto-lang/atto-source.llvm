cmake_minimum_required(VERSION 3.16)
project(atto_native_cfi_probe LANGUAGES CXX)

# Standalone HOST toolchain probe only. Not an Atto guest or activation proof.
# This intentionally does not change the production compiler's build flags.
if(CMAKE_CROSSCOMPILING)
  message(FATAL_ERROR "Native CFI host probe requires native execution")
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "^(Clang|AppleClang)$")
  message(FATAL_ERROR "Native CFI host probe requires a Clang-family compiler")
endif()
set(ATTO_CFI_LINKER "" CACHE STRING "Optional Clang linker name, e.g. lld")
set(cfi_flags -flto -fvisibility=hidden -fsanitize=cfi-icall)
set(link_flags ${cfi_flags})
if(NOT ATTO_CFI_LINKER STREQUAL "")
  if(NOT ATTO_CFI_LINKER MATCHES "^[A-Za-z0-9_+-]+$")
    message(FATAL_ERROR "Invalid linker name")
  endif()
  list(APPEND link_flags "-fuse-ld=${ATTO_CFI_LINKER}")
endif()

# A fresh executable compile/link test, not a flag-only or static-library test.
include(CheckCXXSourceCompiles)
set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
string(JOIN " " CMAKE_REQUIRED_FLAGS ${cfi_flags})
set(CMAKE_REQUIRED_LINK_OPTIONS ${link_flags})
unset(ATTO_CFI_HOST_LINKS CACHE)
check_cxx_source_compiles([=[
int increment(int x) { return x + 1; }
int (*volatile callback)(int) = increment;
int main() { return callback(41) == 42 ? 0 : 1; }
]=] ATTO_CFI_HOST_LINKS)
if(NOT ATTO_CFI_HOST_LINKS)
  message(FATAL_ERROR "Required host CFI compile/link probe failed; no downgrade")
endif()
unset(CMAKE_REQUIRED_FLAGS)
unset(CMAKE_REQUIRED_LINK_OPTIONS)

file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/probe.cpp" [=[
int increment(int x) { return x + 1; }
int (*volatile callback)(int) = increment;
int main() { return callback(41) == 42 ? 0 : 1; }
]=])
add_executable(atto_cfi_host_probe "${CMAKE_CURRENT_BINARY_DIR}/probe.cpp")
target_compile_options(atto_cfi_host_probe PRIVATE ${cfi_flags})
target_link_options(atto_cfi_host_probe PRIVATE ${link_flags})
enable_testing()
add_test(NAME cfi_host_positive COMMAND atto_cfi_host_probe)
set_tests_properties(cfi_host_positive PROPERTIES TIMEOUT 10 LABELS "host-only;toolchain")
message(STATUS "CFI host toolchain compile/link accepted; run CTest for positive execution. Guest support and active enforcement remain NOT_VERIFIED.")
