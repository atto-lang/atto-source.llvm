# Experimental integer actor initialization

## Backend integration

The hosted `atto-llvm` compiler and Wasm backend use the shared frontend's typed actor declarations, field initializers and spawn operands. The caller evaluates expressions in source order. A short native helper arranges them in schema order for the private pthread startup slot. Each worker runs field initializers followed by the checked `on_start` function before delivery. A schema accepts 1–256 integer fields. Multiple actor types can declare separate schemas. Access to mutable fields goes through `self.handle_state`.

With `ATTO_ACTOR_RESTART_LIMIT` enabled, a checked integer overflow during a local, unticketed message on an initialized worker restores its last committed scalar state. The failed message consumes its sequence and the remaining mailbox stays in order. The host retains original startup values separately for explicit resets. The compiler still rejects spawning or sending from inside native actor turns. Unsupervised overflow, startup faults and budget exhaustion remain fatal on this trusted native path.

The CLI suite covers ordered arguments, signed siblings, failed writes to multiple fields, the 256-field boundary, sixteen restarts and nineteen invalid programs. macOS runs emitted LLVM IR through Clang. Linux x86-64 also exercises direct executable generation.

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
