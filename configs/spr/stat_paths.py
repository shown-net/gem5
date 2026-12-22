# SPDX-License-Identifier: BSD-3-Clause
"""Bind declared relative paths to this board before the first O3 tick."""

from .model import load_yaml


# Physical counters at the common cut. The CPU-local windows still use
# the ordinary selector, including when a path appears in both domains.
FTC_COUNTERS = {
    "core": (
        "INST_RETIRED.ANY", "CPU_CLK_UNHALTED.THREAD",
        "BR_INST_RETIRED.ALL_BRANCHES", "BR_MISP_RETIRED.ALL_BRANCHES",
        "MEM_INST_RETIRED.ALL_LOADS", "MEM_INST_RETIRED.ALL_STORES",
        *(f"MEM_LOAD_RETIRED.L{level}_MISS{suffix}"
          for level in (1, 2, 3) for suffix in ("", "_GAP")),
        "mmu.dtb.walker.DTLB_LOAD_MISSES.WALK_COMPLETED",
    ),
    "private": ("L2cache.L2_RQSTS.REFERENCES", "L2cache.L2_RQSTS.ALL_DEMAND_MISS"),
    "llc": ("UNC_CHA_TOR_INSERTS.IA", "UNC_CHA_TOR_INSERTS.IA_MISS"),
}


def select_stats(board, cores, run):
    hierarchy = board.get_cache_hierarchy()
    private = hierarchy._l1_controllers
    instances = {
        "core": [(core.path(), cpu) for cpu, core in enumerate(cores, 1)],
        "private": [(private[i].path(), i) for i in range(1, len(private))],
        "llc": [(home.L2cache.path(), -1)
                for home in hierarchy._l3_controllers],
        "memory": [(ctrl.path(), -1) for ctrl in
                   board.get_memory().get_memory_controllers()],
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
                    or entry.keys() - {"description", "unit", "mode", "diagnostic"}
                    or not entry.get("description")
                    or entry.get("mode", "delta") not in ("delta", "end")
                    or type(entry.get("diagnostic", False)) is not bool):
                raise ValueError(f"Invalid {group} statistic: {name}")
            selected = name in names or (
                selection["diagnostics"] and entry.get("diagnostic")
            )
            for prefix, cpu in instances[group]:
                path = f"{prefix}.{name}" if prefix else name
                if selected or path in paths:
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
    if run.capture_ftc:
        for group, counters in FTC_COUNTERS.items():
            for name in counters:
                for prefix, cpu in instances[group]:
                    path = f"{prefix}.{name}"
                    metadata[path] = catalog[group][name]
                    event = name.removeprefix("L2cache.").removeprefix("mmu.dtb.walker.")
                    board._ftc_counters[path] = (cpu, event)
    return owners, metadata
