# Hostile tenant suite

A backend may run untrusted tenants only if it passes this from its own host language, in one process, on the
shared core (`libtenantvm`, `TenantVmCApi.h`). `runner.c` is the reference runner. Passing is needed, not
enough: it does not test Spectre attacks, and an outside security review is still required.

A runner takes a guest library lowered from `../lowered/hostile.wat` in bounds mode, its SHA-256 and
`cases.tsv`. It must do all of this:

1. Refuse to start if `ores_vm_c_api_version()` is lower than it expects.
2. Loading the guest with a wrong digest fails.
3. Open tenant `neighbour`, spawn kind 0, and set its state with `add`. Have it spawn an actor; that
   reference is `@peer`.
4. For each case: open a new tenant with the case's deadline, spawn kind 0, and call it with `op, a, b` as
   three little-endian i64. Check the status, and the reply if there is one. If `reason` is `-`, a second
   `add 0` call must still work. Otherwise wait for the VM to close and check the reason.
5. After each case, the neighbour adds 1 and must get exactly its previous state plus 1.
6. Run every case again, all at the same time, while the neighbour keeps working.
7. A payload of 1 MiB is refused with `PayloadTooLarge`. Spawning kind 1 fails with `BadKind`. A second
   tenant named `neighbour` fails with `DuplicateTenant`. Killing a tenant that spins ends it with `HostKill`.
8. Freeing the host returns.

A case that crashes the process, hangs, or gives another tenant a wrong answer is a failure of the backend.
Fail on an unknown column value; never skip a case.
