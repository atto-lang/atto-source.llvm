# LLVM native scheduler coverage lifecycle v1 (host-only)

Compile-time opt-in ORES_NATIVE_COVERAGE_LIFECYCLE_V1 adds a bootstrap
lifetime roster (bounded at 1,048,576 incarnations). Disabled builds omit
the extra fields and hooks by preprocessing. Each accepted spawn registers
a one-based internal token bound to scheduler domain, slot and generation
under the native scheduler lock. The existing terminal publication gate
checks retirement, outstanding callbacks, wake and retained credits,
cleanup failure, resource loans and execution authority before recording
a receipt. Reclaim resets the lane token but not its lifetime roster row.
Freeze denies new admissions; scheduler retirement also freezes. Diagnostic
snapshots repeat, local publication is once-only. Counters here are native
terminal message accounting (u64, MAX loss sentinel), not typed guest
semantic probe counts (u32). No durable delivery, guest code, external
finalizer verification, or whole-runtime zero-GC certification.

The helper's caller owns serialization and proves fresh slot generations.
A terminal mismatch poisons the ledger. Cleanup failure blocks the native
terminal gate and hence leaves the roster incomplete. No new callback or
allocation is introduced at terminal publication. Bootstrap allocation is
explicit and can fail; enabling coverage may deny further lifetime spawns.

Exact helper and regression blobs fc00cda23d34eefb8f3e72b3223391da701199eb
and 72a4ad933e7c985b309863a64308b84a87254254 executed under GCC/Clang O0/O2
and ASan+UBSan (32 scenarios plus eight invalid receipts per build).
Full-width SMT model cdb00c120bf3c8a48b0d9aaacf0c1ee0f7a69f78 yielded
six UNSAT properties and two SAT controls. Scheduler C integration and
CMake registration are source-authored and NOT_EXECUTED; require real
scheduler runs including resource-loan quiescence and slot reuse.

## Follow-up executable controls

Carrier run https://github.com/ores-dummy-org-3/atto-ci/actions/runs/46301862400
passed the exact prior source head 25a0b9ee (tree b71d22cb), including real
native scheduler/disabled-mode tests and sanitizers. This follow-up changes
tests and docs only: add fully receipted but unfrozen denial and a real
128-incarnation slot-reclamation regression with supervisor CONTROL ack,
stale-ref denial and lifetime-cap exhaustion. The strengthened helper test
blob 29d9f55ad9fd1d92d7e654a6412c7d64722af30a passed all five local builds;
nine compiled negative controls detected after fixing the freeze test gap.
Require exact-head rerun for the added actual scheduler reuse test.
