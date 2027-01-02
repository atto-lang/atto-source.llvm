# Theatre addresses in the native LLVM bootstrap

This implementation covers a single process, one runtime domain, 32 non-reused
actor slots and 256 unicast names shared across tenants. See
[the address proposal](https://github.com/atto-lang/atto-spec/pull/1198).
The ABI in `runtime/actor_address_v1.h` is experimental. No parser changes,
guest standard library bindings or cross-process authority are implied.

## Why this design

- [Erlang registered processes](https://www.erlang.org/doc/system/ref_man_processes.html)
  support local discovery and automatic cleanup on termination. Here logical
  retirement ends bindings. A reset retains the slot.
- [Orleans grain directories](https://learn.microsoft.com/en-us/dotnet/orleans/host/grain-directory)
  separate stable identity from placement. Here the slot owns the FIFO and
  names while the generation fences the current execution.
- [Akka supervision](https://doc.akka.io/docs/akka/2.4/AkkaJava.pdf)
  distinguishes pending mail from the message already handed to a handler.
  This bootstrap only resets between turns. A native crash can kill the process.

## Boundaries

The authenticated host supplies a nonzero tenant, namespace and a live scoped
ref. Names use lowercase ASCII letters, digits, dots and underscores, begin with
a letter and have no empty segments. Transfer requires the same actor type.
The host handles policy, quotas and protocol checks before entering the ABI.
Inspection is for hosts allowed to see the whole namespace. No tenant sandbox
is provided by these C functions. Do not expose host calls to guest FFI.

The runtime serializes mutations, lookups and admission with its existing
registry mutex. Enqueue then takes the mailbox mutex. No user callback runs
under either lock. A bounded scan avoids a second index and reclamation protocol.
This favors simple correctness for this small profile. Measure contention before
scaling. Independent direct sends still have the bootstrap's raw handle ABI.

The host resolves a name and grants a specific sender incarnation access with
`atto_host_address_access`. A handler uses `atto_actor_send_revision` with a
scalar revision. The runtime checks the worker and grant before enqueue.
Transfer clears grants, advances the revision and leaves already admitted work
on its original queue. A receiver reset keeps the binding and inbound grants.
A sender reset requires new grants. No guest gets a directory pointer.

## Restart contract

A trusted controller requests a reset with the current generation. A fresh
handle can queue immediately, old handles fail and pending names remain valid.
An executing handler returns before arena clearing and initialization. The
dedicated worker and mailbox survive. FIFO sequence and backpressure continue.
No handler replay, forced cancellation, actor tree recovery or durable state
restore is provided. A hung callback prevents progress. Release all outstanding
incarnation-specific receipt tickets before retrying a busy reset. Generation
exhaustion fails closed. Global finish clears addresses and drains accepted work.
Never persist process-local receipts across process starts.

## Reproduce the host check

```sh
cc -std=c11 -Wall -Wextra -Werror -O2 -pthread runtime/actor_runtime.c \
  tests/native_actor_address_v1.c -o /tmp/atto-address-test
timeout 30 /tmp/atto-address-test
```

The native actor CI script also runs this C harness with ASan and UBSan.
A compiled Atto program using typed Theatre calls remains a separate gate.
