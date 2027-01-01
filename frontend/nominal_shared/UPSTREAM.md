# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `259894674973c37cd4009ce8282cc91826584d2a`.
Pinned source tree: `063e4592b5986e015429d66f859dea9c510a5c2d`.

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
| `src/frontend/nominal.rs` | `df52099616e8e8b7bbb1cb94cbdd15b4d2aac818` |
| `src/frontend/nominal_borrow_audit.rs` | `0b45d29e9d94857c0d2cf4f084674d30aad56c0a` |
| `src/frontend/nominal_http.rs` | `e2513554ab8cf31f410badf16a058cebd26dd1d0` |
| `src/frontend/nominal_nio.rs` | `d54773f8114c6c1910bb6f57a36763ae15751199` |
| `src/frontend/nominal_cli.rs` | `4d227db79899baa93bb1b4049843a9aeac105cd8` |
| `src/frontend/nominal_actor.rs` | `f4aeb3a8e951ceb7fe5d2c1df0a2c4f3db45b963` |
| `src/frontend/nominal_generics.rs` | `2235f3f6e6b8601bc758bf4a010ce01d47fa6e59` |
| `src/frontend/nominal_mail.rs` | `316aa4558839400f1d4a7c2e4014e40102f04784` |
| `src/frontend/nominal_migration.rs` | `a786c3c4295bcc94ccede6e0bbca85eb428a9be8` |
| `src/frontend/nominal_migration_test.rs` | `b89a9bf6cffd577e2cef15832a6c70503ebb0c86` |
| `src/frontend/nominal_enum.rs` | `07610480be32b9cd65c5b1001ac4debf9a5a6be0` |
| `src/frontend/nominal_error.rs` | `9c4aec25cb87e9a28a0b0d36e9f05e7e34f654c1` |
| `src/frontend/nominal_targets.rs` | `c6021c44f3e626b9b67489feebfe15cf6e3acb10` |
| `src/frontend/nominal_stream.rs` | `4068b0c95f6eeb7bbfab2e04b2466e48782b6dee` |
| `src/frontend/nominal_coverage.rs` | `382c94ba85dd3bb19efc9f2afbd7a37fd19ffeec` |
| `src/frontend/nominal_inverted.rs` | `efb40ea748bcb9a77d0bd96744b20fd8c56699c2` |
| `src/frontend/nominal_columns.rs` | `b77b5d350344557143ba3cc988ac915e25df3f1b` |
| `src/frontend/nominal_function.rs` | `32e1362a786b2fd01fd6f18c43954b8abfad7b25` |
| `src/frontend/nominal_held.rs` | `5dd5b1dca212a204fa8490cb393821cba06d3b0d` |
| `src/frontend/nominal_alias.rs` | `ed9c631667d2e4df96cec196b2fdf11d56b17a65` |
| `src/frontend/nominal_arrow.rs` | `3c287c4bbf477732e69704e1a4aceb1aba1703a1` |
| `src/frontend/nominal_double.rs` | `88858cf2e575c35801a527391f57677dda3a6750` |
| `src/frontend/nominal_thread.rs` | `19ef55af54f5e9fc0b598aa26eb3d08b22348523` |
| `src/frontend/nominal_inference.rs` | `94a5085494739c96098a98d00bee047cdab8d13d` |
| `src/frontend/nominal_namespace.rs` | `7d6b1ce5f3cfa72b2da48b75db3eed769cfbb585` |
| `src/frontend/nominal_export.rs` | `ef725249d511f7e35f7f790607f59ec76346eecb` |
| `src/frontend/nominal_interface.rs` | `a30464874f14c1a8fcdb68e0fc3cd3f74773a691` |
| `src/frontend/nominal_liveness.rs` | `39c5ba0d72c10df864ac669d6761291b29253dc1` |
| `src/frontend/nominal_const.rs` | `78d2d710b01dedcec257c7c23f388f2d67684df8` |
| `src/frontend/nominal_purity.rs` | `58a29fe69a43d0d3f4ae473e4dae97d7d5e64441` |
| `src/frontend.rs` | `83fe77be0eb96a8c29225eb41bdd4efd5d2173c5` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `425cd83ff75e3ece140d428dbc2ce6ee72f87e99` |
| `src/module_link.rs` | `f3d4ad619dbca303abc8b148c6d7deb168745dcb` |
| `src/module_names.rs` | `9bb49f4f7ffeffce11a7725916f9603f8e7718e8` |
| `src/shared_unit_table.rs` | `25bf6c5b5f7f5b6033b5c151d30f584175700bf9` |
| `src/import_statement.rs` | `224fdd0d3d86b6dab355c3fad0c3f5200e6912e9` |
| `src/main.rs` | `fa370ac8100f073249e20b6ffcc295a2cb868546` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `8f7b0088fcce2ac05b0a3405db1eb48c67dcf2cf` |
| `stdlib/std/json_text_object.atto` | `e6c3ef61da8899b919d364d494e9bb70a10d84b2` |

The allocation String source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `dc3b21bf5d1e6feb30ef3a8c44f8d121f95d31889b2f75ff05da7e06b4856cf5`.

The JSON text object source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `516179782750b1966d66ec48f2fb07441a6537eb859a6c86dc24a3d060b3a731`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift 259894674973c37cd4009ce8282cc91826584d2a . --alloc-string-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f --json-text-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
