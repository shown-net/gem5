# SPDX-License-Identifier: BSD-3-Clause
"""Project verified Linux ownership onto source ordinals. No timing order."""

from dataclasses import dataclass

from scheduler_order import causal_edges, render_events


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
    initial = []
    requests = {}
    references = []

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
        expected = []
        with (directory / f"tasks-{core}").open() as log, streams[core].open("rb") as hot:
            for line in log:
                ordinal, pc, kind, *fields, value = map(int, line.split())
                a, b = Task(*fields[:4]), Task(*fields[4:])
                if owner is None:
                    if kind or ordinal:
                        raise ValueError(f"core {core} lacks initial owner")
                    bind(a, core)
                    owner = a
                    initial.append(a.tid)
                    cores.append(f"CORE {core} {total} {warm} {total-warm} {a.tid}")
                    clocks.append(f"CLOCK_STATE {core} 1 1 {a.tid} 1")
                    continue
                if not last < ordinal < total:
                    raise ValueError(f"unordered task events on core {core}")
                last = ordinal
                hot.seek(72 + 64 * ordinal)
                record = hot.read(64)
                flags = int.from_bytes(record[50:52], "little")
                if (not flags & 1 or (flags & 1024 and not flags & 2048)
                        or not pc or int.from_bytes(record[:8], "little") != pc):
                    raise ValueError(f"core {core} task event has no matching PC at {ordinal}")
                if ordinal >= warm and not expected:
                    expected.append((0, 0, int(not pending), owner.tid))
                bind(a, None if kind == 7 else core)
                if kind == 1:
                    if (a != owner or pending or not a.tid or a.tid in workers
                            or worker or value != a.tid or ordinal >= warm - 1
                            or pc != boundary["identity_pc"]
                            or int.from_bytes(record[52:54], "little", signed=True) < 0):
                        raise ValueError(f"unverified worker identity on core {core}")
                    worker = a
                    args = (a.tid, a.group, value)
                    workers[a.tid] = args
                elif kind in (4, 5):
                    if a != owner or not b.tid or pending:
                        raise ValueError("invalid futex caller")
                    if kind == 4:
                        if value >> 32 not in (1, 129) or b.tid in requests:
                            raise ValueError("invalid FUTEX_WAKE request")
                        requests[b.tid] = (a, len(events))
                    elif requests.get(b.tid, (None,))[0] != a:
                        raise ValueError("unpaired FUTEX_WAKE return")
                    args = (a.tid, b.tid, value)
                elif kind == 7 and a.tid:
                    if value != int(bool(b.tid)):
                        raise ValueError("unverified remote wake")
                    args = (a.tid, b.tid, value)
                elif kind in (8, 6, 9):
                    bind(b, core)
                    if a == b:
                        raise ValueError("spurious account transition")
                    if kind == 8 and not pending and a == owner and value == 0:
                        pending = (a, b, 6)
                    elif kind == 6 and pending == (a, b, 6) and value in (1, 2):
                        pending = (a, b, 9)
                    elif kind == 9 and pending == (a, b, 9) and value == 0:
                        pending = None
                        owner = b
                    else:
                        raise ValueError(f"broken task clock chain on core {core}")
                    if ordinal >= warm and kind != 6:
                        expected.append((ordinal, kind, int(kind == 9), owner.tid))
                    args = (a.tid, b.tid, value)
                else:
                    raise ValueError(f"unexpected scheduler event {kind}")
                parents = () if parent is None else (parent,)
                if kind == 5 and requests[b.tid][1] not in parents:
                    parents += (requests[b.tid][1],)
                parent = len(events)
                row = (parent, core, ordinal, pc, kind, int(ordinal >= warm),
                       *args, *parents)
                events.append(row)
        if not worker or pending:
            raise ValueError(f"incomplete thread coverage on core {core}")

        if not expected:
            expected.append((0, 0, 1, owner.tid))
        expected.append((0, 10, 1, owner.tid))
        references.append(task_clock(directory / f"tasks-{core}.clock", boundary,
                                     expected, worker.tid))

    edges, _ = causal_edges(directory / "tasks.order", events, initial)
    events = render_events(events, edges)
    lines = ["FASTSIM_THREAD_STATE_PLAN_V1",
             f"CORES {len(cores)} EVENTS {len(events)} TASKS {len(workers)}",
             *cores,
             *(f"TASK {tid} {group} {rank}" for tid, group, rank in workers.values()),
             "ACCOUNTING task-oncpu-switch-entry-v1",
             *(f"CLOSURE {core} 1" for core in range(len(cores))),
             "TASK_CLOCK task-active-v1",
             *clocks, *events]
    return ("\n".join(lines) + "\n").encode("ascii"), references


def task_clock(path, cut, expected, worker):
    """Adapt gem5-ftc task_clock to the Marker cut, including lazy counter evidence."""
    samples = []
    for line in path.read_text().splitlines():
        ordinal, kind, tick, active, enabled, tid, raw, previous, on, now = map(int, line.split())
        if (on not in (0, 1) or not 0 <= previous <= now
                or now * cut["cycle_ticks"] != tick or active != raw + on * (now - previous)):
            raise ValueError("invalid BaseCPU active-cycle boundary")
        samples.append(dict(ordinal=ordinal, kind=kind, tick=tick, active=active,
                            enabled=enabled, tid=tid, posted=raw, previous=previous,
                            was_on=on, cycle=now))
    if ([(s["ordinal"], s["kind"], s["enabled"], s["tid"]) for s in samples] != expected
            or samples[0]["tick"] != cut["common_begin_tick"]
            or samples[-1]["tick"] != cut["common_end_tick"]):
        raise ValueError("task clock disagrees with switch hooks or common window")
    cycles = dict(task=0, other=0, switch=0)
    for a, b in zip(samples, samples[1:]):
        delta = b["active"] - a["active"]
        if not 0 <= delta <= b["cycle"] - a["cycle"] or b["posted"] < a["posted"]:
            raise ValueError("discontinuous BaseCPU clock")
        cycles[clock_scope(a, worker)] += delta
    active = samples[-1]["active"] - samples[0]["active"]
    elapsed = samples[-1]["cycle"] - samples[0]["cycle"]
    if sum(cycles.values()) != active or not 0 <= active <= elapsed:
        raise ValueError("incomplete clock attribution")
    return dict(core=cut["core_id"], tid=worker, elapsed=elapsed, active=active,
                cycles=cycles, samples=samples)


def clock_scope(sample, worker):
    if not sample["enabled"]:
        return "switch"
    return "task" if sample["tid"] == worker else "other"
