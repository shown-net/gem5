# SPDX-License-Identifier: BSD-3-Clause
"""Publish the completed native Marker statistics for one gem5 run."""


def format_roi_result(capture, identity, tick_frequency, metadata):
    windows = capture["windows"]
    missing = set(metadata)
    for window in windows:
        for path, field in list(window["stats"].items()):
            if field["status"] != "ok":
                raise ValueError(f"Unavailable requested statistic: {path}")
            missing.remove(path)
            if path.endswith("_GAP"):
                if field["end"] != field["start"]:
                    raise ValueError(f"Unresolved retirement source: {path[:-4]}")
                del window["stats"][path]
                continue
            entry = metadata[path]
            field["mode"] = entry.get("mode", "delta")
            if entry:
                field["unit"] = entry.get("unit", "count")
    if missing:
        raise ValueError(f"Missing requested statistics: {sorted(missing)}")
    local = {window["cpu_id"]: window for window in windows if window["cpu_id"] is not None}
    endpoint = {**identity, "cores": sorted(local), "global_completion": capture["global_completion"]}
    if "host_prefix_seconds" in capture:
        endpoint["host_prefix_seconds"] = capture["host_prefix_seconds"]
    if "host_prefix_cpu_seconds" in capture:
        endpoint["host_prefix_cpu_seconds"] = capture["host_prefix_cpu_seconds"]
    if "host_roi_seconds" in capture:
        endpoint["host_roi_seconds"] = capture["host_roi_seconds"]
    if "host_roi_cpu_seconds" in capture:
        endpoint["host_roi_cpu_seconds"] = capture["host_roi_cpu_seconds"]
    return {"version": 2, "tick_frequency": tick_frequency,
            "roi_endpoint": endpoint, "windows": windows}
