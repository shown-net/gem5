# SPDX-License-Identifier: BSD-3-Clause
"""Bind declared relative paths to this board before the first O3 tick."""

from .model import load_yaml


def select_stats(board, cores, run):
    hierarchy = board.get_cache_hierarchy()
    private = hierarchy._l1_controllers
    controllers = list(board.get_memory().get_memory_controllers())
    instances = {
        "core": [(core.path(), cpu) for cpu, core in enumerate(cores, 1)],
        "private": [(private[i].path(), i) for i in range(1, len(private))],
        "llc": [(home.L2cache.path(), -1)
                for home in hierarchy._l3_controllers],
        "memory": [(ctrl.path(), -1) for ctrl in controllers],
        "m2m": [(port.path(), -1) for port in
                hierarchy.ruby_system.memory_interfaces],
        "network": [(hierarchy.ruby_system.network.path(), -1)],
        "board": [(board.path(), -1)],
        "global": [("", -1)],
    }
    catalog = load_yaml(run.tables / "events.yaml")
    selection = run.observation
    required = selection["events"]
    sampled = set(run.stats_identity.get("sampled_cpus", ()))
    paths = set(selection["paths"])
    owners, metadata = {}, {}
    if catalog.keys() - instances.keys() or required.keys() - catalog.keys():
        raise ValueError("Unknown SPR statistic owner")
    for group, entries in catalog.items():
        names = set(required.get(group, ()))
        if missing := names - entries.keys():
            raise ValueError(f"Unknown {group} statistics: {sorted(missing)}")
        for name, entry in entries.items():
            if (not isinstance(entry, dict)
                    or entry.keys() - {"description", "unit", "mode"}
                    or not entry.get("description")
                    or entry.get("mode", "delta") not in ("delta", "end")):
                raise ValueError(f"Invalid {group} statistic: {name}")
            for index, (prefix, cpu) in enumerate(instances[group]):
                path = f"{prefix}.{name}" if prefix else name
                if name not in names and path not in paths:
                    continue
                if group == "memory" and name.startswith("UNC_M_"):
                    ctrl = controllers[index]
                    if name.startswith(("UNC_M_RPQ_", "UNC_M_RDB_")) and not int(
                            ctrl.read_return_buffer_size):
                        continue
                    if name.endswith(("PCH0", "PCH1")) and not name.endswith(
                            f"PCH{int(ctrl.ddr5_pch)}"):
                        continue
                    if int(ctrl.ddr5_pch) != 0 and name in (
                            "UNC_M_CLOCKTICKS", "UNC_M_HCLOCKTICKS",
                            "UNC_M_RDB_OCCUPANCY", "UNC_M_RDB_NOT_EMPTY",
                            "UNC_M_RDB_NE"):
                        continue
                if path in owners:
                    raise ValueError(f"Duplicate SPR statistic: {path}")
                owners[path] = -1 if cpu in sampled else cpu
                metadata[path] = entry

    # Explicit paths are literal. Bind uncatalogued native counters too.
    # C++ resolves the exact names against Root after instantiate().
    for path in sorted(paths - owners.keys()):
        cpu = next((i for group in ("core", "private")
                    for root, i in instances[group]
                    if path.startswith(root + ".")), -1)
        owners[path] = -1 if cpu in sampled else cpu
        metadata[path] = {}
    return owners, metadata
