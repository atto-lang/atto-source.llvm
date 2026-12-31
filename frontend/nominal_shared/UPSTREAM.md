# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `98eb2b9b4100349655b0a466190243dcb866b292`.
Pinned source tree: `a92fcefdac669f96051f61f5963c97e36f30ab6c`.

This source-only crate carries the checked nominal AST, type and ownership graph,
HTTP capability declarations, and validated source package graph resolver.
The LLVM backend has independent LLVM code generation and native runtime
lowering; this crate imports no Cranelift code generator, object writer, or JIT.

Changes from the pinned sources are limited to public visibility for the typed
frontend interface, extraction of the required lexer/source graph definitions,
removal of scalar backend-only linkage entry points, and provision of
`parse_file(&Path)` using the original bounded/no-follow reader and full
source Unicode control admission. Compiler-owned library source bytes are
verified against the pinned frontend and embedded from the canonical root
standard library tracked in `vendor/atto-stdlib/lock.json`.

| Upstream path | Git blob |
| --- | --- |
| `src/frontend/nominal.rs` | `e6478a64b71d3e3db848cb3368b84f4572a785ce` |
| `src/frontend/nominal_borrow_audit.rs` | `71dc949d3653177cde0bbc374d1c469d4d4dd64a` |
| `src/frontend/nominal_http.rs` | `2aeb6836458aa7c207bf06beb185b7ec4941895e` |
| `src/frontend/nominal_nio.rs` | `ca7f0fac71c3ddc9318b079e11536dd4a342bb47` |
| `src/frontend/nominal_cli.rs` | `04843e1715652542a564603c4e2d55b027c4b4ad` |
| `src/frontend/nominal_actor.rs` | `270bb844ebab6d021b5b2c531ad59fa022b6f31d` |
| `src/frontend/nominal_stream.rs` | `580b84bfe55223df812f8e114a64f0f9c78ce02d` |
| `src/frontend/nominal_purity.rs` | `c814222a42bd78753a068e1ad6cd7ce9ab05d5fa` |
| `src/frontend.rs` | `a7b25fdd7cc52d320a24ee6edaced1f06d6c0606` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `b9b78cbc9904a683d96200348b605a44a37f2f6b` |
| `src/module_link.rs` | `0c6408912e1818b422cd8aa1c895cf5b55a41e83` |
| `src/main.rs` | `814f8a4b55159d645b734d37995caff34be365ff` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `e901c2ed5e21a5b0a3a0b591df3c2cf2a78b1acc` |
| `stdlib/std/json_text_object.atto` | `9f3a880a6f019bf52c96bd995a675db6fdc5556e` |

The allocation String source matches atto-common-source `5848329e3954efc2d05f255d48926325b22fe1a2`, SHA-256 `d195cf2965d8170206b0aa400a6a50fbc53d1dd9e4da16c8739f432aab9dae47`.

The JSON text object source matches atto-common-source `fe680e4707acaea61ef9e2a6c487c55782dda3b1`, SHA-256 `9af2e99122c6957aa5b183d54df68c852b1c01e55ad1437043219e2480d2e780`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift 98eb2b9b4100349655b0a466190243dcb866b292 . --alloc-string-source 5848329e3954efc2d05f255d48926325b22fe1a2 --json-text-source fe680e4707acaea61ef9e2a6c487c55782dda3b1

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
