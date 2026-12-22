# SPDX-License-Identifier: BSD-3-Clause
"""Scheduler ABI for the calibration guest. No host addresses at runtime."""

from hashlib import file_digest
from pathlib import Path

KERNEL_SHA256 = "ace4495ee6d042cf0604b2db54cdb103006ba4bc9d26245260fb5fe166ac6caa"
BUILD_ID = "b7aee319b51de87b675162ea33445313ba413c47"


def scheduler_profile(kernel, command_line):
    with Path(kernel).open("rb") as image:
        digest = file_digest(image, "sha256").hexdigest()
    if digest != KERNEL_SHA256:
        raise ValueError(f"unaudited FTC scheduler kernel {digest}")
    if not {"nokaslr", "nopti"} <= set(command_line.split()):
        raise ValueError("FTC scheduler requires nokaslr nopti")
    # Exact guest ELF, System.map and BTF. __schedule compares R12/R14
    # before reaching the perf static key. The paired jump table entries
    # at out/in refer to 0xffffffff82db5992 and branch to the actual perf
    # calls even though their unpatched forms are 5-byte nops.
    return [
        0x1CBC0, 1536, 1540, 1896,  # current_task, pid, tgid, start_time
        0xFFFFFFFF81904FA0,  # __schedule
        0xFFFFFFFF81905118,  # deactivate_task: prev->on_rq = 0 (sleep)
        0xFFFFFFFF819058DB,  # perf switch-out gate, R12 prev, R14 next
        0xFFFFFFFF81004390,  # __switch_to_asm, RDI prev, RSI next
        0xFFFFFFFF810CA4CB,  # finish_task_switch perf gate, R14 prev, R12 next
        0xFFFFFFFF810CD867,  # ttwu_do_wakeup: task in RBP becomes runnable
        0xFFFFFFFF810D0AEA,  # wake_up_new_task: RBX->on_rq = 1
        0xFFFFFFFF8114A45F,  # __x64_sys_futex calls do_futex (ESI op, EDX val)
        0xFFFFFFFF8114A464,  # do_futex return value in RAX
        0xFFFFFFFF810C8133,  # ttwu_queue_wakelist submits R15 task to remote CPU
        0x1CB80,             # per-CPU __preempt_count, exclude IRQ context
    ]
