# Native HTTP actor integration slice

This executable links LLVM-compiled `worker.atto` and its imported `http_status.atto`
helper with the native C actor
scheduler, actor-owned scalar heaps and a C++ HTTP/1.1 adapter. It requires no
Java, JVM, JIT, source parser or compiler at request time. The native scheduler
carriers run guest turns, transport CONTROL work and kernel I/O readiness inside
**one OS process**. Actor messages never travel
over HTTP, pipes, sockets, subprocesses or shared-memory IPC.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=ON
cmake --build build --target oreslang-llvmc --parallel 4
scripts/build-native-http.sh
build/native-http/native-http-server 3000 128 4
# another terminal
curl -i http://127.0.0.1:3000/health
python3 tests/native_http_actor_e2e.py --server build/native-http/native-http-server
python3 scripts/benchmark-native-http.py --server build/native-http/native-http-server \
  --output /tmp/native-http-benchmark --clients 100 --actors 128 --carriers 4 \
  --warmup 10 --seconds 180
```

Set `CLANG`/`CXX` to compilers compatible with the configured LLVM version if
needed. `SANITIZE=1 scripts/build-native-http.sh build/native-http-sanitized`
builds ASan/UBSan instrumentation. Only benchmark a Release artifact, with no
other builds/tests/load generators running.

## Ownership and scheduling

The listener is loopback-only, with at most 1,024 connections and one active
exchange per connection. The adapter parses bounded headers, freezes the
request line, publishes an exchange generation and actor identity, then sends a
runtime-private token through `NativeActorScheduler`. Rejected mailbox admission
rolls ownership back and retries later; it never invokes the handler directly.
The scheduled callback authenticates its current actor before claiming the token.
It enters that actor's own heap, initializes/executes the compiler-generated
handler, builds its response and publishes a completion into a bounded memory
ring. A release/acquire phase transition fences every request/response access.
Generation checks reject stale requests, completions and FD-slot reuse.

The worker declares `susp receive(ActorMail<String> mail) -> void`. The
native scheduler authenticates the actor and its DATA delivery. The
generated receiver calls `http.claim(mail.value)` to move the queued exchange
into its turn. After the claim, the guest reads the request method and target
and awaits `body_text()`. The reactor admits the exchange after reading the
complete bounded Content-Length body. The compiled actor consumes the
already-ready body once and validates UTF-8 when it reads the bytes. It can
then stage a bounded response header with `set_header`. The imported Atto
helper selects the status and response text. The guest calls a linked
module's text response helper and awaits its `Future<void>`. The linker
verifies the public helper's mutable exchange loan and its single forwarding
statement to `exchange.respond(status, content_type, body)`. Callers can
also invoke `respond` directly. A direct await or a local Future consumed
immediately at the end of the receive is supported. Response bytes become
transport-owned before the String region and its handles retire.

The scheduler retains the logical DATA credit and reserves a WAKE for the
same actor. The actor yields its carrier while the reactor writes. The
reactor publishes READY after the final write or FAILED on a transport
error. The actor's authenticated wake settles the retained DATA exactly once
before the next request on that lane. Shutdown flushes admitted writes
before draining scheduler work. The report counts DATA and WAKE completions
separately from the number of HTTP responses.

The terminal worker demonstrates a fresh request actor. Its receive awaits the
response and calls `self.end()`. The generated terminal action runs only after
the authenticated response WAKE settles the retained receive. The supervising
transport actor reclaims the physically stopped leaf after heap and frame
retirement, then installs a fresh generation for the next request.

```sh
ORESLANG_HTTP_WORKER_SOURCE=examples/native-http/terminal_worker.atto \
  scripts/build-native-http.sh build/native-http-terminal
python3 tests/native_http_actor_e2e.py --server build/native-http-terminal/native-http-server --terminal --carriers 1
```

The canonical `define isolated actor` HTTP worker is compiled with distinct
execution-domain metadata. The hosted adapter creates a lazy private scheduler
and one private carrier per isolated worker, with a local supervisor CONTROL
lane. Network readiness and socket operations remain on shared transport
carriers. A bounded host quota includes both sets of carriers. Reports expose
shared/private carrier counts and the isolated domain count. The source below
exercises two private domains and fresh response actor retirement.

```sh
ORESLANG_HTTP_WORKER_SOURCE=examples/native-http/isolated_worker.atto \
  scripts/build-native-http.sh build/native-http-isolated
