# Experimental integer actor initialization

## Backend integration

The ordinary atto-llvm hosted compiler now lowers typed initialization without editing the frozen frontend. It checks caller expressions via typed helpers and passes a private copy to the pthread startup dispatcher before DATA. The native fixture ran through --emit-llvm and Clang on macOS. Direct Linux ELF publication needs Linux verification. The native.atto example uses one ordinary actor, 1–32 integer fields, a single state assignment and integer mail. Spawns appear in pub fnc main. The driver checks source order, two instances, sixteen restarts and 19 invalid programs. Actor fields are sealed, so `on_start` and `receive` use `self.handle_state`, and direct field access is refused with `E_SEALED`. Every new incarnation starts from a zeroed arena and the same startup values.

Run from the checkout root.

```sh
python3 compiler/actor-init/native.py llvm
```

## Initial experimental runner

Closed workers compile through atto-llvm with the pthread runtime and a bounded reply collector. Replay uses a separate C++ driver with ActorOwnedI64Heap. A missing startup assignment is rejected during lowering.

From the repository root, run these commands with Node.js.

```sh
node compiler/actor-init/check.mjs
node compiler/actor-init/compile.mjs compiler/actor-init/snapshot.atto /tmp/worker-output
```

The output must be a new path. This emits intermediate source. Use the parity runner to compile, link and execute it. For restart.atto supply a third path containing a supervisor snapshot such as `{"seed":"40"}`.

The opt-in frontend accepts one schema with 1–256 required int fields, one immutable startup take, a single scalar assignment with up to 64 projections and up to 16 closed spawn sites. The caller supplies integer literals or statically known locals. The String message is unobserved. The second supported shape is the linked counter in restart.atto. No ambient inheritance, general closures, arbitrary handlers or production isolation guarantees. The default compiler entry point is unchanged. Isolated actors are unsupported.

See [the proposed contract](https://github.com/atto-lang/atto-spec/pull/1181) and [shared cases](https://github.com/atto-lang/atto-spec/pull/1182). The matching branch in atto-lang/atto-compilers-parity-testing is `feature/actor-init-int-v1`. Run `python3 actor-init/verify.py --targets llvm` from that checkout with sibling repositories. The runner checks shared files for drift.
