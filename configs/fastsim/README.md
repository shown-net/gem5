# x86 v26 SPR retired FST collection

The Marker launcher uses the CPU calibration project's XED/O3, Ruby MESIF
and DDR5 profile. Run gem5 with the calibration Python environment's
site-packages available to its embedded interpreter. The default calibration
source is the sibling CPU calibration repository in the workspace, or pass
`--calibration-root` to select its location explicitly.

Build `build/X86/gem5.opt` and use a local Minesim checkout with the M9
container tools. The guest must pin one worker to each requested simulated
core. Use a fixed-address executable or provide the actual runtime Marker
PCs. Each BEGIN or END is a retired user-mode one-byte NOP with the work ID in RDI
and the worker ordinal in RSI. END also carries completed work in RDX.

```sh
build/X86/gem5.opt --outdir=out/fst-c1 \
  configs/fastsim/fs_capture_container.py \
  --kernel /path/to/vmlinux --disk /path/to/root.img \
  --initrd /path/to/guest-initrd.img --disk-root-partition 2 \
  --fastsim-root /path/to/minesim --fst-marker 0:0x401000:0x401100:256 \
  --syscall-args 39:0 --fst-container-verify-v7
```

Omit `--initrd` if the kernel can boot directly from disk. A guest that
uses the gem5 readfile mechanism can receive a script with `--readfile`.
Use `--kernel-arg` to append guest boot arguments. Use a fresh output
directory for each capture.

With `--atomic-boot`, start the guest on Atomic cores and have it call
`m5 switchcpu` before any BEGIN. The launcher then switches to O3 and
captures the same retired window. The directed guest accepts `switch`
as an init argument, supplied with `--kernel-arg=-- --kernel-arg=switch`.
For KVM boot, use `--kvm-boot` and a guest that issues the switch operation
through the m5 MMIO page. Let the switch complete before issuing BEGIN.

Each core's scored stream starts after its BEGIN and includes its END.
The last END closes the capture and publishes `tao_trace/capture.pilot`.
The container includes the FST v7 streams and their dependency, memory-role,
and address-space maps. With the verification option, `manifest-v7.txt`
references the same-source witnesses for byte and replay comparisons.
`--reference-only` counts the same Marker window without writing FST.

For a basic replay, use a model config with `core.model = interval_bound`
and `syscall.restart_latency = 0`. Set `core.store_commit_to_iew_delay = 1`
for the stock O3 capture configuration if it contains `NoAccess` stores.
For a one-core capture, run
`fastsim simulate --config replay.cfg --trace-container
out/fst-c1/tao_trace/capture.pilot --cores 1 --measurement-scope
user-plus-kernel --native-kernel-trace true`.

The source declares physical addresses
for accesses representable by the main record. Noncontiguous physical
fragments and partial byte masks terminate capture with the offending
retired instruction. The trace records syscall returns when the saved
address space, stack, and return PC associate uniquely. Unavailable ABI
fields retain their invalid bits.

The directed guest in `tests/fastsim/fst_guest.c` can serve as `/init` in
a local initramfs. Build it with `cc -O2 -static -fno-pie -no-pie -pthread`
and read `fst_begin_N` and `fst_end_N` from the resulting binary with `nm`.
The work ID is `256 + N`. Pass `c4` as an init argument for four cores.

## Compute-ready rate capture

The same launcher dispatches `--participant-cores` to the rate capture path.
The [M9 rate workflow](../../../minesim/docs/spr-gem5-ftc-capture-20261202.md)
documents preparation, capture and validation for rate workloads.

## Calibration Team capture

Use the [CPU workflow](../../../../docs/workflows.md)
to prepare and collect a Team window with `--target deploy`. The stats run publishes
`stats.json` with each rank's local window and the shared task window. Its
top-level `team_retired_metrics` records each rank's elapsed CPI and
`RETIRED_LOAD_MISS_V2` retirement population. The FST run uses the same HANDOFF
and publishes its own replay artifacts.

The published FST directory contains `tao_trace/capture.pilot`,
`tao_trace/fst-capture-receipt.json`, `tao_trace/uarch_profile.json`, and
`capture-command.json`. The receipt names the container relative to the receipt
and contains each rank's retirement boundaries.
The capture command refers to the shared HANDOFF checkpoint and payload used for
the functional supplement.

Run replay and validation from Minesim with the published FST directory in
`fst_dir`.

```bash
"$PYTHON" tools/wrong_path_conv/run_spr_m9.py \
  --team-source "$fst_dir" --gem5 "$deployment_binary" \
  --target-config configs/spr-m9-ftc-functional-validation.cfg \
  --cpus "$replay_cpus" --bridge-cpu "$bridge_cpu" --output "$validation_dir"
```

Team capture preserves each participant's FST from O3 handoff to the group's
retired COMPLETE NOP. Each score range starts after the participant's START
LFENCE and includes its END LFENCE, which also anchors local completion.
The manifest specifies the local score range and the last complete macro
at the group cutoff. OFF and ON use that same manifest and do their own
timing. Functional validation compares the initial and supplemental archives
before attaching wrong-path requests.
