# TenantVM: brief for an outside security review

For a security team that has not seen AttoLang before. It says what we claim, what we know is missing, where the code is and
what we need from you. Written against `62fbbb86f72a`.

## The decision that waits for you

AttoLang runs the actors of many customers ("tenants") in one operating system process. Untrusted tenants are refused on every
backend today. We want to know whether they can be allowed, on which systems and processors, and with which settings.

One process is a fixed requirement: a tenant never gets a process of its own. If that cannot be made safe, we need to hear it,
with the reason.

## Who the attacker is

- **Tenant A is hostile.** It chooses its source or Wasm module, every message it sends, its files and its HTTP traffic.
- **It wants** to read or change data of tenant B or of the host, to stop B from making progress, to end the process, or to do
  what its permissions do not allow.
- **It has a precise clock.** Assume it can measure time as well as any native program, on several cores at once.
- **Trusted:** the host program, the operating system, the compilers we run (clang, wasm2c, Cranelift), and the record of
  library digests.
- **Not an attacker here:** someone with an account on the machine, or who can change that record.

## How it works

1. `tools/tenant-vm/lower-guest` turns `.atto` source or a Wasm module into a native library:
   source → wasm32 → admission → wasm2c → clang → checks of the finished library. It records the library's SHA-256.
2. The host loads that library only if the bytes it maps have this digest.
3. Each tenant gets one VM: a private 4 GiB window of addresses, followed by more than 8 GiB that are never mapped. Tenant code
   holds 32-bit offsets, so every address it can form is in its own window or faults.
4. A fixed set of threads runs the actors of all tenants. The host can interrupt and end a VM at any moment.
5. Tenant code reaches the host through a table of a few functions. Files and HTTP are host services that check each request.

**The boundary is the lowering, not the window.** Code that breaks the addressing rule can reach every tenant. The rule holds
because of what `lower-guest` admits, generates and checks.

## What we claim

| # | Claim | Where |
| --- | --- | --- |
| 1 | Only known Wasm structure is accepted, with a short list of imports. Everything else is refused, such as bulk memory, SIMD and threads. | `lower-guest/src/admit.rs` |
| 2 | Tenant code cannot name memory outside its window. | wasm2c output, `TenantVmGuestAbi.h` |
| 3 | The finished library has no system calls, no clock, cache or permission instructions, no writable globals and no unknown imports. | `machine.rs`, `library.rs` |
| 4 | When the processor guesses a check wrongly, a memory access stays in the tenant's window and an indirect call goes to a checked target. | `guest_speculation.h`, `guest_clamp.h`, `machine.rs` |
| 5 | A fault, an endless loop, or too much memory, CPU time, mail or stack ends an actor or its VM. The process and the other tenants go on. | `TenantVm.cpp` |
| 6 | The host checks every offset, length, reference and message that it gets from a tenant. | `guest_adapter.c`, `TenantVm.cpp`, `TenantVmTypes.hpp` |
| 7 | A tenant reads and writes only files below its own folder, and only reaches the HTTP addresses that it was allowed. | `TenantVmFiles.cpp`, `AttoHostFileTextV1.hpp`, `TenantVmHttp.cpp` |
| 8 | Nothing of an ended tenant is visible to the next one in the same memory. | `TenantVm.cpp` |

## Protections that are off by default

- **Core scheduling** (`TenantVmCoreScheduling.hpp`): nothing else runs on the other hardware thread of a core while a tenant
  runs. Needs Linux 5.14. Inside a virtual machine it only covers what the guest kernel can see.
- **Predictor flush** (`TenantVmPredictorFlush.hpp`, `tools/tenant-vm/kernel`): the processor forgets its branch history when a
  thread changes tenants. Needs our small Linux kernel module, so macOS does not have it.

Both can be set to `Required`. The host then does not start without them.

## What we know is not covered

- Branch target injection into an indirect call itself, and return prediction, unless the predictor flush is active.
- Speculative store bypass of an index that the compiler put on the stack.
- The host's own code when it handles values from a tenant while the processor guesses. Some places are protected. There is no
  complete list.
- The last check of the library does not look at the addresses of ordinary loads and stores. It relies on wasm2c and clang there.
- Time differences that come from shared caches, memory and the scheduler.
- The manifest beside a library is not signed.
- AttoAssembly as a tenant format (`lower-assembly`) is experimental. Its Cranelift backend still uses version 0.116.1,
  which has published critical flaws in very large functions (such as GHSA-897f-g5gm-fmxm). The validator refuses modules above
  64 KiB before the backend sees them, so we believe they cannot be reached; an update is under way. Wasm guests go through wasm2c
  and clang, not Cranelift.
- clang and wasm2c read data that a tenant chose. The operator has to run them in a sandbox.
- File calls are refused on macOS 15, whose kernel does not keep a path below a folder. They work on macOS 26.

## Questions, most important first

1. Does claim 4 hold on the processors you test? What is missing for untrusted tenants: a setting, a code change, or is there
   no way?
2. Can a module pass the admission and still break claim 2 or 3, through wasm2c, clang or the adapter?
3. Where does host code use a tenant's value before it is fully checked, in normal and in speculative execution?
4. Can ending a VM at any instruction leave a lock held, memory shared or an old reference valid?
5. Can one tenant take more than its share of CPU, memory, threads, file handles or host queues?
6. Are the file and HTTP services safe against links, renames, redirects and name lookups that change between check and use?
7. Is the kernel module safe to load on a shared machine?
8. Which settings must be `Required` before a host may accept untrusted tenants?

## Scope

| Part | Path | Size |
| --- | --- | --- |
| Lowering tool | `tools/tenant-vm/lower-guest/src` | 9 Rust files, one of them tests, about 125 KB |
| Adapter and clamps | `tools/tenant-vm/guest_*.{c,h}` | 3 files, about 29 KB |
| Core | `src/main/cpp/oreslang/runtime/TenantVm*` | `TenantVm.cpp` has 2,996 lines |
| C interface | `TenantVmCApi.{h,cpp}` | 778 lines and the header |
| Files and HTTP | `TenantVmFiles.cpp`, `AttoHostFileTextV1.hpp`, `TenantVmHttp.cpp` | 655 lines and the header |
| Kernel module | `tools/tenant-vm/kernel` | 1 C file |

Systems: Linux on x86-64 and arm64, macOS on arm64. Please say which processor models you tested.

The hosts for Graal, .NET, Cranelift and Rust use this same core through the C interface. Look at them only where they pass
tenant data on. Not in scope: the AttoLang compilers for trusted programs, and hosts that do not use this core.

## Build and test

```sh
cmake -S tests/tenant-vm -B build -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build build
ctest --test-dir build --output-on-failure
```

`.github/workflows/tenantvm-shared-core.yml` has the packages and options that we use. `tests/tenant-vm/hostile-suite` has modules
that misbehave on purpose, with what must happen to each. Some test builds leave a protection out, to show that the tests notice.

Tests of the processor's guessing across tenants are part of your work. We have not run a full set of them.

## What we need back

1. For each of the 8 claims: holds, holds under conditions, or does not hold, with the evidence.
2. Findings with severity, the affected systems and a way to reproduce them. Report them privately, not as public issues.
3. The settings and hardware under which untrusted tenants are acceptable, or a clear no.
4. A second look after the fixes.

Whoever wrote or reviewed this code for us should not do the review. That includes the AI agents that wrote most of it.
Untrusted tenants stay refused until the owner of AttoLang has your report and decides.
