# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `75e8fca0be05b06d208e06f193cd054666c0f744`.
Pinned source tree: `396411ea6c9f6ace5f3060241feeddce22770708`.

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
| `src/frontend/nominal.rs` | `e6ff10981983eb0b872c0ffd20f6460489a50bd6` |
| `src/frontend/nominal_borrow_audit.rs` | `82eee46e255935155f7bff3b3d17d65a6d0dcc70` |
| `src/frontend/nominal_borrow_cells.rs` | `a9f9f3645029ad6d14fba0f0951a863364c1926f` |
| `src/frontend/nominal_borrow_cleanup.rs` | `6e675f8efb83996cb866371db7083065ecfa3411` |
| `src/frontend/nominal_http.rs` | `f1c4a7873c21b7a300171ef9c28a244c76cec0e0` |
| `src/frontend/nominal_nio.rs` | `d2cfa21a6da3affec3c180d8070e4fa1fb8bc01b` |
| `src/frontend/nominal_cli.rs` | `a28696943343b02906082957f285c8c031c7e567` |
| `src/frontend/nominal_actor.rs` | `edbad09fb6c81674f89b27622889ef6b29f3d1e8` |
| `src/frontend/nominal_generics.rs` | `b5752a1bd42c34d93cda55b98a8eb5910d763f4a` |
| `src/frontend/nominal_mail.rs` | `9ac77520656de06c92c0fe3b738e4c7af2caeea1` |
| `src/frontend/nominal_migration.rs` | `e9139f39541054dd651d8824a99e260b5c11f35f` |
| `src/frontend/nominal_migration_test.rs` | `4bef957675fdb7c3db0f805874f7004e6e48e6f3` |
| `src/frontend/nominal_enum.rs` | `9238645d739e1aba5d0c81fad4a065c951ba8029` |
| `src/frontend/nominal_error.rs` | `a19499b377bcb34de557f89e7820d286a20f4e26` |
| `src/frontend/nominal_targets.rs` | `7889f5c35b67b567dd8e18b08130f87e7c246a91` |
| `src/frontend/nominal_stream.rs` | `4068b0c95f6eeb7bbfab2e04b2466e48782b6dee` |
| `src/frontend/nominal_coverage.rs` | `54ddd0cde73a53b6126073b3f29e4bf25480e3e0` |
| `src/frontend/nominal_inverted.rs` | `fbafefff866de7af2cb158e4447acaebfbfdac5c` |
| `src/frontend/nominal_columns.rs` | `76b1c6f5b7c779dbdd1e55e6636b286a63ea6a31` |
| `src/frontend/nominal_function.rs` | `7b5b6d4b10b2ac7dfa0cc5c7073da95ab5fff01e` |
| `src/frontend/nominal_held.rs` | `57490fbbe35403c968dfe07700731423e2d6d4da` |
| `src/frontend/nominal_alias.rs` | `f5b00e36dab1219e554f85df10891ec6646e5fd4` |
| `src/frontend/nominal_arrow.rs` | `c12372cfb412cd06516768898ecc2e271d8633f7` |
| `src/frontend/nominal_double.rs` | `88858cf2e575c35801a527391f57677dda3a6750` |
| `src/frontend/nominal_thread.rs` | `06b6106818a20e28022c1bacbf98f479fa026f63` |
| `src/frontend/nominal_inference.rs` | `a93bc8b80b5d7ea038c3f41c80fc32edb2104487` |
| `src/frontend/nominal_namespace.rs` | `3789ce60ce1e7a09a3ca87f433f7e972ff8a18e7` |
| `src/frontend/nominal_export.rs` | `3034a4a4f3af2c4346146dd54830dd770a23bc56` |
| `src/frontend/nominal_interface.rs` | `e948b9e466d35ab54f8abfa06674a277fca10f36` |
| `src/frontend/nominal_liveness.rs` | `2ca32d8f7ac5ac389b6c541dc748be75e39e5494` |
| `src/frontend/nominal_const.rs` | `9fed67a83b0bea4e0ed99a3eb3f6ee09527f52f1` |
| `src/frontend/nominal_pair.rs` | `9cc632361dd42dc2b68d5b49fe7dfff57248d30b` |
| `src/frontend/nominal_protocol.rs` | `8a02dd0e557f26d6106b1397cefc4f4ae3476985` |
| `src/frontend/nominal_messages.rs` | `dadbde387dddeeb53ccd55f620194ab3c27a31dd` |
| `src/frontend/nominal_extension.rs` | `4a05815649371b2ea31719b0a11a443d8d66ae87` |
| `src/frontend/nominal_names.rs` | `f730d3690fa53448b2f60f34731c3ea70ff76f82` |
| `src/frontend/nominal_try.rs` | `dd2c423b33088eb7afd192ed171b5b073939db55` |
| `src/frontend/nominal_started.rs` | `689432adcb408ef8f49bc4c494a8aa2491f4ada6` |
| `src/frontend/nominal_messages_test.rs` | `649682ad84053bd3747518e277cc2972c08678d8` |
| `src/frontend/nominal_purity.rs` | `ad2063b391e69ad9ce143b70fec71b3ba8f0bc0d` |
| `src/frontend.rs` | `1b79e203ab9085164e447a3cd8aec01e1578e16f` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `425cd83ff75e3ece140d428dbc2ce6ee72f87e99` |
| `src/event_sourced_calls.rs` | `6260cbf26d6b907ebbd8caf1de46c621650e52ea` |
| `src/module_link.rs` | `18c45b737f0a12c1166465637c7e21509b6250c7` |
| `src/module_link.rs` | `822aa813aef31157010eaecbfbe76c440e677c2f` |
| `src/index_nominal_v1.rs` | `8d0fdcd028477ebdb0a3e439f8327b16233cec15` |
| `src/index_declarations_v1.rs` | `3e2ec646105d5ac36a1cf256e0948b5ae2c82856` |
| `src/sha256.rs` | `4d47880390f0664ce99071d4db1e6d75fb6e3c0c` |
| `src/module_names.rs` | `bfae35029d024bc7a7e5b5afe81d72019230fdb0` |
| `src/shared_unit_table.rs` | `25bf6c5b5f7f5b6033b5c151d30f584175700bf9` |
| `src/import_statement.rs` | `224fdd0d3d86b6dab355c3fad0c3f5200e6912e9` |
| `src/main.rs` | `727b7146c16b382a2909e5a1bcff777052c7189e` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `8f7b0088fcce2ac05b0a3405db1eb48c67dcf2cf` |
| `stdlib/std/json_text_object.atto` | `e6c3ef61da8899b919d364d494e9bb70a10d84b2` |

The allocation String source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `dc3b21bf5d1e6feb30ef3a8c44f8d121f95d31889b2f75ff05da7e06b4856cf5`.

The JSON text object source matches atto-common-source `3b237f16d97e8b1c50db8bc9112689a3b8f62c6f`, SHA-256 `516179782750b1966d66ec48f2fb07441a6537eb859a6c86dc24a3d060b3a731`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift 75e8fca0be05b06d208e06f193cd054666c0f744 . --alloc-string-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f --json-text-source 3b237f16d97e8b1c50db8bc9112689a3b8f62c6f

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
