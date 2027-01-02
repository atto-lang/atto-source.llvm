# Trapped admission and task completion

Run `check.py` with the Cranelift or LLVM native replay adapter and its
usual trusted compiler/runtime source pins. The tests use the exact same
Atto program files on both backends, with an exclusive one-live-child
workers quota and a separate authenticated lifecycle receipt per process.

* `owned-result`: the task returns an owned array while its pipe stage
  is still live; the runtime physically retires that stage before
  publishing the unchanged return value and admitting a successor.
* `cancelled-result`: a caller cancels its task while it owns a pending
  array and an admitted stage; result observation fails and a successor
  succeeds after physical cleanup.
* `trapped-quota`: a second stage admission fails inside a source
  `trap! await`; the source observes Err and returns 42 after the first
  stage is physically retired. A subsequent admission succeeds.
* `stage-failure`: an ordinary source throw settles a checked graph
  failure and emits a normal STOPPED owner receipt; an explicit panic
  also fails the graph and emits a PANIC receipt for that incarnation.
* `process-cancel`: SIGTERM while a task owns an array and an actor
  lease exits 143 after retiring the cancellation subtree.

The production demo's quota probe distinguishes untrapped service quota
one from trapped stage quota five. The app's exact source diagnostic is
expected after the latter. A provider exception can be consumed exactly
once by the active source trap, with its code and message preserved.
