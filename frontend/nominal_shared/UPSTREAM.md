# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `5a058db95c73603f9adcdd04a457176fa81b6be5`.
Pinned source tree: `d41e35698104a2f6561b518b9d1b465cba9e7896`.
Pinned source commit: `1bc27e2968a1ebc15e2c4707c5256fcd8e09fe96`.
Pinned source tree: `68e7a6f0bcfd18fb240c98193d435bd9fa8d6e5e`.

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
| `src/frontend/nominal.rs` | `e0d4def66553ad4f7f777bf479a45c77623303e5` |
| `src/frontend/nominal_borrow_audit.rs` | `6da26fcf79721b39918fd90a95ab4478ea32ff09` |
| `src/frontend/nominal_http.rs` | `e2513554ab8cf31f410badf16a058cebd26dd1d0` |
| `src/frontend/nominal_nio.rs` | `9a447ed1c12a15771b495e1486917ff234da6aa3` |
| `src/frontend/nominal_cli.rs` | `7e70c09a25d485c3b3d9a8838dbbef4493296037` |
| `src/frontend/nominal_actor.rs` | `e2fcce8200568d63ec36c0610bd517039f466974` |
| `src/frontend/nominal_generics.rs` | `c66d733245f7040b1f0854fa91797f071b6cd374` |
| `src/frontend/nominal_mail.rs` | `d70003233871a94f25060a5c35296164403faf57` |
| `src/frontend/nominal_migration.rs` | `793676825ad1684ad0c9e09914cc1110dfb13fde` |
| `src/frontend/nominal_migration_test.rs` | `b89a9bf6cffd577e2cef15832a6c70503ebb0c86` |
| `src/frontend/nominal_enum.rs` | `47015c0cfc2980c11b411c7c85ad610765f045be` |
| `src/frontend/nominal.rs` | `7541d64081764a76d6d18a25e48a8b5e4979646a` |
| `src/frontend/nominal_borrow_audit.rs` | `da067a47202e3fc14ff7744569e132bc99ff6df1` |
| `src/frontend/nominal_http.rs` | `e2513554ab8cf31f410badf16a058cebd26dd1d0` |
| `src/frontend/nominal_nio.rs` | `9a447ed1c12a15771b495e1486917ff234da6aa3` |
| `src/frontend/nominal_cli.rs` | `7e70c09a25d485c3b3d9a8838dbbef4493296037` |
| `src/frontend/nominal_actor.rs` | `9e657b447116bee3999c3c776d340d1adf053b4f` |
| `src/frontend/nominal_generics.rs` | `c66d733245f7040b1f0854fa91797f071b6cd374` |
| `src/frontend/nominal_mail.rs` | `06f78e91b2c07e1306fd2faec16e29cafca77f35` |
| `src/frontend/nominal_migration.rs` | `793676825ad1684ad0c9e09914cc1110dfb13fde` |
| `src/frontend/nominal_migration_test.rs` | `b89a9bf6cffd577e2cef15832a6c70503ebb0c86` |
| `src/frontend/nominal_enum.rs` | `de02c085e7e8443385163cb1e8c3fb89a0929095` |
| `src/frontend/nominal_error.rs` | `e91997fc1787cdca99679faecac0fb751726f7ba` |
| `src/frontend/nominal_targets.rs` | `13b14fddc289e5fb4d540f61539fa757ac9448fe` |
| `src/frontend/nominal_stream.rs` | `4068b0c95f6eeb7bbfab2e04b2466e48782b6dee` |
| `src/frontend/nominal_coverage.rs` | `62d1cda8d88faa14eb05188038f0bdf46c70ba93` |
| `src/frontend/nominal_inverted.rs` | `efb40ea748bcb9a77d0bd96744b20fd8c56699c2` |
| `src/frontend/nominal_columns.rs` | `b77b5d350344557143ba3cc988ac915e25df3f1b` |
| `src/frontend/nominal_function.rs` | `0747d9cc8f4ae0df7876370ce78eb42ae46f2f9a` |
| `src/frontend/nominal_held.rs` | `5dd5b1dca212a204fa8490cb393821cba06d3b0d` |
| `src/frontend/nominal_alias.rs` | `ed9c631667d2e4df96cec196b2fdf11d56b17a65` |
| `src/frontend/nominal_arrow.rs` | `1fe574a31577ec3fef5535a07f5a20e9225bb7c2` |
| `src/frontend/nominal_double.rs` | `88858cf2e575c35801a527391f57677dda3a6750` |
| `src/frontend/nominal_thread.rs` | `6bfb9a45ba64402f120a03829fd7a6e13cba551d` |
| `src/frontend/nominal_inference.rs` | `2b2f040e3ff145e424672a68520414a0f7e73410` |
| `src/frontend/nominal_namespace.rs` | `7d6b1ce5f3cfa72b2da48b75db3eed769cfbb585` |
| `src/frontend/nominal_export.rs` | `ef725249d511f7e35f7f790607f59ec76346eecb` |
| `src/frontend/nominal_interface.rs` | `a30464874f14c1a8fcdb68e0fc3cd3f74773a691` |
| `src/frontend/nominal_liveness.rs` | `2853dd661e0bcdbf8cda5dca5d5fc09426a332d5` |
| `src/frontend/nominal_const.rs` | `78d2d710b01dedcec257c7c23f388f2d67684df8` |
| `src/frontend/nominal_pair.rs` | `9cc632361dd42dc2b68d5b49fe7dfff57248d30b` |
| `src/frontend/nominal_protocol.rs` | `8978e3fc3179513887c31c289b22c6e73a8d126a` |
| `src/frontend/nominal_messages.rs` | `cd5b5d91045c0b43e5161263ef0a9f65ffdbb054` |
| `src/frontend/nominal_messages_test.rs` | `737b4f0785e6e73d35b53f73d32ac7ffc638867a` |
| `src/frontend/nominal_purity.rs` | `3dc004dc13c49a8790739ded0eb6db7a293deb57` |
| `src/frontend/nominal_purity.rs` | `ec21b69b43db566f16b9534253b7a382f926bf5d` |
| `src/frontend.rs` | `83fe77be0eb96a8c29225eb41bdd4efd5d2173c5` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `425cd83ff75e3ece140d428dbc2ce6ee72f87e99` |
| `src/module_link.rs` | `a1a588dacc29d54d834eb5d7b0b6ce56d707642b` |
| `src/module_names.rs` | `9bb49f4f7ffeffce11a7725916f9603f8e7718e8` |
| `src/shared_unit_table.rs` | `25bf6c5b5f7f5b6033b5c151d30f584175700bf9` |
| `src/import_statement.rs` | `224fdd0d3d86b6dab355c3fad0c3f5200e6912e9` |
| `src/main.rs` | `737677b5ce97c8532ca140f2a18bd49f08b234bb` |
| `src/main.rs` | `d5651040d3ed35844e65b6cc9dd23b3caae74fb2` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `8f7b0088fcce2ac05b0a3405db1eb48c67dcf2cf` |
| `stdlib/std/json_text_object.atto` | `e6c3ef61da8899b919d364d494e9bb70a10d84b2` |

`src/frontend/nominal_messages.rs` and its test are newer than the pin. They are those of
`ee39c6ff` and `eb5f55a5`, with public visibility and another path to one fixture.

The allocation String source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `dc3b21bf5d1e6feb30ef3a8c44f8d121f95d31889b2f75ff05da7e06b4856cf5`.

The JSON text object source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `516179782750b1966d66ec48f2fb07441a6537eb859a6c86dc24a3d060b3a731`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift 5a058db95c73603f9adcdd04a457176fa81b6be5 . --alloc-string-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f --json-text-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f
    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift 1bc27e2968a1ebc15e2c4707c5256fcd8e09fe96 . --alloc-string-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f --json-text-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
