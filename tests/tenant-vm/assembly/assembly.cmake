# AttoAssembly programs, compiled by both of its compilers and run through the same runner as compiled .atto actors.
set(ASSEMBLY "${CMAKE_CURRENT_LIST_DIR}")
set(ASSEMBLY_GEN "${CMAKE_CURRENT_BINARY_DIR}/assembly")
set(LOWER_ASSEMBLY "${CMAKE_CURRENT_BINARY_DIR}/lower-assembly/release/atto-lower-assembly")
file(GLOB LOWER_ASSEMBLY_SOURCES CONFIGURE_DEPENDS "${TOOLS}/lower-assembly/src/*.rs")
add_custom_command(OUTPUT "${LOWER_ASSEMBLY}"
    COMMAND "${CARGO}" build --release --locked --quiet --manifest-path "${TOOLS}/lower-assembly/Cargo.toml"
        --target-dir "${CMAKE_CURRENT_BINARY_DIR}/lower-assembly"
    COMMAND "${CMAKE_COMMAND}" -E touch "${LOWER_ASSEMBLY}"
    DEPENDS ${LOWER_ASSEMBLY_SOURCES} ${LOWER_SOURCES} "${TOOLS}/lower-assembly/Cargo.toml" "${TOOLS}/lower-assembly/Cargo.lock" VERBATIM)
add_test(NAME tenant_vm_assembly_unit_tests COMMAND "${CARGO}" test --release --locked --quiet
    --manifest-path "${TOOLS}/lower-assembly/Cargo.toml" --target-dir "${CMAKE_CURRENT_BINARY_DIR}/lower-assembly")

# In the order of their kinds, which the table and parent.hex rely on.
set(PROGRAMS counter sum divide load calls parent overlap atto_counter atto_gate)
list(TRANSFORM PROGRAMS REPLACE "(.+)" "${ASSEMBLY}/\\1.hex")
add_executable(tenant_vm_assembly_suite atto-suite/runner.c)
target_link_libraries(tenant_vm_assembly_suite PRIVATE tenantvm Threads::Threads)
foreach(backend cranelift llvm)
    add_custom_command(OUTPUT "${ASSEMBLY_GEN}/${backend}/atto_programs/manifest.json"
        COMMAND "${LOWER_ASSEMBLY}" ${PROGRAMS} --backend ${backend} --clang "${LOWER_CLANG}"
            --out "${ASSEMBLY_GEN}/${backend}/atto_programs"
        DEPENDS ${PROGRAMS} "${LOWER_ASSEMBLY}" VERBATIM)
    add_custom_target(tenant_vm_assembly_${backend}_guest DEPENDS "${ASSEMBLY_GEN}/${backend}/atto_programs/manifest.json")
    add_test(NAME tenant_vm_assembly_suite_${backend} COMMAND tenant_vm_assembly_suite "${ASSEMBLY_GEN}/${backend}" "${ASSEMBLY}/cases.tsv")
    set_tests_properties(tenant_vm_assembly_suite_${backend} PROPERTIES TIMEOUT 120)
endforeach()
# Version 8, each program as a guest of its own. The .hex files have the numbers of its actors.
add_executable(tenant_vm_torn_start_test "${ASSEMBLY}/torn_start_test.cpp")
target_link_libraries(tenant_vm_torn_start_test PRIVATE tenantvm Threads::Threads)
foreach(backend cranelift llvm)
    set(V8_MANIFESTS "")
    foreach(program links points starts stuck torn)
        file(GLOB ACTORS CONFIGURE_DEPENDS "${ASSEMBLY}/v8/${program}.*.hex")
        list(SORT ACTORS)
        set(FOLDER "${ASSEMBLY_GEN}/${backend}/atto_v8_${program}")
        add_custom_command(OUTPUT "${FOLDER}/manifest.json"
            COMMAND "${LOWER_ASSEMBLY}" ${ACTORS} --backend ${backend} --clang "${LOWER_CLANG}" --out "${FOLDER}"
            DEPENDS ${ACTORS} "${LOWER_ASSEMBLY}" VERBATIM)
        list(APPEND V8_MANIFESTS "${FOLDER}/manifest.json")
    endforeach()
    add_custom_target(tenant_vm_assembly_v8_${backend}_guests DEPENDS ${V8_MANIFESTS})
    add_dependencies(tenant_vm_assembly_v8_${backend}_guests tenant_vm_assembly_${backend}_guest)
    add_dependencies(tenant_vm_assembly_suite tenant_vm_assembly_v8_${backend}_guests)
    add_dependencies(tenant_vm_torn_start_test tenant_vm_assembly_v8_${backend}_guests)
    add_test(NAME tenant_vm_assembly_v8_suite_${backend} COMMAND tenant_vm_assembly_suite "${ASSEMBLY_GEN}/${backend}" "${ASSEMBLY}/cases-v8.tsv")
    add_test(NAME tenant_vm_assembly_torn_start_${backend} COMMAND tenant_vm_torn_start_test "${ASSEMBLY_GEN}/${backend}/atto_v8_torn")
    set_tests_properties(tenant_vm_assembly_v8_suite_${backend} tenant_vm_assembly_torn_start_${backend} PROPERTIES TIMEOUT 120)
endforeach()
# One after the other, or both would build the tool at the same time.
add_dependencies(tenant_vm_assembly_llvm_guest tenant_vm_assembly_cranelift_guest)
add_dependencies(tenant_vm_assembly_suite tenant_vm_assembly_llvm_guest)
if(TJSV)
    add_test(NAME tenant_vm_assembly_manifest_contract
        COMMAND "${ROOT}/contracts/tenant-vm-assembly-guest-v1/check.sh" "${TJSV}" "${ASSEMBLY_GEN}")
    set_tests_properties(tenant_vm_assembly_manifest_contract PROPERTIES TIMEOUT 120)
else()
    message(STATUS "tenant_vm_assembly_manifest_contract NOT_EXECUTED: no tjsv")
endif()
