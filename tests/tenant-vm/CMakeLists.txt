cmake_minimum_required(VERSION 3.20)
project(tenant_vm LANGUAGES C CXX)
include(CTest)
find_package(Threads REQUIRED)

option(TENANT_VM_SANITIZE "ASan+UBSan on the host" OFF)
option(TENANT_VM_TSAN "TSan on the host" OFF)
# Security verification runners must not silently skip missing OpenSSL crypto.
option(TENANT_VM_REQUIRE_SNP_CRYPTO "Reject host test configuration without OpenSSL::Crypto SNP tests" OFF)
# Release evidence MUST include compiler-generated .atto guests, not a host-only suite.
option(TENANT_VM_REQUIRE_ATTO_GUESTS "Reject configurations without exact-source .atto compiler lowering" OFF)

set(ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
add_compile_options(-Wall -Wextra -Wpedantic -Werror -UNDEBUG)
# TSan delivers a signal only at the next intercepted call. TenantVm.cpp gets around that on Linux.
if(TENANT_VM_TSAN AND NOT CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(TENANT_VM_INTERRUPTS_DEFERRED ON)
    add_compile_definitions(TENANT_VM_INTERRUPTS_DEFERRED)
endif()
include_directories("${ROOT}/src/main/cpp" "${CMAKE_CURRENT_LIST_DIR}")

# Guests stay unsanitized and unprotected: sanitizers would add the libc calls and host
# memory access that guest code must never make. They are the code under test, not tools.
add_library(tenant_vm_guests STATIC guests.c)
target_compile_options(tenant_vm_guests PRIVATE -O1 -fno-stack-protector -Wno-infinite-recursion
    -Wno-gnu-designator -Wno-c99-designator -fno-sanitize=all)

add_executable(tenant_vm_test tenant_vm_test.cpp "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp")
target_link_libraries(tenant_vm_test PRIVATE tenant_vm_guests Threads::Threads)
if(NOT TENANT_VM_SANITIZE AND NOT TENANT_VM_TSAN)
    target_compile_definitions(tenant_vm_test PRIVATE TENANT_VM_TIMING_ASSERTS)
endif()
if(TENANT_VM_SANITIZE)
    target_compile_options(tenant_vm_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(tenant_vm_test PRIVATE -fsanitize=address,undefined)
endif()
if(TENANT_VM_TSAN)
    target_compile_options(tenant_vm_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(tenant_vm_test PRIVATE -fsanitize=thread)
endif()
add_test(NAME tenant_vm_test COMMAND tenant_vm_test)
set_tests_properties(tenant_vm_test PROPERTIES TIMEOUT 300)
if(NOT TENANT_VM_SANITIZE AND NOT TENANT_VM_TSAN)
    # Use a separate process so the default disposition precedes host startup.
    add_test(NAME tenant_vm_default_siginfo
        COMMAND tenant_vm_test a_host_fault_stays_fatal --default-siginfo)
    set_tests_properties(tenant_vm_default_siginfo PROPERTIES TIMEOUT 15)
endif()
# The host's own checks on numbers that guests choose: as shipped, mispredicted, and without the clamps.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT TENANT_VM_SANITIZE AND NOT TENANT_VM_TSAN) # needs __builtin_assume
    foreach(variant "" _mispredicted _unclamped)
        set(name "tenant_vm_host_speculation${variant}_test")
        add_executable(${name} host_speculation_test.cpp "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp")
        target_compile_options(${name} PRIVATE -O2) # the optimizer is part of what is under test
        target_link_libraries(${name} PRIVATE Threads::Threads)
        if(variant)
            target_compile_definitions(${name} PRIVATE ORES_VM_TEST_MISPREDICT)
        endif()
        if(variant STREQUAL "_unclamped")
            target_compile_definitions(${name} PRIVATE ORES_VM_TEST_NO_CLAMP)
        endif()
        add_test(NAME ${name} COMMAND ${name})
        set_tests_properties(${name} PROPERTIES TIMEOUT 60)
    endforeach()
endif()
# Its own process, because the handlers it installs have to come before the first host.
add_executable(tenant_vm_signal_chaining_test signal_chaining_test.cpp "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp")
target_link_libraries(tenant_vm_signal_chaining_test PRIVATE Threads::Threads)
if(NOT TENANT_VM_SANITIZE AND NOT TENANT_VM_TSAN) # sanitizers own SIGSEGV
    add_test(NAME tenant_vm_signal_chaining_test COMMAND tenant_vm_signal_chaining_test)
    set_tests_properties(tenant_vm_signal_chaining_test PROPERTIES TIMEOUT 30)
endif()
# The C API, as hosts in other languages use it.
foreach(name async_calls limits types)
    set(name tenant_vm_${name}_test)
    string(REGEX REPLACE "^tenant_vm_" "" source ${name})
    add_executable(${name} ${source}.cpp
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp"
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmGuestLoader.cpp"
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmTypes.cpp"
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmCApi.cpp")
    target_link_libraries(${name} PRIVATE tenant_vm_guests Threads::Threads ${CMAKE_DL_LIBS})
    if(TENANT_VM_SANITIZE)
        target_compile_options(${name} PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(${name} PRIVATE -fsanitize=address,undefined)
    endif()
    if(TENANT_VM_TSAN)
        target_compile_options(${name} PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(${name} PRIVATE -fsanitize=thread)
    endif()
    if(name STREQUAL "tenant_vm_types_test")
        add_test(NAME ${name} COMMAND ${name} "${CMAKE_CURRENT_LIST_DIR}/typed-frames.tsv")
    else()
        add_test(NAME ${name} COMMAND ${name})
    endif()
    set_tests_properties(${name} PROPERTIES TIMEOUT 60)
endforeach()
add_executable(tenant_vm_restart_backoff_test restart_backoff_test.cpp)
add_test(NAME tenant_vm_restart_backoff_test COMMAND tenant_vm_restart_backoff_test)
set_tests_properties(tenant_vm_restart_backoff_test PROPERTIES TIMEOUT 30)
add_test(NAME tenant_vm_restart_zero_window COMMAND tenant_vm_test zero_restart_window_is_rejected_and_zero_budget_is_bounded)
set_tests_properties(tenant_vm_restart_zero_window PROPERTIES TIMEOUT 30)

# Focused host arithmetic/concurrency regression; not guest execution evidence.
add_executable(tenant_vm_cpu_accounting_test tenant_vm_cpu_accounting_test.cpp)
target_include_directories(tenant_vm_cpu_accounting_test PRIVATE "${ROOT}/src/main/cpp/oreslang/runtime")
target_link_libraries(tenant_vm_cpu_accounting_test PRIVATE Threads::Threads)
if(TENANT_VM_SANITIZE)
    target_compile_options(tenant_vm_cpu_accounting_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(tenant_vm_cpu_accounting_test PRIVATE -fsanitize=address,undefined)
endif()
if(TENANT_VM_TSAN)
    target_compile_options(tenant_vm_cpu_accounting_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(tenant_vm_cpu_accounting_test PRIVATE -fsanitize=thread)
endif()
add_test(NAME tenant_vm_cpu_accounting_test COMMAND tenant_vm_cpu_accounting_test)
set_tests_properties(tenant_vm_cpu_accounting_test PROPERTIES TIMEOUT 60)

add_executable(tenant_vm_cpu_accounting_oracle_test tenant_vm_cpu_accounting_oracle_test.cpp)
target_include_directories(tenant_vm_cpu_accounting_oracle_test PRIVATE "${ROOT}/src/main/cpp/oreslang/runtime")
target_link_libraries(tenant_vm_cpu_accounting_oracle_test PRIVATE Threads::Threads)
if(TENANT_VM_SANITIZE)
    target_compile_options(tenant_vm_cpu_accounting_oracle_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
    target_link_options(tenant_vm_cpu_accounting_oracle_test PRIVATE -fsanitize=address,undefined)
endif()
if(TENANT_VM_TSAN)
    target_compile_options(tenant_vm_cpu_accounting_oracle_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
    target_link_options(tenant_vm_cpu_accounting_oracle_test PRIVATE -fsanitize=thread)
endif()
add_test(NAME tenant_vm_cpu_accounting_oracle_test COMMAND tenant_vm_cpu_accounting_oracle_test)
set_tests_properties(tenant_vm_cpu_accounting_oracle_test PROPERTIES TIMEOUT 60)



# Security substrate only: checks live turn identity predicates and actor-private
# Offset32 bounds. This is NOT an admitted guest ABI-v5 filesystem test.
add_executable(tenant_vm_fs_turn_auth_test tenant_vm_fs_turn_auth_test.cpp)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(tenant_vm_fs_turn_auth_test PRIVATE -Wall -Wextra -Wpedantic -Werror -UNDEBUG)
endif()
add_test(NAME tenant_vm_fs_turn_auth_host_only COMMAND tenant_vm_fs_turn_auth_test)
set_tests_properties(tenant_vm_fs_turn_auth_host_only PROPERTIES TIMEOUT 15)

# Host-only policy preflight. This is not a hardware TEE attestation test.
add_executable(tenant_vm_confidential_attestation_preflight_test
    confidential_attestation_preflight_test.cpp)
add_test(NAME tenant_vm_confidential_attestation_preflight_test
    COMMAND tenant_vm_confidential_attestation_preflight_test)
set_tests_properties(tenant_vm_confidential_attestation_preflight_test PROPERTIES TIMEOUT 10)

# ABI-correct SNP raw report inspection and signature-only P384/SHA384 test.
# This test signs a *synthetic* report using a locally generated key and MUST
# NOT be recorded as AMD-backed hardware attestation or endorsement evidence.
find_package(OpenSSL QUIET COMPONENTS Crypto)
if(TENANT_VM_REQUIRE_SNP_CRYPTO AND NOT OpenSSL_FOUND)
    message(FATAL_ERROR "SNP_CRYPTO_NOT_EXECUTED: OpenSSL::Crypto required for SNP signature and VCEK tests")
endif()
if(OpenSSL_FOUND)
    add_executable(tenant_vm_sev_snp_report_verification_test
        sev_snp_report_verification_test.cpp)
    target_link_libraries(tenant_vm_sev_snp_report_verification_test PRIVATE OpenSSL::Crypto)
    if(TENANT_VM_SANITIZE)
        target_compile_options(tenant_vm_sev_snp_report_verification_test PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(tenant_vm_sev_snp_report_verification_test PRIVATE
            -fsanitize=address,undefined)
    endif()
    add_test(NAME tenant_vm_sev_snp_report_verification_test
        COMMAND tenant_vm_sev_snp_report_verification_test)
    set_tests_properties(tenant_vm_sev_snp_report_verification_test PROPERTIES TIMEOUT 30)

    # Negative-only offline VCEK endorsement checks: synthetic/absent AMD roots
    # must never turn into a hardware attestation claim.
    add_executable(tenant_vm_sev_snp_vcek_endorsement_test
        sev_snp_vcek_endorsement_test.cpp)
    target_link_libraries(tenant_vm_sev_snp_vcek_endorsement_test PRIVATE OpenSSL::Crypto)
    if(TENANT_VM_SANITIZE)
        target_compile_options(tenant_vm_sev_snp_vcek_endorsement_test PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(tenant_vm_sev_snp_vcek_endorsement_test PRIVATE
            -fsanitize=address,undefined)
    endif()
    add_test(NAME tenant_vm_sev_snp_vcek_endorsement_test
        COMMAND tenant_vm_sev_snp_vcek_endorsement_test)
    set_tests_properties(tenant_vm_sev_snp_vcek_endorsement_test PROPERTIES TIMEOUT 30)
else()
    message(STATUS "SNP OpenSSL signature primitive NOT_EXECUTED: OpenSSL::Crypto unavailable")
endif()

# Enforced path: tenant source or Wasm, admitted and lowered to a loadable library. Needs WABT.
find_program(WAT2WASM wat2wasm)
find_program(WASM2C wasm2c)
find_path(WASM_RT_INCLUDE wasm-rt.h)
find_program(LOWER_CLANG NAMES clang clang-18 clang-19 clang-20)
find_program(CARGO cargo)
# Optional, for .atto. The compiler may come from a different build.
set(TENANT_VM_ATTO_COMPILER "" CACHE FILEPATH "oreslang-llvmc, to lower real .atto source")
set(TENANT_VM_TYPED_COMPILER "" CACHE FILEPATH "atto-nominal-wasm of atto-source.rs, to compile actors with typed messages")
set(TENANT_VM_ATTO_IR_DIR "" CACHE PATH "IR already emitted by oreslang-llvmc --target=wasm32, one NAME.ll per fixture")
set(TENANT_VM_WASM_CLANG "${LOWER_CLANG}" CACHE FILEPATH "clang that can target wasm32")
if(TENANT_VM_REQUIRE_ATTO_GUESTS)
    if(NOT TENANT_VM_ATTO_COMPILER OR NOT EXISTS "${TENANT_VM_ATTO_COMPILER}" OR IS_DIRECTORY "${TENANT_VM_ATTO_COMPILER}")
        message(FATAL_ERROR "ATTO_E2E_NOT_EXECUTED: explicit executable TENANT_VM_ATTO_COMPILER required")
    endif()
    if(TENANT_VM_ATTO_IR_DIR)
        message(FATAL_ERROR "ATTO_E2E_NOT_EXECUTED: pre-generated .ll is not a source compiler run")
    endif()
    if(NOT WAT2WASM OR NOT WASM2C OR NOT WASM_RT_INCLUDE OR NOT LOWER_CLANG OR NOT CARGO)
        message(FATAL_ERROR "ATTO_E2E_NOT_EXECUTED: WABT, clang, cargo and wasm-rt.h required")
    endif()
endif()
find_program(TENANT_VM_WASM_LD NAMES wasm-ld wasm-ld-18 wasm-ld-19 wasm-ld-20)
if(TENANT_VM_REQUIRE_ATTO_GUESTS AND NOT TENANT_VM_WASM_LD)
    message(FATAL_ERROR "ATTO_E2E_NOT_EXECUTED: wasm-ld required for .atto guest lowering")
endif()

if(WAT2WASM AND WASM2C AND WASM_RT_INCLUDE AND LOWER_CLANG AND CARGO)
    # The adapter, the clamps and the guest ABI are compiled into the tool.
    set(TOOLS "${CMAKE_CURRENT_LIST_DIR}/../../tools/tenant-vm")
    set(LOWER "${CMAKE_CURRENT_BINARY_DIR}/lower-guest/release/atto-lower-guest")
    set(ADMISSION_TEST "${CMAKE_CURRENT_BINARY_DIR}/lower-guest/release/admission-test")
    file(GLOB LOWER_SOURCES CONFIGURE_DEPENDS "${TOOLS}/lower-guest/src/*.rs")
    add_custom_command(OUTPUT "${LOWER}" "${ADMISSION_TEST}"
        COMMAND "${CARGO}" build --release --locked --quiet --manifest-path "${TOOLS}/lower-guest/Cargo.toml"
            --target-dir "${CMAKE_CURRENT_BINARY_DIR}/lower-guest"
        COMMAND "${CMAKE_COMMAND}" -E touch "${LOWER}" "${ADMISSION_TEST}"
        DEPENDS ${LOWER_SOURCES} "${TOOLS}/lower-guest/Cargo.toml" "${TOOLS}/guest_adapter.c" "${TOOLS}/guest_speculation.h" "${TOOLS}/guest_clamp.h"
            "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmGuestAbi.h" VERBATIM)
    add_test(NAME tenant_vm_lower_guest_unit_tests COMMAND "${CARGO}" test --locked --quiet
        --manifest-path "${TOOLS}/lower-guest/Cargo.toml" --target-dir "${CMAKE_CURRENT_BINARY_DIR}/lower-guest")
    set(GEN "${CMAKE_CURRENT_BINARY_DIR}/lowered")
    set(LOWER_ARGS --wasm-rt-include "${WASM_RT_INCLUDE}"
        --clang "${LOWER_CLANG}" --wat2wasm "${WAT2WASM}" --wasm2c "${WASM2C}")
    set(LOWERED_OUTPUTS "")
    function(lower_guest name input)
        add_custom_command(OUTPUT "${GEN}/${name}/manifest.json"
            COMMAND "${LOWER}" "${input}" --out "${GEN}/${name}" ${LOWER_ARGS} ${ARGN}
            DEPENDS "${input}" "${LOWER}" VERBATIM)
        set(LOWERED_OUTPUTS ${LOWERED_OUTPUTS} "${GEN}/${name}/manifest.json" PARENT_SCOPE)
    endfunction()
    set(HOSTILE "${CMAKE_CURRENT_LIST_DIR}/lowered/hostile.wat")
    lower_guest(hostile_bounds "${HOSTILE}" --mode bounds)
    lower_guest(hostile_guard "${HOSTILE}" --mode guard)
    # Speculative clamps: as shipped, with every check mispredicted, and with the clamps gone as well.
    set(SPECULATION "${CMAKE_CURRENT_LIST_DIR}/lowered/speculation.wat")
    lower_guest(speculation "${SPECULATION}")
    lower_guest(speculation_mispredicted "${SPECULATION}" --test-define ORES_VM_TEST_MISPREDICT=1)
    lower_guest(speculation_unclamped "${SPECULATION}" --test-define ORES_VM_TEST_MISPREDICT=1
        --test-define ORES_VM_TEST_NO_CLAMP=1)

    # An actor with typed messages that lies to its adapter. Only an annotation can put its custom section there.
    set(TYPED_DEFINITION TENANT_VM_HAVE_TYPED_WAT)
    execute_process(COMMAND "${WAT2WASM}" --help OUTPUT_VARIABLE WAT2WASM_HELP)
    set(ANNOTATIONS "")
    if(WAT2WASM_HELP MATCHES "--enable-annotations")
        set(ANNOTATIONS --enable-annotations)
    endif()
    set(TYPED "${CMAKE_CURRENT_BINARY_DIR}/typed.wasm")
    add_custom_command(OUTPUT "${TYPED}"
        COMMAND "${WAT2WASM}" ${ANNOTATIONS} "${CMAKE_CURRENT_LIST_DIR}/lowered/typed.wat" -o "${TYPED}"
        DEPENDS "${CMAKE_CURRENT_LIST_DIR}/lowered/typed.wat" VERBATIM)
    lower_guest(typed "${TYPED}")
    lower_guest(typed_fault "${TYPED}" --test-define ORES_VM_TEST_COMMIT_FAULT_ON=2)
    lower_guest(typed_unsafe "${TYPED}" --test-define ORES_VM_TEST_COMMIT_FAULT_ON=2 --test-define ORES_VM_TEST_UNSAFE_COMMIT=1)
    lower_guest(typed_mispredicted "${TYPED}" --test-define ORES_VM_TEST_MISPREDICT=1)
    lower_guest(typed_unclamped "${TYPED}" --test-define ORES_VM_TEST_MISPREDICT=1 --test-define ORES_VM_TEST_NO_CLAMP=1)
    if(TENANT_VM_TYPED_COMPILER)
        list(APPEND TYPED_DEFINITION TENANT_VM_HAVE_TYPED_ATTO)
        foreach(fixture shop echo office)
            lower_guest(atto_typed_${fixture} "${CMAKE_CURRENT_LIST_DIR}/lowered/typed/${fixture}.atto"
                --typed-compiler "${TENANT_VM_TYPED_COMPILER}")
        endforeach()
    endif()

    set(ATTO_DEFINITION "")
    if(TENANT_VM_WASM_LD AND (TENANT_VM_ATTO_COMPILER OR TENANT_VM_ATTO_IR_DIR))
        set(ATTO_DEFINITION TENANT_VM_HAVE_ATTO)
        foreach(fixture counter doubler spin recurse work fleet misordered pair)
            if(TENANT_VM_ATTO_COMPILER)
                set(input "${CMAKE_CURRENT_LIST_DIR}/lowered/atto/${fixture}.atto")
            else()
                set(input "${TENANT_VM_ATTO_IR_DIR}/${fixture}.ll")
            endif()
            set(compiler_args "")
            if(TENANT_VM_ATTO_COMPILER)
                set(compiler_args --compiler "${TENANT_VM_ATTO_COMPILER}")
            endif()
            lower_guest(atto_${fixture} "${input}" ${compiler_args}
                --wasm-clang "${TENANT_VM_WASM_CLANG}" --wasm-ld "${TENANT_VM_WASM_LD}")
            if(fixture STREQUAL "pair")
                lower_guest(atto_pair_fault "${input}" ${compiler_args}
                    --wasm-clang "${TENANT_VM_WASM_CLANG}" --wasm-ld "${TENANT_VM_WASM_LD}"
                    --test-define ORES_VM_TEST_COMMIT_FAULT_ON=77)
                lower_guest(atto_pair_unsafe "${input}" ${compiler_args}
                    --wasm-clang "${TENANT_VM_WASM_CLANG}" --wasm-ld "${TENANT_VM_WASM_LD}"
                    --test-define ORES_VM_TEST_COMMIT_FAULT_ON=77 --test-define ORES_VM_TEST_UNSAFE_COMMIT=1)
            endif()
        endforeach()
    endif()
    if(TENANT_VM_REQUIRE_ATTO_GUESTS AND NOT ATTO_DEFINITION)
        message(FATAL_ERROR "ATTO_E2E_NOT_EXECUTED: real source lowering was not configured")
    endif()
    add_custom_target(tenant_vm_lowered_guests ALL DEPENDS ${LOWERED_OUTPUTS})

    add_executable(tenant_vm_lowered_test lowered/lowered_test.cpp
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp"
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmGuestLoader.cpp")
    target_include_directories(tenant_vm_lowered_test PRIVATE lowered)
    target_compile_definitions(tenant_vm_lowered_test PRIVATE ${ATTO_DEFINITION} ${TYPED_DEFINITION})
    target_link_libraries(tenant_vm_lowered_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(tenant_vm_lowered_test tenant_vm_lowered_guests)
    if(TENANT_VM_SANITIZE)
        target_compile_options(tenant_vm_lowered_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(tenant_vm_lowered_test PRIVATE -fsanitize=address,undefined)
    endif()
    if(TENANT_VM_TSAN)
        target_compile_options(tenant_vm_lowered_test PRIVATE -fsanitize=thread -fno-omit-frame-pointer)
        target_link_options(tenant_vm_lowered_test PRIVATE -fsanitize=thread)
    endif()
    if(TENANT_VM_INTERRUPTS_DEFERRED)
        message(STATUS "tenant_vm_lowered_test and tenant_vm_admission_test NOT_EXECUTED: TSan would never end their spinning guests here")
    else()
        add_test(NAME tenant_vm_lowered_test COMMAND tenant_vm_lowered_test "${GEN}")
        set_tests_properties(tenant_vm_lowered_test PROPERTIES TIMEOUT 300)
    endif()
    find_program(TJSV tjsv)
    if(TJSV)
        add_test(NAME tenant_vm_guest_manifest_contract COMMAND "${ROOT}/contracts/tenant-vm-guest-v1/check.sh" "${TJSV}" "${GEN}")
        set_tests_properties(tenant_vm_guest_manifest_contract PROPERTIES TIMEOUT 120)
    else()
        message(STATUS "tenant_vm_guest_manifest_contract NOT_EXECUTED: no tjsv")
    endif()
    find_program(TENANT_VM_OBJDUMP NAMES objdump llvm-objdump)
    add_executable(tenant_vm_speculation_test lowered/speculation_test.cpp
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp"
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmGuestLoader.cpp")
    target_link_libraries(tenant_vm_speculation_test PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(tenant_vm_speculation_test tenant_vm_lowered_guests)
    if(TENANT_VM_SANITIZE)
        target_compile_options(tenant_vm_speculation_test PRIVATE -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(tenant_vm_speculation_test PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME tenant_vm_speculation_test COMMAND tenant_vm_speculation_test "${GEN}" "${TENANT_VM_OBJDUMP}")
    set_tests_properties(tenant_vm_speculation_test PROPERTIES TIMEOUT 60)
    if(NOT TENANT_VM_INTERRUPTS_DEFERRED)
        add_test(NAME tenant_vm_admission_test COMMAND "${ADMISSION_TEST}"
            "${LOWER}" "$<TARGET_FILE:tenant_vm_lowered_test>" "${HOSTILE}" "${GEN}" ${LOWER_ARGS})
        set_tests_properties(tenant_vm_admission_test PROPERTIES TIMEOUT 900)
    endif()
    # What an embedding host in any language has to pass, here in plain C on the shared library.
    if(NOT TENANT_VM_SANITIZE AND NOT TENANT_VM_TSAN)
        add_subdirectory("${ROOT}/tools/tenant-vm" libtenantvm)
        add_executable(tenant_vm_hostile_suite hostile-suite/runner.c)
        target_link_libraries(tenant_vm_hostile_suite PRIVATE tenantvm Threads::Threads)
        add_dependencies(tenant_vm_hostile_suite tenant_vm_lowered_guests)
        add_test(NAME tenant_vm_hostile_suite COMMAND "${CMAKE_COMMAND}" -DRUNNER=$<TARGET_FILE:tenant_vm_hostile_suite>
            "-DGUEST=${GEN}/hostile_bounds" "-DCASES=${CMAKE_CURRENT_LIST_DIR}/hostile-suite/cases.tsv"
            -P "${CMAKE_CURRENT_LIST_DIR}/hostile-suite/run.cmake")
        set_tests_properties(tenant_vm_hostile_suite PROPERTIES TIMEOUT 120)
        if(ATTO_DEFINITION)
            # The same with compiled .atto actors.
            add_executable(tenant_vm_atto_suite atto-suite/runner.c)
            target_link_libraries(tenant_vm_atto_suite PRIVATE tenantvm Threads::Threads)
            add_dependencies(tenant_vm_atto_suite tenant_vm_lowered_guests)
            add_test(NAME tenant_vm_atto_suite COMMAND tenant_vm_atto_suite "${GEN}" "${CMAKE_CURRENT_LIST_DIR}/atto-suite/cases.tsv")
            set_tests_properties(tenant_vm_atto_suite PROPERTIES TIMEOUT 120)
        endif()
        if(TENANT_VM_TYPED_COMPILER)
            add_executable(tenant_vm_typed_suite atto-suite/runner.c)
            target_link_libraries(tenant_vm_typed_suite PRIVATE tenantvm Threads::Threads)
            add_dependencies(tenant_vm_typed_suite tenant_vm_lowered_guests)
            add_test(NAME tenant_vm_typed_suite COMMAND tenant_vm_typed_suite "${GEN}" "${CMAKE_CURRENT_LIST_DIR}/atto-suite/typed-cases.tsv")
            set_tests_properties(tenant_vm_typed_suite PROPERTIES TIMEOUT 120)
            add_executable(tenant_vm_services_test services_test.cpp)
            target_link_libraries(tenant_vm_services_test PRIVATE tenantvm Threads::Threads)
            add_dependencies(tenant_vm_services_test tenant_vm_lowered_guests)
            add_test(NAME tenant_vm_services_test COMMAND tenant_vm_services_test "${GEN}")
            set_tests_properties(tenant_vm_services_test PROPERTIES TIMEOUT 120)
        else()
            message(STATUS "tenant_vm_typed_suite and tenant_vm_services_test NOT_EXECUTED: no TENANT_VM_TYPED_COMPILER")
        endif()
    endif()
    if(TENANT_VM_REQUIRE_ATTO_GUESTS)
        # Require the compiler-dependent source cases, not just the hostile .wat suite.
        add_test(NAME tenant_vm_source_main COMMAND tenant_vm_lowered_test "${GEN}" atto_main_spawns_sends_and_stops)
        add_test(NAME tenant_vm_source_fleet COMMAND tenant_vm_lowered_test "${GEN}" atto_thousand_tenants_run_programs)
        add_test(NAME tenant_vm_source_isolation COMMAND tenant_vm_lowered_test "${GEN}" atto_actor_state_is_private_and_durable)
        set_tests_properties(tenant_vm_source_main tenant_vm_source_fleet tenant_vm_source_isolation PROPERTIES TIMEOUT 300)
    endif()
endif()

# Trusted scheduler-to-real-broker actor-incarnation lifecycle test. All
# filesystem I/O here is initiated by trusted host test code; there is no
# guest ABI-v5 filesystem callback and no compiled Atto .atto FS guest.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(tenant_vm_fs_lifecycle_test
        fs_lifecycle_test.cpp
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVm.cpp"
        "${ROOT}/native/src/host_fs_async.c"
        "${ROOT}/native/src/host_fs_broker.c")
    target_include_directories(tenant_vm_fs_lifecycle_test PRIVATE
        "${ROOT}/src/main/cpp" "${ROOT}/native/include")
    target_link_libraries(tenant_vm_fs_lifecycle_test PRIVATE tenant_vm_guests Threads::Threads)
    add_test(NAME tenant_vm_fs_lifecycle_host_only COMMAND tenant_vm_fs_lifecycle_test)
    set_tests_properties(tenant_vm_fs_lifecycle_host_only PROPERTIES TIMEOUT 45)
endif()

# Host-only, ABI-v5-shaped async FS adapter with synthetic trusted scheduler
# witness and real six-layer Linux broker. No .atto guest or live v5 callbacks.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    add_executable(tenant_vm_fs_host_dispatch_test
        fs_host_dispatch_test.cpp
        "${ROOT}/native/src/host_fs_async.c"
        "${ROOT}/native/src/host_fs_broker.c")
    target_include_directories(tenant_vm_fs_host_dispatch_test PRIVATE
        "${ROOT}/src/main/cpp" "${ROOT}/native/include")
    target_link_libraries(tenant_vm_fs_host_dispatch_test PRIVATE Threads::Threads)
    if(TENANT_VM_SANITIZE)
        target_compile_options(tenant_vm_fs_host_dispatch_test PRIVATE
            -fsanitize=address,undefined -fno-omit-frame-pointer)
        target_link_options(tenant_vm_fs_host_dispatch_test PRIVATE -fsanitize=address,undefined)
    endif()
    add_test(NAME tenant_vm_fs_host_dispatch_host_only COMMAND tenant_vm_fs_host_dispatch_test)
    set_tests_properties(tenant_vm_fs_host_dispatch_host_only PROPERTIES TIMEOUT 30)
endif()

# Host-only signature admission test for the existing sealed-image loader.
# The fixture is a C ABI-v4 .so, NOT a compiled .atto guest; v5 remains
# explicitly unsupported by the live TenantVM runtime.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(OpenSSL REQUIRED COMPONENTS Crypto)
    add_library(tenant_vm_signed_fs_fixture SHARED signed_fs_guest.c)
    target_include_directories(tenant_vm_signed_fs_fixture PRIVATE "${ROOT}/src/main/cpp")
    set_target_properties(tenant_vm_signed_fs_fixture PROPERTIES PREFIX "" OUTPUT_NAME "signed_fs_fixture")
    add_executable(tenant_vm_signed_fs_loader_test
        signed_fs_loader_test.cpp
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmGuestLoader.cpp"
        "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmSignedFsLoader.cpp"
        "${ROOT}/native/src/host_fs_signed_ceiling.c"
        "${ROOT}/native/src/host_fs_broker.c")
    target_include_directories(tenant_vm_signed_fs_loader_test PRIVATE
        "${ROOT}/src/main/cpp" "${ROOT}/native/include")
    target_link_libraries(tenant_vm_signed_fs_loader_test PRIVATE OpenSSL::Crypto Threads::Threads ${CMAKE_DL_LIBS})
    add_dependencies(tenant_vm_signed_fs_loader_test tenant_vm_signed_fs_fixture)
    add_test(NAME tenant_vm_signed_fs_loader_host_only
        COMMAND tenant_vm_signed_fs_loader_test "$<TARGET_FILE:tenant_vm_signed_fs_fixture>")
    set_tests_properties(tenant_vm_signed_fs_loader_host_only PROPERTIES TIMEOUT 30)
endif()

# A library is refused before it runs unless it carries the key the host expects.
add_library(tenant_vm_artifact_key_fixture SHARED artifact_key_guest.c)
target_include_directories(tenant_vm_artifact_key_fixture PRIVATE "${ROOT}/src/main/cpp")
add_executable(tenant_vm_artifact_key_test artifact_key_test.cpp
    "${ROOT}/src/main/cpp/oreslang/runtime/TenantVmGuestLoader.cpp")
target_include_directories(tenant_vm_artifact_key_test PRIVATE "${ROOT}/src/main/cpp")
target_link_libraries(tenant_vm_artifact_key_test PRIVATE ${CMAKE_DL_LIBS})
add_dependencies(tenant_vm_artifact_key_test tenant_vm_artifact_key_fixture)
add_test(NAME tenant_vm_artifact_key_test COMMAND tenant_vm_artifact_key_test "$<TARGET_FILE:tenant_vm_artifact_key_fixture>")
set_tests_properties(tenant_vm_artifact_key_test PROPERTIES TIMEOUT 30)
