# x86 KVM-to-O3 divider readiness probe

Build from this directory with the workspace environment loaded:

```
make OUT=../../../build/x86-divider-handoff
```

This guest fixture requires a KVM-to-O3 switch immediately before the first
divide. The standalone launcher for the retired framework has been removed.

The first divide consumes RAX, RDX, and RBX prepared before the switch.
Later checks cover 64-bit load/ALU and divide-to-divide dependencies, signed
32-bit dependency, and precise divide-by-zero/overflow fault register state.
This is a functional probe; it does not alone establish divider latency or
quotient/remainder wakeup timing. It is not a benchmark or a PMU measurement.
