# SQLite native host v1 (candidate)

Opt-in CMake host library and test, using public atto-db #45 at `72a78b82f57f25788572b9ed740622c277ff281b`. Canonical C++ wrapper and test are byte-identical to the provider. Default compiler build unchanged. Host caller authorizes path/owner, serializes calls, authenticates the receipt and drains the transport before destruction. The legacy trusted finish is not a network authentication boundary. No guest lowering, LLVM AOT, network or scheduler claim. See atto-common-source #289 and Rust #1630. CI tests the pinned host profile with real SQLite.
