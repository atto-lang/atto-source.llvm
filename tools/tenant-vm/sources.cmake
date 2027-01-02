# What libtenantvm is made of, for the library itself and for the tests that link it in.
get_filename_component(TENANT_VM_ROOT "${CMAKE_CURRENT_LIST_DIR}/../.." ABSOLUTE)
set(TENANT_VM_LIBRARY_SOURCES TenantVm.cpp TenantVmGuestLoader.cpp TenantVmTypes.cpp TenantVmFiles.cpp TenantVmHttp.cpp TenantVmHttpPolicy.cpp
    TenantVmDeploy.cpp AttoDeployControlV1.c AttoDeployStoreV1.c AttoDeployRulesV1.c TenantVmCApi.cpp)
list(TRANSFORM TENANT_VM_LIBRARY_SOURCES PREPEND "${TENANT_VM_ROOT}/src/main/cpp/oreslang/runtime/")
# The deploy endpoint without the actor runtime of the LLVM backend.
set_source_files_properties("${TENANT_VM_ROOT}/src/main/cpp/oreslang/runtime/AttoDeployControlV1.c"
    PROPERTIES COMPILE_DEFINITIONS ATTO_DEPLOY_CONTROL_TARGETS_ONLY)
list(APPEND TENANT_VM_LIBRARY_SOURCES "${TENANT_VM_ROOT}/native/src/host_fs_broker.c")
