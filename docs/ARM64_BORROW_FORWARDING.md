# AArch64 borrow forwarding gate

Cross-lower real compiler-emitted IR using LLVM 19, statically link an AArch64 ELF, inspect eleven exact forwarding symbols, and execute four source guests under QEMU user-mode. Each eligible symbol must be one direct `b` to the intended target. Retain reordered/duplicated IR controls. This is emulated instruction execution, not physical ARM timing, general cross-target layout certification, or an independent compiler backend. No synthetic guest IR.
