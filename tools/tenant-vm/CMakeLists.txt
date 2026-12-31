# libtenantvm: the tenant-VM core behind its C API, for hosts in other languages to load.
#   cmake -S tools/tenant-vm -B build/tenantvm && cmake --build build/tenantvm
cmake_minimum_required(VERSION 3.20)
project(tenantvm LANGUAGES C CXX)
find_package(Threads REQUIRED)
set(TENANT_VM_SOURCES "${CMAKE_CURRENT_LIST_DIR}/../../src/main/cpp")
add_library(tenantvm SHARED
    "${TENANT_VM_SOURCES}/oreslang/runtime/TenantVm.cpp"
    "${TENANT_VM_SOURCES}/oreslang/runtime/TenantVmGuestLoader.cpp"
    "${TENANT_VM_SOURCES}/oreslang/runtime/TenantVmCApi.cpp")
target_include_directories(tenantvm PUBLIC "${TENANT_VM_SOURCES}")
target_compile_features(tenantvm PRIVATE cxx_std_17)
target_compile_definitions(tenantvm PRIVATE TENANT_VM_C_API_EXPORT)
# Only the C API is exported, so nobody can come to depend on the C++ inside it.
set_target_properties(tenantvm PROPERTIES CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN ON)
target_link_libraries(tenantvm PRIVATE Threads::Threads ${CMAKE_DL_LIBS})