python3 tests/native_http_actor_e2e.py --server build/native-http-isolated/native-http-server --terminal --isolated --carriers 1
```

Only one callback executes per actor. Different actors run in parallel on the
carrier pool. Actor fields persist across requests. Both the reactor and actors
are native; guest handler code is LLVM-generated machine code. Every valid
application request, including 404/405, executes that handler. Invalid transport
framing is rejected before guest admission.

The reactor exclusively operates the socket. Actors receive exclusive request/
response **capability ownership**, not an unrestricted raw descriptor. After
response publication they cannot mutate that exchange. This is an in-process
ownership transfer, not `SCM_RIGHTS`, HTTP or cross-process IPC. A socket remains
registered with the reactor so that an actor never blocks on readiness or partial
writes. Kernel event notifications (`EVFILT_USER`/`eventfd`) only wake the driver;
no actor payload or descriptor is transported through them.

macOS uses kqueue and Linux uses epoll through the scheduler-owned readiness
service. Socket reads, writes and accepts are nonblocking. A bounded set of
logical watch owners holds one-shot socket credits, with spare credits for
rearming while a previous wake callback retires. The transport CONTROL actor
owns socket state and consumes those completions on the same carrier pool as
the guest handlers. The process supervisor waits for the shutdown signal. The
scheduler selects one idle carrier to park in the kernel readiness wait; peers
continue dispatching work. There is no separate reactor thread. The report
records actual scheduler carrier count, guest turns, transport I/O and CONTROL
turns, and zero pending watches after retirement. There is no filesystem
I/O or stdout/stderr export during request handling. Startup and final benchmark
report output are host lifecycle operations. Unsupported filesystem APIs are
not exposed by this slice; there is no blocking-worker fallback.

## Deliberate limits

**This is not full Spin compilation or GraalVM feature/performance parity.**
The native guest increments a persistent request count and selects a status
through an imported public function and a scalar class method. The C++
transport owns HTTP/1.1 framing. A GET for `/health` returns `ok\n`. A
POST to `/echo` echoes the UTF-8 request body, with an 8 KiB body limit.
The reactor rejects malformed and oversized frames. The guest read converts
malformed UTF-8 to HTTP 400. The terminal text response covers
`HttpExchange.respond`, which Spin's `text` helper calls. The full Spin
mixed workload also needs the router, isolated actors, post-await guest
code, streaming request bodies, and OTel.
It does not execute the JVM benchmark's guest suspend/cooperate checkpoints.

Each actor has a separately allocated, domain/epoch-checked native scalar heap.
All actors share one process/address space. This is runtime ownership isolation,
not hardware memory protection or a sandbox against malicious C/FFI. Shared vs
private actor source semantics still require compiler integration; relabeling
the same host harness would not establish that comparison. No CPU affinity
claim is made for this adapter.

The benchmark reuses 100 connections and 128 actors for 180 measured seconds,
after 10 warmup seconds. It reports HTTP latency separately from the complete
client cycle (including client scheduling), exact failures and completion counts.
Server phase means include warmup and are labeled accordingly. Server queue time
means parsed request to admitted callback start; it excludes incomplete-header
network wait. Native telemetry records aggregates in memory and exports after
drain; it is not yet oreslang-otel or OTLP. Read this workload difference before
comparing numbers with the full JVM Spin application.

## Complete source HTTP carrier topology experiment

Complete compiler-emitted HTTP source graphs use
`scripts/build-native-source-http.sh`. The default source-hosted configuration
keeps root, transport and shared actors on one lazy carrier pool and isolated
actors on a separate coarse trusted-private pool of the same size. The legacy
single-actor examples above keep their established topology.

The experimental split mode prestarts three independently sized VM pools. MAIN
owns source-root callbacks, admission, HTTP transport and readiness/timer
polling. SHARED owns ordinary actor DATA and retained WAKE turns and its local
supervisor. TRUSTED_PRIVATE owns isolated actor DATA and retained WAKE turns and
its local supervisor. The isolated pool serves multiple actor incarnations,
each retaining its separate execution and heap identity. Domains poll their
own registered resources on their own carriers, including outbound client
readiness. No separate reactor, timer, mailbox or supervisor thread is created.

Specify all three trusted environment counts, each from 1–64 with a combined
limit of 64. The positional launcher carrier count must match
`ATTO_CONTROL_CARRIERS`. Partial split settings and a simultaneous legacy
`ATTO_ROOT_CARRIERS` are rejected. The optional `ATTO_SCHEDULER_RECEIPT` is a fresh
absolute host output path, exclusively created before source admission. For
example, with the linked full Spin mixed source:

```sh
ATTO_CONTROL_CARRIERS=2 ATTO_SHARED_CARRIERS=3 ATTO_ISOLATED_CARRIERS=4 \
  ATTO_SCHEDULER_RECEIPT=/tmp/spin-split-receipt.json \
  build/native-spin-mixed/native-http-server 0 512 2 --allow-net=127.0.0.1:0
```

The receipt records configured and started carrier counts, domain identities,
thread-lifetime identities plus OS thread IDs (Linux/macOS), physical dispatch
classes, peak concurrent physical turns, readiness and timer activity, completed
and abandoned admissions and final watch/timer counts. Metrics are collected
only when a receipt is requested. Successful retirement requires every admitted
receipt settled and zero remaining watches or timers. Guest stdout/stderr keeps
its source-owned output contract. This remains a coarse trusted-private domain
profile; it does not implement per-actor schedulers or hardware isolation.

These counts are an explicit configuration under control-loop decision D7. The
default ceiling of `clamp(cpus, 2, 10)` carriers per pool does not apply to them,
so a count above 10 is accepted; it is not a recommended size.

The receipt file is claimed when the server starts. If startup fails, or the
run ends with an error before the whole receipt is written, the server removes
that file again, so the same path can be used for the next launch. A process
which is killed or aborts cannot do this and may leave an empty file.

CTest runs `native_http_carrier_topology` with a small handwritten C guest. Run
`python3 tests/native_http_carrier_topology.py --server PATH` against an actual linked Spin mixed guest to verify asymmetric configurations,
per-domain dispatch, receipt settlement and denied launcher settings.
