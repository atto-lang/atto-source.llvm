# Real worker terminal receipts

Run `check.py` with either native replay adapter and its normal trusted
compiler/runtime identity configuration. The fixtures execute actual
stateless and sealed-state actor receive functions. A panic fails one
request and retires that incarnation, an independently launched sibling
continues serving requests, and a replacement admission succeeds under a
two-child quota after the failed incarnation's physical DONE.

`ATTO_WORKERS_RECEIPT` is an optional trusted-launcher absolute output path.
The runtime publishes the bounded receipt only after every child terminal
CONTROL callback and workers supervisor retirement. The file is created
exclusively with no-follow parent traversal. Each child records its exact
domain, slot, generation, registered direct parent, terminal kind,
correlation and physical DONE/finalization/delivery obligations. The
runtime's VM admission and publication gates enforce the registration,
not the receipt writer.

The fixture deliberately exercises the bounded temporary-child policy.
General source-defined supervisors, restart strategies, escalation, and
bounded-time quarantining of permanently hung cleanup remain outside
this profile.
