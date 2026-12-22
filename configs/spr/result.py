# SPDX-License-Identifier: BSD-3-Clause
"""Publish the completed native Marker statistics for one gem5 run."""


def format_roi_result(capture, identity, tick_frequency, metadata):
    windows = capture["windows"]
    for window in windows:
        for path, field in window["stats"].items():
            entry = metadata[path]
            field["mode"] = entry.get("mode", "delta")
            if entry:
                field["unit"] = entry.get("unit", "count")
    local = {window["cpu_id"]: window for window in windows if window["cpu_id"] is not None}
    endpoint = {**identity, "cores": sorted(local), "global_completion": capture["global_completion"]}
    if "host_roi_seconds" in capture:
        endpoint["host_roi_seconds"] = capture["host_roi_seconds"]
    if "host_roi_cpu_seconds" in capture:
        endpoint["host_roi_cpu_seconds"] = capture["host_roi_cpu_seconds"]
    return {"version": 2, "tick_frequency": tick_frequency,
            "roi_endpoint": endpoint, "windows": windows}


def physical_reference(result, counters, owners):
    """Extract the shared Marker window before publishing the ordinary v2 stats."""
    shared = next(w for w in result["windows"] if w["cpu_id"] is None)
    cpus = result["roi_endpoint"]["cores"]
    per_cpu = {cpu: {} for cpu in cpus}
    cha = {}
    for path, (cpu, event) in counters.items():
        field = shared["stats"][path]
        if owners.get(path) != -1:
            del shared["stats"][path]
        value = field["end"] - field["start"] if field["status"] == "ok" else None
        if cpu == -1:
            previous = cha.get(event, 0)
            cha[event] = None if previous is None or value is None else previous + value
        else:
            per_cpu[cpu][event] = value
    return dict(scope="physical", start_tick=shared["start_tick"], end_tick=shared["end_tick"],
                cpus=cpus, per_core=[per_cpu[cpu] for cpu in cpus], global_cha=cha)
