# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `fccae9103f3a30cc67d9c4de2b30a692cfc0fbe9`.
Pinned source tree: `dd982523f3a0f8e6b8c944f944fd5929587f6896`.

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
| `src/frontend/nominal.rs` | `e910847e841b3cc7c4416bb527840f575d6e3d4c` |
| `src/frontend/nominal_borrow_audit.rs` | `e14a97a4f1527a418340e773db9d05a6aaf26ce1` |
| `src/frontend/nominal_borrow_cells.rs` | `ca44ae5380d4bdde56e579ce3cab9b328e354067` |
| `src/frontend/nominal_http.rs` | `f1c4a7873c21b7a300171ef9c28a244c76cec0e0` |
| `src/frontend/nominal_nio.rs` | `0d05e858b2e4748f0f9d5d418b95cf164a09b397` |
| `src/frontend/nominal_cli.rs` | `21baa4ab03c184200905354a8e68911423e0acd6` |
| `src/frontend/nominal_actor.rs` | `30ddb31265f7c1251d3cb43924595cecdfdeca93` |
| `src/frontend/nominal_generics.rs` | `eda130314d2326b4ed02aab4258158d38b7aa948` |
| `src/frontend/nominal_mail.rs` | `4fa30f16b8c247e7593165381116354e27b214e1` |
| `src/frontend/nominal_migration.rs` | `e9139f39541054dd651d8824a99e260b5c11f35f` |
| `src/frontend/nominal_migration_test.rs` | `4bef957675fdb7c3db0f805874f7004e6e48e6f3` |
| `src/frontend/nominal_enum.rs` | `1c9ecce050285f01a216fab73c608ad4d1b028a8` |
| `src/frontend/nominal_error.rs` | `e5c5fe1c4c57f1f08d42e41b57911ed5597df145` |
| `src/frontend/nominal_targets.rs` | `6c01e4e1aaf48b78a9ca3a4c39fbb62380e4538e` |
| `src/frontend/nominal_stream.rs` | `4068b0c95f6eeb7bbfab2e04b2466e48782b6dee` |
| `src/frontend/nominal_coverage.rs` | `caf119623d7be1d55c3a77b252f010247dde57cc` |
| `src/frontend/nominal_inverted.rs` | `fbafefff866de7af2cb158e4447acaebfbfdac5c` |
| `src/frontend/nominal_columns.rs` | `76b1c6f5b7c779dbdd1e55e6636b286a63ea6a31` |
| `src/frontend/nominal_function.rs` | `2fc566843b4c639dc6bbdae12c3b6eac35b4389d` |
| `src/frontend/nominal_held.rs` | `1b1e3fa52c494ab2e871d16a0e68683f072962ae` |
| `src/frontend/nominal_alias.rs` | `f5b00e36dab1219e554f85df10891ec6646e5fd4` |
| `src/frontend/nominal_arrow.rs` | `090aa321686e1efb13c6b3d8fd4c23aabf927d62` |
| `src/frontend/nominal_double.rs` | `88858cf2e575c35801a527391f57677dda3a6750` |
| `src/frontend/nominal_thread.rs` | `6bfb9a45ba64402f120a03829fd7a6e13cba551d` |
| `src/frontend/nominal_inference.rs` | `8f50807fca06a80b07804fb695538fbb9d7a7554` |
| `src/frontend/nominal_namespace.rs` | `3789ce60ce1e7a09a3ca87f433f7e972ff8a18e7` |
| `src/frontend/nominal_export.rs` | `3034a4a4f3af2c4346146dd54830dd770a23bc56` |
| `src/frontend/nominal_interface.rs` | `ecde050e5b0a89cf1461eedd070eb5cb3ed51094` |
| `src/frontend/nominal_liveness.rs` | `f2137757e2befda520d8a4f7c6267699c6a99ca4` |
| `src/frontend/nominal_const.rs` | `c6e480d464fc0de4821bd8bcf2412b81fee3534a` |
| `src/frontend/nominal_pair.rs` | `9cc632361dd42dc2b68d5b49fe7dfff57248d30b` |
| `src/frontend/nominal_protocol.rs` | `8a02dd0e557f26d6106b1397cefc4f4ae3476985` |
| `src/frontend/nominal_messages.rs` | `dadbde387dddeeb53ccd55f620194ab3c27a31dd` |
| `src/frontend/nominal_extension.rs` | `4a05815649371b2ea31719b0a11a443d8d66ae87` |
| `src/frontend/nominal_names.rs` | `05a247a5712ce96af58f8e006a38adc3f9617a7d` |
| `src/frontend/nominal_messages_test.rs` | `649682ad84053bd3747518e277cc2972c08678d8` |
| `src/frontend/nominal_purity.rs` | `53aa3a0c7413081a2a54b8e63b07d7965745063a` |
| `src/frontend.rs` | `1b79e203ab9085164e447a3cd8aec01e1578e16f` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `425cd83ff75e3ece140d428dbc2ce6ee72f87e99` |
| `src/module_link.rs` | `822aa813aef31157010eaecbfbe76c440e677c2f` |
| `src/module_names.rs` | `bfae35029d024bc7a7e5b5afe81d72019230fdb0` |
| `src/shared_unit_table.rs` | `25bf6c5b5f7f5b6033b5c151d30f584175700bf9` |
| `src/import_statement.rs` | `224fdd0d3d86b6dab355c3fad0c3f5200e6912e9` |
| `src/main.rs` | `31097db9c7794f2670b04045b172273e86e154ee` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `8f7b0088fcce2ac05b0a3405db1eb48c67dcf2cf` |
| `stdlib/std/json_text_object.atto` | `e6c3ef61da8899b919d364d494e9bb70a10d84b2` |

The allocation String source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `dc3b21bf5d1e6feb30ef3a8c44f8d121f95d31889b2f75ff05da7e06b4856cf5`.

The JSON text object source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `516179782750b1966d66ec48f2fb07441a6537eb859a6c86dc24a3d060b3a731`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift fccae9103f3a30cc67d9c4de2b30a692cfc0fbe9 . --alloc-string-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f --json-text-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
