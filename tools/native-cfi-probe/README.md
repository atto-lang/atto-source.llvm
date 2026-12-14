# Native host CFI candidate

This opt-in candidate is part of atto-lang/atto-spec#715 and atto-lang/atto-platform-conformance#1949. It does not alter default builds or generated guest security. It is limited to the C++ LLVM compiler host on native Linux x86-64 with Clang and LLD.

## Standalone positive toolchain probe

From the repository root:

```sh
cmake -S tools/native-cfi-probe -B build/cfi-probe -DCMAKE_CXX_COMPILER=clang++ -DATTO_CFI_LINKER=lld
cmake --build build/cfi-probe
ctest --test-dir build/cfi-probe --output-on-failure
```

## Opt-in actual compiler target

Use a fresh build directory and the usual installed LLVM development dependencies:

```sh
cmake -S . -B build/host-cfi -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ -DCMAKE_PROJECT_INCLUDE="$PWD/cmake/AttoRequireHostCfi.cmake"
cmake --build build/host-cfi --target oreslang-llvmc
```

The project include defers application until the root has declared its local executable. It fails when the required target or compile/link support is missing; do not use a host-only early-return profile with this requirement. CMake configuration alone does not certify the resulting binary. This is not a new Atto CLI or target-profile contract.

## Scope and evidence

- Standalone host probe: re-executed successfully on Linux x86-64, Clang 17, LLD, CMake 3.31.6; CTest 1/1 passed; invalid linker rejected.
- Integration module: tested with a minimal stand-in executable named oreslang-llvmc; actual compile and link flags observed, positive CTest 1/1 passed, missing target and GCC configurations rejected.
- Integration module Git blob: a6fab723facf8a5707e8c576c3932bcdc8ded436, matching local tested bytes.
- Full production LLVM build, compatibility with prebuilt LLVM dependencies, final binary inspection, active CFI enforcement, generated Atto guest protection, Rust-hosted compiler and all other platforms: NOT_VERIFIED.

Required before a production protection claim: exact-head full compiler build and regression execution, compatible dependency/link configuration, independent final artifact and runtime enforcement evidence. Do not equate flag presence with active mitigation. No cross-domain native admission or change to unsafe semantics follows from this candidate.
