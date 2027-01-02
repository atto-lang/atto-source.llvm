# Flushing the branch predictor between tenants

A processor learns where branches go, and runs ahead on that guess. What one tenant
taught it can steer the guess for the next tenant. Linux makes the processor forget
when it switches to another process, but not between threads of one process. All
tenants of a host share one process, and a program may not do this itself. So this
small kernel module does it when the host asks.

It is optional. Without it a host works as before, and reports that it cannot flush.

## Install

It needs Linux on x86-64 or arm64, and the headers of the running kernel.

```sh
make -C /lib/modules/$(uname -r)/build M=$PWD modules
sudo insmod atto_predictor_flush.ko
```

`insmod` says `No such device` if the processor, or the hypervisor below it, does not
offer the flush. Many cloud machines hide it. Only root may open
`/dev/atto_predictor_flush`, so give the user of the host access, for example with a
udev rule:

```
KERNEL=="atto_predictor_flush", GROUP="atto", MODE="0660"
```

The module has one command and no options. The worst that a program can do with it is
to slow down the processor that it runs on.

## Use

Set `predictor_flush` in `AttoVmCHostOptions`. `REQUIRED` gives no host at all if the
flush is not possible, and `IF_POSSIBLE` continues without it.
`atto_vm_c_predictor_flush` says what the host got.

- Each carrier gets a whole core, because the hardware threads of one core can share
  what they learn. So a host cannot have more carriers than there are free cores. With
  two hardware threads for each core, that is half of the processors.
- A flush happens only when a carrier goes from one tenant to another.
- If a flush fails later, or a carrier finds itself on another processor before a
  turn, the process ends.

## What it costs

One call took about 0.5 µs on a Neoverse N2 and 0.2 µs on a Neoverse V3, and a call
that does nothing took 0.2 µs and 0.1 µs there. After it, the first branches of the
next tenant are slower, because the processor has to learn them again.

## What it does not do

- **It does not make untrusted tenants safe.** It is one layer, and all backends still
  refuse untrusted actors. Nobody has tested it against attacks yet.
- It does nothing for the host's own code that runs after a guest on the same core.
- It does nothing for other processes on the other hardware thread of a core.
- On x86-64 only the build and the refusal are tested. The machines that we can use
  hide the flush, so **it has never run there**. On arm64 it has.

`atto_predictor_flush.c` is GPL-2.0, as the kernel requires. The host does not link to
it.
