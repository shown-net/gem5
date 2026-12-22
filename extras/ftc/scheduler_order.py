# SPDX-License-Identifier: BSD-3-Clause
"""Project the producer's sparse commit order onto per-task dependencies."""

from graphlib import TopologicalSorter

SCHEMA = 'FTC_SCHED_ORDER_V1'


def read_order(path, events, initial):
    """Check both copies of every event before using the producer's order."""
    cores = len(initial)
    per_cpu = [[] for _ in initial]
    for row in events:
        per_cpu[row[1]].append(row)
    cursors = [0] * cores
    seen = set()
    phase = 0
    with path.open() as source:
        if source.readline().split() != [SCHEMA, str(cores)]:
            raise ValueError('wrong scheduler order header')
        for seq in range(cores + len(events)):
            fields = source.readline().split()
            if len(fields) != 8:
                raise ValueError(f'incomplete scheduler order at {seq}')
            number, core, measured, ordinal, kind, a, b, value = map(int, fields)
            if number != seq or not 0 <= core < cores or not phase <= measured <= 1:
                raise ValueError(f'invalid scheduler sequence or phase at {seq}')
            phase = measured
            if seq < cores:
                if core in seen or (ordinal, kind, a, b, value, phase) != (0, 0, initial[core], 0, 0, 0):
                    raise ValueError('inconsistent initial scheduler owners')
                seen.add(core)
                continue
            if cursors[core] == len(per_cpu[core]):
                raise ValueError(f'excess scheduler events on CPU {core}')
            row = per_cpu[core][cursors[core]]
            cursors[core] += 1
            # Marker rows carry the runtime ID in the producer value field.
            actual = (row[2], row[4], row[6], 0 if kind == 1 else row[7], row[8], row[5])
            if actual != (ordinal, kind, a, b, value, phase):
                raise ValueError(f'scheduler order disagrees with CPU {core} at {seq}')
            yield row
        if source.readline().split() != ['END', str(cores + len(events))] or source.read().strip():
            raise ValueError('invalid scheduler order closure')


def causal_edges(path, events, initial):
    """Track all pinned tasks, including helpers, across the common ROI cut.

    A successful wake of a blocked task authorizes its next dispatch. An
    observation of an already running task cannot authorize a later resume.
    Unrelated cores never acquire edges merely by sharing a sequence counter.
    """
    edges = {row[0]: set(row[9:]) for row in events}
    running = {tid: core for core, tid in enumerate(initial) if tid}
    if len(running) != sum(bool(tid) for tid in initial):
        raise ValueError('duplicate initial owner')
    blocked, wakes, runnable = {}, {}, set()
    requests = {}
    links = []
    for row in read_order(path, events, initial):
        idx, core, _, _, kind, _, prev, nxt, state = row[:9]
        if kind == 4:
            requests[nxt] = idx
        if kind == 7:
            if nxt:
                if nxt not in requests or not state:
                    raise ValueError("missing wake submission")
                edges[idx].add(requests[nxt])
            # Repeat observations of a runnable task do not grant a second
            # admission. A preempted task is already runnable.
            if prev not in running and prev not in runnable:
                if prev in blocked:
                    edges[idx].add(blocked[prev])
                wakes[prev] = idx
                runnable.add(prev)
            continue
        if kind != 6:
            continue
        if prev:
            if running.pop(prev, None) != core:
                raise ValueError(f'wrong running CPU for TID {prev}')
            if state == 2:
                blocked[prev] = idx
            elif state == 1:
                runnable.add(prev)
        if not nxt:
            continue
        if nxt in running:
            raise ValueError(f'simultaneous execution of TID {nxt}')
        sleep = blocked.pop(nxt, None)
        runnable.discard(nxt)
        wake = wakes.pop(nxt, None)
        if sleep is not None and wake is None:
            raise ValueError(f'blocked TID {nxt} resumed without a wake at event {idx}')
        if wake is not None:
            edges[idx].add(wake)
            links.append((sleep, wake, idx))
        running[nxt] = core
    return edges, links


def check_sleep_links(events, edges):
    """A pinned task can only resume after a local or explicitly linked wake."""
    pending = {}
    for row in events:
        idx, core, _, _, kind, _, prev, nxt, state = row[:9]
        if kind == 7 and prev in pending and pending[prev][0] == core:
            del pending[prev]  # Same CPU order is already in the plan.
        if kind != 6:
            continue
        if nxt in pending:
            _, sleep = pending.pop(nxt)
            if not any(events[w][4] == 7 and events[w][6] == nxt and sleep in edges[w]
                       for w in edges[idx]):
                raise ValueError(f'missing ordered wake for TID {nxt} at event {idx}')
        if prev and state == 2:
            pending[prev] = (core, idx)


def render_events(events, edges):
    TopologicalSorter(edges).prepare()
    check_sleep_links(events, edges)
    rows = []
    for row in events:
        *fields, value = row[:9]
        if row[4] == 5 and value >= 1 << 63:
            value -= 1 << 64
        parents = sorted(edges[row[0]])
        rows.append("EVENT " + " ".join(map(str, (*fields, value, len(parents), *parents))))
    return rows
