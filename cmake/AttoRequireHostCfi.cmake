# Opt-in, host compiler only. Use as CMAKE_PROJECT_INCLUDE on the LLVM root.
# Does not certify active enforcement or change the generated guest executable.
if(NOT CMAKE_CURRENT_SOURCE_DIR STREQUAL CMAKE_SOURCE_DIR)
  return()
endif()
if(NOT PROJECT_NAME STREQUAL "oreslang_llvm")
  message(FATAL_ERROR "Atto host CFI requirement must target oreslang_llvm")
endif()
if(CMAKE_CROSSCOMPILING OR NOT CMAKE_SYSTEM_NAME STREQUAL "Linux" OR
   NOT CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64)$" OR
   NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang" OR
   NOT CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "GNU")
  message(FATAL_ERROR "Atto host CFI requirement: unsupported toolchain/profile; no downgrade")
endif()

function(atto_require_host_cfi_apply)
  if(NOT TARGET oreslang-llvmc)
    message(FATAL_ERROR "Atto host CFI requirement: production target missing; no downgrade")
  endif()
  get_target_property(kind oreslang-llvmc TYPE)
  get_target_property(imported oreslang-llvmc IMPORTED)
  if(NOT kind STREQUAL "EXECUTABLE" OR imported)
    message(FATAL_ERROR "Atto host CFI requirement: expected local executable target")
  endif()
  set(flags -flto -fvisibility=hidden -fsanitize=cfi-icall)
  set(link_flags ${flags} -fuse-ld=lld)
  include(CheckCXXSourceCompiles)
  set(CMAKE_TRY_COMPILE_TARGET_TYPE EXECUTABLE)
  string(JOIN " " CMAKE_REQUIRED_FLAGS ${flags})
  set(CMAKE_REQUIRED_LINK_OPTIONS ${link_flags})
  unset(ATTO_REQUIRED_HOST_CFI_LINKS CACHE)
  unset(ATTO_REQUIRED_HOST_CFI_LINKS)
  check_cxx_source_compiles([=[
int increment(int x) { return x + 1; }
int (*volatile callback)(int) = increment;
int main() { return callback(41) == 42 ? 0 : 1; }
]=] ATTO_REQUIRED_HOST_CFI_LINKS)
  if(NOT ATTO_REQUIRED_HOST_CFI_LINKS)
    message(FATAL_ERROR "Atto host CFI requirement: executable probe failed; no downgrade")
  endif()
  target_compile_options(oreslang-llvmc PRIVATE ${flags})
  target_link_options(oreslang-llvmc PRIVATE ${link_flags})
  message(STATUS "Atto host CFI flags required for oreslang-llvmc; full target build and active enforcement NOT_VERIFIED")
endfunction()

# Apply after the root has declared the production executable. An early return
# into a host-only test profile must fail instead of silently omitting CFI.
cmake_language(DEFER CALL atto_require_host_cfi_apply)
