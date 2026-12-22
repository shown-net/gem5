# x86 O3 FTC capture

Add `EXTRAS=$PWD/extras/ftc` to both SCons configuration and build.
The extension needs zlib and libzstd. It is idle unless the platform attaches
`FstCapture` to active or takeover O3s. Each CPU must use one hardware thread,
full-system execution and the same event queue. The platform supplies the
guest kernel, boot command line and a fresh directory for each group.

## Platform-controlled capture

```python
from m5.ftc_linux import scheduler_profile
from m5.objects import FstCapture

profile = scheduler_profile(kernel_path, kernel_command_line)
trace_dir.mkdir(parents=True)
for rank, cpu in enumerate(workers):
    cpu.ftc = FstCapture(manager=cpu, core=rank,
                         participant_count=len(workers), scheduler=profile,
                         output_dir=str(trace_dir.resolve()))
```

Attach before instantiation. After takeover and before the first detailed
event, call `cpu.ftc.startCapture()` on every worker. Keep tracking all
owners and switch and wake events from takeover, including any sleep
before the worker reaches its own START.

For manual capture, pause after each CPU has retired a complete instruction
in its pinned target task. The current owner at each CPU's last warmup
record identifies the worker. Call
`workers[0].ftc.beginMeasurement()` once for the group. Resume and pause
after each stream has measured records. Call `workers[0].ftc.finishCapture()`
once. Calls must occur between simulation steps with no partial commit callback.
The platform controls simulation exit and checks completion.

## Source layout

The core and MMU share [functional records](../../src/mem/functional/)
for fetch, translation and architectural state. Include these via the gem5
source root. The extension owns the [retirement writers](retired_writers.hh),
the online container implementation and the sealer. The CPU platform installs
[CalibrationMarker](../../src/cpu/o3/probe/CalibrationMarker.py) to validate
the optional ROI events. The on-disk member prefix remains `tao_trace/`.

## Validated ROI capture

For a platform providing `RoiEndpoint` events, set `roi_endpoints=True` on
every probe. Start every probe as above. The first validated START and last
END automatically advance the group after the matching CommitPCAdvanced.
The triggering START belongs to warmup and the final END to measurement.
At each local START the scheduler checks the running Linux task against
current_task and records its TID, TGID and lifetime. The TID serves as
the runtime ID. END must match the same task. The first identity and
the warmup cut share one instruction. Other workers may reach START
after the cut, including after a wakeup. No guest registration is needed.
Earlier finishers continue contributing until the common cut. Local
worker boundaries remain in the receipt. Do not mix manual and automatic
transitions. The CPU project's coordinator-only windows use statistics alone.

## Seal after a successful run

```bash
python3 extras/ftc/seal.py --input "$trace_dir" --output "$result/capture.ftc"
```

The destination must be new and on the same filesystem as the compressed
payload. Keep the JSON printed to stdout with the platform's run identity.
The private scheduler log, boundary files, config and statistics stay outside
the container. The sealer checks membership, block CRCs, slice populations,
v7 record headers, scheduler event PCs and the sparse commit order. The footer covers the directory
and its per-block and per-member SHA-256 digests. A completed seal consumes
the pending file and journal. Discard scratch data only after publication.

## Guest scope

[ftc_linux.py](ftc_linux.py) identifies one reviewed x86-64 Linux ELF by
SHA-256 and requires `nokaslr nopti`. The offsets come from its BTF and
per-CPU current_task access. The two perf gates are static-key sites in
__schedule and finish_task_switch. The actual ownership change uses
__switch_to_asm. The producer checks the task pointers and lifetimes,
binds ordinal PCs, and rejects interrupted switch chains and uncertified
cross-worker migration. Eligibility comes from observed wakeups. The
plan does not infer waiting edges from timestamps. Changing kernels
requires checking these offsets, hooks, register assignments and cut
semantics against the new kernel before extending the profile.

The audited FUTEX_WAKE and FUTEX_WAKE_PRIVATE call and return sites
identify each request. A remote enqueue in the caller's task context
links that request to the observed runnable transition on the target
CPU. The private journal verifies phase, per-CPU order and ownership.
Only causal dependencies are exported. Helpers are tracked across the
warmup cut. Each worker has one verified registration.

## FTC v2 delivery

`capture.ftc` uses FSTSPIKE version 2, `metadata/contract.json`,
`tao_trace/manifest.txt`, `tao_trace/cpuN.fst` with v7 companions and
`thread-state.plan` v1. Operation IDs follow `x86-opclasses-v1`.
Unsupported operations fail capture. The consumer needs only this file
and its own model configuration. Keep the input ID with the receipt.

In SPR `both` mode, statistics use the same local Marker windows and
shared counters as `stats`. The producer verifies both sets of local
endpoints before publication. The coordinator's COMPLETE ends the run
after any application checks and does not extend the trace.

The plan carries task identity, switch ownership, wake dependencies and
accounting eligibility. Hooks 8 and 9 delimit the switch overhead. No
measured task cycles, reference counters or target model are exported.
