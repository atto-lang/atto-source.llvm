#!/usr/bin/env bash
# Frozen legacy Rust browser-to-Wasm compiler snapshot: NO new frontend.
# Canonical Rust compiler ownership is atto-lang/atto-source.rs.
# Temporary migration guard until the Rust LLVM adapter is validated at #468
# and this directory is removed from the native LLVM repository.
set -euo pipefail
cd "$(dirname "$0")/.."
expected_count=81
# The legacy snapshot must be an exact tracked-only subtree. A worker-local
# ignored/untracked parser file is not in the pinned 16-blob Git tree and
# must never be an implicit input to the Rust compiler build.
if [[ -n "$(git ls-files --others --exclude-standard -- frontend)" ||
      -n "$(git ls-files --others --ignored --exclude-standard -- frontend)" ]]; then
  echo "FROZEN_FRONTEND_MISMATCH: untracked/ignored frontend source shadow" >&2
  exit 1
fi
mapfile -t tracked < <(git ls-files -- frontend)
if (( ${#tracked[@]} != expected_count )); then
  echo "FROZEN_FRONTEND_MISMATCH: expected ${expected_count} tracked files, found ${#tracked[@]}" >&2
  exit 1
fi
while read -r expected_sha path; do
  [[ "$expected_sha" =~ ^[0-9a-f]{40}$ ]] || exit 1
  if [[ ! -f "$path" || -L "$path" ]]; then
    echo "FROZEN_FRONTEND_MISMATCH: missing/nonregular $path" >&2
    exit 1
  fi
  if [[ "$(git ls-files --stage -- "$path" | cut -f1 | cut -d' ' -f1)" != "100644" ]]; then
    echo "FROZEN_FRONTEND_MISMATCH: unexpected mode $path" >&2
    exit 1
  fi
  actual_sha=$(git hash-object -- "$path")
  if [[ "$actual_sha" != "$expected_sha" ]]; then
    echo "FROZEN_FRONTEND_MISMATCH: source copy drift $path" >&2
    exit 1
  fi
done <<'PINNED_FRONTEND_BLOBS'
387853d3838d48e0c89d77fbecfcd41d53fbd4ca frontend/Cargo.lock
7bcb27474e87c1f05d6f96acf8a6a6c75ac4bcef frontend/Cargo.toml
8519ad9020e44d229ef73ad525e417a085f66972 frontend/STRUCT_VALUE_DONOR_1020.md
defb61e7bdade5eeec0eb05aed59ed99ff3d0fcc frontend/STRUCT_VALUE_RECONCILIATION.md
29d8af03f1f226811f42e86cdea4ccfda8a66ff5 frontend/examples/nominal_enum_local_dispatch_v1.rs
b8bc50692d8a609ec19c340226d7c339a73630e2 frontend/src/actor_send_effect_graph.rs
fad1fa3ee25d83dbe67c6e535173b037cc08d88e frontend/src/architecture_metadata_v1.rs
5a0839581d4d97d680f1d8180ae7d37e464f34fd frontend/src/array_slot_guest.rs
188c00a0e66c0cf9a64813088dac183f0bc6e8fe frontend/src/ast.rs
6d5c93a14980ccd8a1b02c0298b354751a7e84ce frontend/src/bin/attoc.rs
18faee58d9ca58fc92388250b4e83a09a9e4d08a frontend/src/call_presence_v2.rs
6401abbf9a3d13b148d2aa17d87a3b4554a8ff69 frontend/src/check.rs
58248b23c28486a220f501f5826b59f3edf88499 frontend/src/check/generator_lower.rs
c568ea9cb79f6f6f05ea722440f7ac2a9cdeeb4f frontend/src/check/generator_lower/liveness.rs
e7db3a27fe8c2ea3925f979f847d12f929701d8b frontend/src/constructor_delegation_rank.rs
2a7ed70ba474c3c27efdc16bc97fd6ca043ca854 frontend/src/contextual_ir.rs
89631ff52ec9c5c5cf5da01cf277331f9c99378a frontend/src/contextual_specialization.rs
795cc8081d978a3ae3579627bd2b0a2177b377c3 frontend/src/diag.rs
c092fd769e85daef8577d22bd04db3aa684aa63f frontend/src/directed_pipe.rs
f223acff454541b1a08e1968ab0f07a4a516910b frontend/src/generator_cfg.rs
28e20b83c50f3c8926930ec34b567b699371a377 frontend/src/generator_frame.rs
6ef3789634f33e48853a9fccd434e2af083459af frontend/src/lexer.rs
811e5165521f21a74e637f025fb1ce3643377f78 frontend/src/lib.rs
774003f4982249952886fc8090b9f0e399dd7ae0 frontend/src/native_scalar_c.rs
01cd6ce6180f272880f60fc8ed8898cee4eb8974 frontend/src/nominal_enum_local_dispatch_v1.rs
ae3099c378b5873aa4d82f566ea56bafe9ad85f3 frontend/src/parser.rs
e19487941567f2d3414b0ea86a6293fb4c4da973 frontend/src/physical_layout.rs
8ef670f614f6cdabc65fa5c5ee38ffac63a2cbfa frontend/src/physical_placement.rs
029b51ca8d1b253088a4b1d00d4b5a4ce0556d96 frontend/src/runtime_parking_effects.rs
7d743b65c8b4d3e7c7364ce27baef68405542fda frontend/src/struct_value_guest.rs
f37458a17498f10afe8d94c751c43e9101a0ab2a frontend/src/target_syntax.rs
c1add4a7933fbe9a0ca835386aad422ca7fb9a2b frontend/src/target_typed.rs
8e4b3e635b3fb48321dbe9d5dd63499877857ef8 frontend/src/wasm.rs
bbf30945334f11904783f438343e989e78e08e75 frontend/src/wasm/generator_runtime.rs
9127359f8df534ceeae32b41b6caba474a3659fa frontend/tests/actor_state_attachment.rs
bc215256a830c873edc714421bac6c71c462fe25 frontend/tests/architecture_metadata_v1.rs
80ba8cf2537ad4a059bc18a2885610df05449aac frontend/tests/bare_invocation_root_v1.rs
2d03d745bf3ba223d74361357400f9dab4960f9d frontend/tests/braced_if_delimiters.rs
90eff25b3a8e35e57d334ab785a924609ada4399 frontend/tests/conditional_return_v1.rs
b936a131415fe92e5807b8d0cc3adf2760e04481 frontend/tests/contextual_native_clang.mjs
0fedb42249baae838bb794026e7163aa8be1e333 frontend/tests/contextual_native_control.c
3c98e4f57212da694333a72e70bab3b6bdf07801 frontend/tests/contextual_native_observer.c
d1ce04a7cc36bbd537f3b03562022f75f591dc40 frontend/tests/copy_guest_receipt.mjs
9b11eba80a3812fff2984fad42c77a432ba335f5 frontend/tests/copy_guest_receipt.test.mjs
d221ceb217df22dc5f723b1897c4b88895f917b0 frontend/tests/copy_modes_guest.mjs
425282e9816b3f4f89556c809f2e193fedd9d661 frontend/tests/core_ownership_boundary.rs
d34cda4b25482c7be1c8ad922b69e92d9122b2ac frontend/tests/direct_adt_lazy_dispatch.rs
e833c2624dc995b6288912556310b2e8cbc2a3fc frontend/tests/direct_omission_provenance_v2.rs
d96ae8f450ecec10727ba43ebf9da664b6c83c64 frontend/tests/direct_typed_overloads_v2.rs
a103999dd9b047e24ae79fedd88398374bc10590 frontend/tests/fixtures/actor-bool-never-parity-v1.atto
ff3d2bb747c26fb35b4cdaddb69b37b48aa28e4e frontend/tests/fixtures/borrow_move_after_transfer.atto
97e691d065ab3aa5348e70784a2c695c74bd8055 frontend/tests/fixtures/borrow_move_owner_ok.atto
8502f060767c510d3552545a8110489fc63c76dc frontend/tests/fixtures/line-ending-guest-v1.json
f491f51d4d10f2092437f70ffababcbdc0b399aa frontend/tests/fixtures/nominal-enum-local-v1.atto
fe76f70ef141b7bba74254ecaf7708f881144f32 frontend/tests/fixtures/typed-actor-bool-v1/02-receives-handler-mismatch.atto
0f1637268858eeac654cccc7f0c925e4f9c88572 frontend/tests/fixtures/typed-actor-bool-v1/03-sends-void-invalid.atto
df6aa49bd474e95d7df5092cea4ff41236c286a6 frontend/tests/fixtures/typed-actor-bool-v1/04-duplicate-sends-clause.atto
7bea0523bc8ad975f72702fda39cab739f87e242 frontend/tests/formal_parameter_metadata.rs
97b50ea67b0be199f77ca395f4be13d809088df6 frontend/tests/guard_dual_form.rs
424211873737dd2364d1b1aac8431699d00dc7f1 frontend/tests/inline_mtd_admission.rs
021b0b9e24cc25e260f488ed616896827dcfa4d1 frontend/tests/isolated_core_guest.mjs
28a186007ec1498c41d577f16cb4b9c8c434bce5 frontend/tests/keyword_else_nested_if.rs
ad22a6da6769e94120ee5e56eb1c9b9cab412583 frontend/tests/line-ending-guest-v1.mjs
ae56a7965fc08381a862625ed5e34a891f833e52 frontend/tests/local_sigil_alias_v2.rs
46c689295c8b85bf33a502ce2f98e0a13329942a frontend/tests/marker-free-invocation-guest.mjs
a476c8852114829cb0d77cd53f89ef01069eceb6 frontend/tests/nominal-enum-local-dispatch-v1.mjs
622f5008e532fc85d19058c89674d82f0d9b9b92 frontend/tests/nominal-typed-dispatch-guest.mjs
4cc506e7ad4704e84c3c145cd96f08721076a0e3 frontend/tests/nominal_enum_local_dispatch_v1.rs
dab50308f3c438e51bb7e33dc7fb314d9cd5e389 frontend/tests/nos_color_pilot.rs
10902a31ab7af7b3c3d656e985563005c0002685 frontend/tests/option_match_memory_v2.rs
aa6113b8eb21f46991725581e83ba9cc52ad8ab6 frontend/tests/option_suffix_current_main_v2.rs
a45e3defc4be21bddd39fd64bdf6ad72a6305d81 frontend/tests/physical_placement_native_clang.mjs
9f96f18e54c2e704beeb8df0a7c2204d05ca1247 frontend/tests/return_first_bullet.rs
7dc8229f34cb759c14ba5f6726525de5a24c73e1 frontend/tests/return_match_completion.rs
7adaf4154f55d5d3d4a15634fae91fca289436b1 frontend/tests/struct_with_members_target.rs
ee6530e3e71c13d8c5c124afb3eaf104d187a254 frontend/tests/struct_with_native_clang.mjs
3b0b091840ce9fe69712a327bf2bf3d5e057f006 frontend/tests/struct_with_value_guest.mjs
989dc946a3fe474d62de7021aee508c312e10f92 frontend/tests/typed-braced-return-match-guest.mjs
30a6d395ac6644527c3b2599ee099b03b0d400f6 frontend/tests/typed-switch-guest.mjs
c3d2433ac3cb361262fcdb4c153887fc8586f33a frontend/tests/typed_actor_receives.rs
2cf058c630735ef5c3ec0b19b78bbbe2e9922254 frontend/tests/unicode_identifier_negation_v1.rs
PINNED_FRONTEND_BLOBS
echo "Frozen legacy frontend: ${expected_count} byte-exact Git blobs; no canonical frontend in .llvm"
