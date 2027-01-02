# Hot upgrade of an HTTP actor, v1

A running HTTP server can switch the actors of one type to newly compiled code.
The process, the listener, the connections and the origin pools stay. It works
for guests from atto-source.llvm and atto-source.cranelift, and a program from
one can load an image from the other.

The whole actor changes, never one function. General actors have their own
mechanism with more options, in `general-actor-hot-upgrade-v1.md`. The operator
protocol here is a subset of it.

## What happens

- An actor keeps its state, mailbox and supervisor. `init` does not run again.
- It changes at the start of a receive, and only if none of its receives is
  running or suspended. Relays and tunnels finish on the code they began with.
- If an actor is still busy when its next request comes, that request runs on
  the old code. Later ones wait in the mailbox until every old receive has
  ended, and then run on the new code. Nothing is dropped.
- While an actor still has to change, new requests go to the actors of the pool
  that are free. Only when all are busy does a request wait, so one long tunnel
  does not hold up a pool.
- An idle actor changes at its next request. Until then `progress` counts it as
  waiting.
- `main` and the handler's settings stay those of the program.

## What is refused

Both versions need the same state fields, by name, type and order, and the same
`serial`, `unary` and isolation. Otherwise the answer is `INCOMPATIBLE` and
nothing changes. There is no state migration for HTTP actors yet.

## Not in line with general actors yet

A general actor keeps a copy of its state from before the upgrade until the new
code has proven itself (atto-spec chapter 27, section 3.5). An HTTP actor does
not:

- **No copy.** The state stays in place and the new code changes it there. A
  rollout back to the old image gives the old code the present state. There is no
  `restore`, `accept` or `kept`.
- **No way back by itself.** An HTTP actor whose receive fails answers that
  request with an error and goes on, on the same code and with what the failed
  receive had already written. It has no failure count, no restart and no
  rollback of a failed turn.
- **No time limit.** An actor waits for its old receives for as long as they
  take, as `--actor-drain-ms` does not exist here. One more receive can start on
  the old code before it begins to wait.

Code that keeps nothing in its state, like a proxy worker, loses nothing by the
first point. For other HTTP actors, do not count on going back to the old state.

## Using it

```sh
ATTO_ACTOR_UPGRADE=1 scripts/build-native-source-http.sh v1.o out
scripts/build-actor-image.sh v2.o v2.image
```

Everything stays in one process. The workers are actors in it, and the server
opens its own control socket for
[`atto-deploy`](https://github.com/atto-lang/atto-deploy.rs), as the Java, Graal
and .NET servers do:

```sh
out/native-http-server 0 256 4 --allow-net-listen=127.0.0.1:8080 \
    --actor-control-socket=/run/user/1000/proxy/ctl
at="--socket /run/user/1000/proxy/ctl --cohort ReverseWorker"
atto-deploy stage $at --image "$PWD/v2.image" --sha256 "$(shasum -a 256 v2.image | cut -d' ' -f1)"
atto-deploy traffic $at --percent 100
atto-deploy promote $at
```

The path is absolute and unused, in a directory that only this user can enter.
`--actor-control-service=NAME` picks a path in the same way as for general actors.
Each actor type is one cohort with its own name. `draining` counts the workers
that still finish requests on their old code. The protocol is that of
[ATTO_DEPLOY_CONTROL_V1](ATTO_DEPLOY_CONTROL_V1.md), with these limits for now:

- A canary is refused, because an HTTP actor counts no failures. Use `traffic`.
- No signed images and no `--actor-store`, so a restart is back on the built version.
- An image stays loaded until the process ends, but staging it again does not load it twice.

### Requests during a deployment

`tests/atto_deploy_load_v1.mjs` sends requests at a fixed rate while `atto-deploy`
replaces the actors that answer them: stage, 50%, 100%, promote, and then the next
version. It fails if a request fails, an actor loses a count, or an old version
answers after the switch. It prints times but sets no limit for them.

On 2 January 2027 it ran on GitHub's Linux machines with 4 processors, 16 actors
and 40 versions in a row. Three runs on x86 and three on Arm sent 559,913
requests, and none failed. At 2,000 requests per second, in milliseconds:

| While this command runs | x86 median | x86 99% | Arm median | Arm 99% |
| --- | --- | --- | --- | --- |
| `inspect`, which changes nothing | 0.12 | 0.21 | 0.19 | 0.33 to 0.34 |
| `stage` | 0.12 | 0.22 to 0.33 | 0.19 | 0.31 to 0.35 |
| `traffic --percent 50` | 0.12 | 0.24 to 0.26 | 0.19 | 0.34 to 0.36 |
| `traffic --percent 100` | 0.12 | 0.21 to 0.36 | 0.19 | 0.32 to 0.35 |
| `promote` | 0.12 | 0.23 to 0.24 | 0.19 | 0.31 to 0.33 |

The slowest request took 10.1 ms, against 5.5 ms during `inspect`. An earlier run
had one of 23.9 ms, for an unknown reason. Each command took 3 to 4 ms. Memory grew
by about 1 MiB over the 40 versions, which all stay loaded. The actors keep only a
counter, so this says nothing about converting large states.

A parent process can instead pass one end of a local stream socket with
`--actor-control-fd N`. Holding the other end is the authority. Only one of the
three options can be used. Its requests are:

| Request | Answer |
| --- | --- |
| `load SHA256 PATH` | `ok image=N` |
| `images` | `image ID SHA256` for each, then `ok` |
| `rollout STABLE CANDIDATE SHARE SALT GENERATION TYPE` | `ok generation=N` |
| `rollouts` | `rollout stable=N candidate=N share=N salt=N generation=N TYPE` for each, then `ok` |
| `progress TYPE` | `ok generation=N moved=N waiting=N failed=0 other=0` |

The program itself is image 1. `SHARE` of 10000 actors run the candidate, chosen
by actor slot and `SALT`. A share of 0 goes back to the stable image.
`GENERATION` is the value last seen, so two operators cannot overwrite each
other. An image is trusted native code. It stays loaded until the process ends,
and a process takes at most 63 of them.
