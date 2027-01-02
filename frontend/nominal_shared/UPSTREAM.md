# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `cc60a5e26d2aa377ce54448da2a66be9c8c8368d`.
Pinned source tree: `432b4c10d3cfc9dc0e41000123155d3d62abeedb`.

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
| `src/frontend/nominal.rs` | `92e336c0f013a82a46a049f48e4e42b5191d4c25` |
| `src/frontend/nominal_borrow_audit.rs` | `7b1d20563715bc95837db4833a114d8982b54167` |
| `src/frontend/nominal_borrow_cells.rs` | `a9f9f3645029ad6d14fba0f0951a863364c1926f` |
| `src/frontend/nominal_borrow_cleanup.rs` | `6e675f8efb83996cb866371db7083065ecfa3411` |
| `src/frontend/nominal_http.rs` | `f1c4a7873c21b7a300171ef9c28a244c76cec0e0` |
| `src/frontend/nominal_nio.rs` | `d2cfa21a6da3affec3c180d8070e4fa1fb8bc01b` |
| `src/frontend/nominal_cli.rs` | `abf4e444c0658e5406eaafc2bab67926768c51a2` |
| `src/frontend/nominal_actor.rs` | `edbad09fb6c81674f89b27622889ef6b29f3d1e8` |
| `src/frontend/nominal_generics.rs` | `2ea33ab959d2a953ee15792512d47e222b6a5941` |
| `src/frontend/nominal_mail.rs` | `1744866bf6a769ecaa14cb6a5e26b93fa2a3d1f4` |
| `src/frontend/nominal_migration.rs` | `925aef8aca2f13ad814e145f9e5c799d2f4a63eb` |
| `src/frontend/nominal_migration_test.rs` | `7219085bf8e97ddb96248571de4aec46d6c41d68` |
| `src/frontend/nominal_enum.rs` | `f03485a982161bdeeff4937f860220d770b9dfc5` |
| `src/frontend/nominal_error.rs` | `e1acc2718552249b603ef337158fc7cdf0630ad1` |
| `src/frontend/nominal_targets.rs` | `0b2d25a352da791d5f349796384e4fb49886a352` |
| `src/frontend/nominal_stream.rs` | `4068b0c95f6eeb7bbfab2e04b2466e48782b6dee` |
| `src/frontend/nominal_coverage.rs` | `261042d52265fb6335fdae26a43c99ae52e09779` |
| `src/frontend/nominal_inverted.rs` | `37b195076d6a24742b5e09e7aac366344a982040` |
| `src/frontend/nominal_columns.rs` | `7e02035b2031be400416560771e92d092982a198` |
| `src/frontend/nominal_function.rs` | `04bfda55cdcdfe7b09da0624e4c4ecc936d78f5e` |
| `src/frontend/nominal_held.rs` | `e808184221c6f017319e94d23541a7e1daa00c07` |
| `src/frontend/nominal_alias.rs` | `f5b00e36dab1219e554f85df10891ec6646e5fd4` |
| `src/frontend/nominal_arrow.rs` | `1a436752b30dc5d402ab2abfb78aa526d57c7184` |
| `src/frontend/nominal_double.rs` | `88858cf2e575c35801a527391f57677dda3a6750` |
| `src/frontend/nominal_thread.rs` | `06b6106818a20e28022c1bacbf98f479fa026f63` |
| `src/frontend/nominal_inference.rs` | `8cd3050c0b24c4875442a47efc6ed6587d4376e5` |
| `src/frontend/nominal_namespace.rs` | `3789ce60ce1e7a09a3ca87f433f7e972ff8a18e7` |
| `src/frontend/nominal_export.rs` | `3034a4a4f3af2c4346146dd54830dd770a23bc56` |
| `src/frontend/nominal_interface.rs` | `67e305bec158df60bc202950cd9bbdb0e9772989` |
| `src/frontend/nominal_liveness.rs` | `d6c58480fe9855b55fc1d7cc066508c18a4778f2` |
| `src/frontend/nominal_const.rs` | `9fed67a83b0bea4e0ed99a3eb3f6ee09527f52f1` |
| `src/frontend/nominal_pair.rs` | `9cc632361dd42dc2b68d5b49fe7dfff57248d30b` |
| `src/frontend/nominal_protocol.rs` | `8a02dd0e557f26d6106b1397cefc4f4ae3476985` |
| `src/frontend/nominal_messages.rs` | `dadbde387dddeeb53ccd55f620194ab3c27a31dd` |
| `src/frontend/nominal_extension.rs` | `4a05815649371b2ea31719b0a11a443d8d66ae87` |
| `src/frontend/nominal_names.rs` | `e759f32774a7fc57869e8e902abf726dd6ffd519` |
| `src/frontend/nominal_try.rs` | `dd2c423b33088eb7afd192ed171b5b073939db55` |
| `src/frontend/nominal_started.rs` | `d48262f8d04bb1a067d9c8883463f98cd7530b41` |
| `src/frontend/nominal_members.rs` | `0064e0d5f486f10d1cf6253d9e10b589b4ec742b` |
| `src/frontend/nominal_waiting.rs` | `d5f06c38660e15cfdad76dc28b82cf57b891bb41` |
| `src/frontend/nominal_waits.rs` | `a3c519abc44139e4a1136d7f8a2776066401b3c7` |
| `src/frontend/nominal_messages_test.rs` | `649682ad84053bd3747518e277cc2972c08678d8` |
| `src/frontend/nominal_purity.rs` | `164a577269f9dc7c914f33589a3299cce4f88537` |
| `src/frontend.rs` | `ae9f0044b1e4f1b86ae342c32ac7fc20ada03fdf` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `425cd83ff75e3ece140d428dbc2ce6ee72f87e99` |
| `src/event_sourced_calls.rs` | `6260cbf26d6b907ebbd8caf1de46c621650e52ea` |
| `src/module_link.rs` | `18c45b737f0a12c1166465637c7e21509b6250c7` |
| `src/index_nominal_v1.rs` | `9eefdf01814017b0697bcf807a1e1bdb24aebabc` |
| `src/index_declarations_v1.rs` | `3e2ec646105d5ac36a1cf256e0948b5ae2c82856` |
| `src/sha256.rs` | `4d47880390f0664ce99071d4db1e6d75fb6e3c0c` |
| `src/module_names.rs` | `bfae35029d024bc7a7e5b5afe81d72019230fdb0` |
| `src/shared_unit_table.rs` | `25bf6c5b5f7f5b6033b5c151d30f584175700bf9` |
| `src/import_statement.rs` | `224fdd0d3d86b6dab355c3fad0c3f5200e6912e9` |
| `src/main.rs` | `aafbacb8d78e0d9be787d41a337b1446804a5260` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `8f7b0088fcce2ac05b0a3405db1eb48c67dcf2cf` |
| `stdlib/std/json_text_object.atto` | `e6c3ef61da8899b919d364d494e9bb70a10d84b2` |

The allocation String source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `dc3b21bf5d1e6feb30ef3a8c44f8d121f95d31889b2f75ff05da7e06b4856cf5`.

The JSON text object source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `516179782750b1966d66ec48f2fb07441a6537eb859a6c86dc24a3d060b3a731`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift cc60a5e26d2aa377ce54448da2a66be9c8c8368d . --alloc-string-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f --json-text-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
