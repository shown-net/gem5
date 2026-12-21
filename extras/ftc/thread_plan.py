# SPDX-License-Identifier: BSD-3-Clause
"""Project verified Linux ownership onto source ordinals. No timing order."""

from dataclasses import dataclass


@dataclass(frozen=True)
class Task:
    tid: int
    group: int
    address: int
    birth: int


def thread_plan(directory, boundaries, streams):
    lifetimes = {}
    owners = {}
    workers = {}
    cores = []
    clocks = []
    events = []

    def bind(task, core=None):
        if not task.address or bool(task.tid) != bool(task.group):
            raise ValueError(f"unresolved task {task.tid}")
        if not task.tid:  # Per-CPU idle tasks all have PID zero.
            return
        if lifetimes.setdefault(task.tid, task) != task:
            raise ValueError(f"ambiguous task lifetime for TID {task.tid}")
        if core is not None and owners.setdefault(task.tid, core) != core:
            raise ValueError(f"TID {task.tid} migrated without a certified order")

    for core, boundary in enumerate(boundaries):
        total = boundary["records"]
        warm = boundary["warmup_records"]
        owner = pending = parent = worker = None
        last = -1
        with (directory / f"tasks-{core}").open() as log, streams[core].open("rb") as hot:
            for line in log:
                ordinal, pc, kind, *fields, value = map(int, line.split())
                a, b = Task(*fields[:4]), Task(*fields[4:])
                if owner is None:
                    if kind or ordinal:
                        raise ValueError(f"core {core} lacks initial owner")
                    bind(a, core)
                    owner = a
                    cores.append(f"CORE {core} {total} {warm} {total-warm} {a.tid}")
                    clocks.append(f"CLOCK_STATE {core} 1 1 {a.tid} 1")
                    continue
                if not last < ordinal < total:
                    raise ValueError(f"unordered task events on core {core}")
                last = ordinal
                hot.seek(72 + 64 * ordinal)
                if int.from_bytes(hot.read(8), "little") != pc:
                    raise ValueError(f"core {core} task event has no matching PC at {ordinal}")
                bind(a, None if kind == 7 else core)
                if kind == 1:
                    if (a != owner or pending or not a.tid or a.tid in workers
                            or worker or value != core
                            or ordinal != boundary.get("start_anchor_ordinal", warm - 1)):
                        raise ValueError(f"unverified worker identity on core {core}")
                    worker = a
                    args = (a.tid, a.group, value)
                    workers[a.tid] = args
                elif kind == 7 and a.tid:
                    args = (a.tid, 0, 0)
                elif kind in (8, 6, 9):
                    bind(b, core)
                    if a == b:
                        raise ValueError("spurious account transition")
                    if kind == 8 and not pending and a == owner and value == 0:
                        pending = (a, b, 6)
                    elif kind == 6 and pending == (a, b, 6) and value in (1, 2):
                        owner = b
                        pending = (a, b, 9)
                    elif kind == 9 and pending == (a, b, 9) and value == 0:
                        pending = None
                    else:
                        raise ValueError(f"broken task clock chain on core {core}")
                    args = (a.tid, b.tid, value)
                else:
                    raise ValueError(f"unexpected scheduler event {kind}")
                # Only source execution order is proven. A wakeup is eligibility,
                # never proof that a particular context switch consumed it.
                parents = () if parent is None else (parent,)
                parent = len(events)
                row = (parent, core, ordinal, pc, kind, int(ordinal >= warm),
                       *args, len(parents), *parents)
                events.append("EVENT " + " ".join(map(str, row)))
        if not worker or pending:
            raise ValueError(f"incomplete thread coverage on core {core}")

    lines = ["FASTSIM_THREAD_STATE_PLAN_V1",
             f"CORES {len(cores)} EVENTS {len(events)} TASKS {len(workers)}",
             *cores,
             *(f"TASK {tid} {group} {rank}" for tid, group, rank in workers.values()),
             "ACCOUNTING task-oncpu-switch-entry-v1",
             *(f"CLOSURE {core} 1" for core in range(len(cores))),
             "TASK_CLOCK task-lifecycle-basecpu-active-v1",
             *clocks, *events]
    return ("\n".join(lines) + "\n").encode("ascii")
