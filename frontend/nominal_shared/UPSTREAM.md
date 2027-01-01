# Source frontend provenance

Source repository: `atto-lang/atto-source.cranelift` (authorized local Git checkout).
Pinned source commit: `94d08c8567b0c97a91a52b13bf46e74a0c78da74`.
Pinned source tree: `8da3907e7c3ff949a5546446525ee5fa60e979c7`.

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
| `src/frontend/nominal.rs` | `9d8ba734487578745e7af89e6a2359aaba651df8` |
| `src/frontend/nominal_borrow_audit.rs` | `71dc949d3653177cde0bbc374d1c469d4d4dd64a` |
| `src/frontend/nominal_http.rs` | `88b50f3581cbe6b8d713d41c87d560de0c82d55c` |
| `src/frontend/nominal_nio.rs` | `b9a88e22aa78220dca437ea23bcd53a2093db8d7` |
| `src/frontend/nominal_cli.rs` | `0b408ec6e94c725ffc861a83a340701a3d8c8ded` |
| `src/frontend/nominal_actor.rs` | `82e05ddf1056656b9d1f8b1711a056d587fd872d` |
| `src/frontend/nominal_generics.rs` | `4b872cae591235ef8388115c2c6f9426b3163809` |
| `src/frontend/nominal_mail.rs` | `6c7a6cede9da4de2896fe49eb55a50d403df3ff6` |
| `src/frontend/nominal_migration.rs` | `d190a55c9bfcebf8509df824d5eec92e6f3b93f0` |
| `src/frontend/nominal_migration_test.rs` | `0b8ceace31c63ab1f14284f1552c8b0ce9e557b1` |
| `src/frontend/nominal_enum.rs` | `0e334fced3729454760db3ec3ac97c5ae5174dd4` |
| `src/frontend/nominal_targets.rs` | `e982a5c526a10d7a1d8448b4ba56608ec21281eb` |
| `src/frontend/nominal_stream.rs` | `0d6b2fc6edb149fc8d31e1e268cbd619207e8596` |
| `src/frontend/nominal_coverage.rs` | `fa73cbe2f935cf0c58cd249b7202a04be2d6151a` |
| `src/frontend/nominal_inverted.rs` | `58cb2ca9ae44cb44858be1c73923e11a785ba025` |
| `src/frontend/nominal_columns.rs` | `9d335dd61d336480820614373caa67f13085be2c` |
| `src/frontend/nominal_function.rs` | `fb4e2016fe8fc6ec2a8cc73a18d2dd0c73d03e60` |
| `src/frontend/nominal_held.rs` | `e6f781fa4e92ee5835998eff8dc1709f495efa27` |
| `src/frontend/nominal_alias.rs` | `00a243aa90e01024d1405ba2a1631f06b4457661` |
| `src/frontend/nominal_purity.rs` | `bfe84564e06a55066f6be80f93190417b3dd9afb` |
| `src/frontend.rs` | `2f768bcb05b620face5fe096f8a702341af5c52d` |
| `src/quoted_source.rs` | `b98689d7cf5e4a7c55c3cb65b7fe98642640bbbe` |
| `src/functional_pipelines_core.rs` | `63214f1d9909511da767cc6704eb124f7d0a7400` |
| `src/module_link.rs` | `bfccd8a3e3e3c0dbfa7e5249abe1eba9b477ee78` |
| `src/module_names.rs` | `2fe65986574be8fac7de8f8a3421b12702b7e256` |
| `src/main.rs` | `bf6177806273ffa02761013728df0af149842f72` |
| `stdlib/core/budget_growth_v2.atto` | `c42b30cbd7c417a27d9aa95941c9a27e3a7e1a87` |
| `stdlib/core/html_text_width_v1.atto` | `9ca030338f9d1010929fddab60a0c927a11c7784` |
| `stdlib/core/utf8_width_v1.atto` | `32d92d04bc6b59f690e1852cfb8a58c9c8003472` |
| `stdlib/alloc/string.atto` | `e901c2ed5e21a5b0a3a0b591df3c2cf2a78b1acc` |
| `stdlib/std/json_text_object.atto` | `099efad36e53995887f1a1d95acc2e900b4351c5` |

The allocation String source matches atto-common-source `5eea9d7378d4d8d05a06d4413060a72c02e872f4`, SHA-256 `d195cf2965d8170206b0aa400a6a50fbc53d1dd9e4da16c8739f432aab9dae47`.

The JSON text object source matches atto-common-source `5eea9d7378d4d8d05a06d4413060a72c02e872f4`, SHA-256 `e7a64d0e2f6acce55df7e35a19a569ee7711e408a0811e5b89517e6d381f5fee`.

After synchronizing the root shared-library lock, reproducibly refresh using an authorized local source checkout:

    python3 tools/sync_from_cranelift.py /path/to/atto-source.cranelift 94d08c8567b0c97a91a52b13bf46e74a0c78da74 . --alloc-string-source 5eea9d7378d4d8d05a06d4413060a72c02e872f4 --json-text-source 5eea9d7378d4d8d05a06d4413060a72c02e872f4

Use the standalone Cargo manifest for graph and linker tests. This check does not assert that a backend emitted or executed native code.
