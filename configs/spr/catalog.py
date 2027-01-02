# SPDX-License-Identifier: BSD-3-Clause
"""SPR instance selectors, usable before instantiating a board."""
from dataclasses import dataclass

MEMORY_CLOCKS = frozenset({"UNC_M_CLOCKTICKS", "UNC_M_HCLOCKTICKS"})
M2M_CLOCKS = frozenset({"UNC_M2M_CLOCKTICKS", "UNC_M2M_CMS_CLOCKTICKS"})
M2M_ROOT = "board.cache_hierarchy.ruby_system.memory_interfaces"
UNCORE_CLOCKS = MEMORY_CLOCKS | M2M_CLOCKS | {"UNC_CHA_CLOCKTICKS", "UNC_CHA_CMS_CLOCKTICKS"}
CHANNEL_TOTALS = MEMORY_CLOCKS | {"UNC_M_RDB_OCCUPANCY", "UNC_M_RDB_NOT_EMPTY", "UNC_M_RDB_NE"}
# A native CHA source sweep covers only the participating private controllers.
# An unfiltered panel continues to select the socket counters in METRICS.
WORKER_TOR = {
    "UNC_CHA_TOR_INSERTS.IA": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIA",
    "UNC_CHA_TOR_INSERTS.IA_MISS": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAMiss",
}
# Only an explicitly filtered panel selects these opcode counters. The
# blackbox's wide insert/occupancy pairs retain their common socket scope.
SOURCE_TOR = {
    **WORKER_TOR,
    "UNC_CHA_TOR_INSERTS.IA_DRD": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAData",
    "UNC_CHA_TOR_INSERTS.IA_MISS_DRD": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAMissData",
    "UNC_CHA_TOR_INSERTS.IA_CRD": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIACode",
    "UNC_CHA_TOR_INSERTS.IA_MISS_CRD": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAMissCode",
    "UNC_CHA_TOR_INSERTS.IA_RFO": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIARfo",
    "UNC_CHA_TOR_INSERTS.IA_MISS_RFO": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAMissRfo",
    "UNC_CHA_TOR_INSERTS.IA_DRDPTE": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAPte",
    "UNC_CHA_TOR_INSERTS.IA_MISS_DRDPTE": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAMissPte",
    "UNC_CHA_TOR_INSERTS.IA_WBMTOI": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIAModifiedWB",
    "UNC_CHA_TOR_INSERTS.IA_WBEFTOI": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIACleanWB",
    "UNC_CHA_TOR_INSERTS.IA_WBEFTOE": "{llc}UNC_CHA_TOR_INSERTS.modelWorkerIACodeWB",
}
def memory_paths(name):
    """Four M2M interfaces, two channels per interface, two PCH per DCLK."""
    if name.startswith("{m2m}"):
        event = name.removeprefix("{m2m}")
        return tuple(f"{M2M_ROOT}{i}.{event}" for i in range(4))
    name = name.removeprefix("{memory}")
    if name.endswith("PCH0") or name in CHANNEL_TOTALS:
        channels = range(0, 16, 2)
    elif name.endswith("PCH1"):
        channels = range(1, 16, 2)
    else:
        channels = range(16)
    return tuple(f"board.memory.mem_ctrl{i:02d}.{name}" for i in channels)


@dataclass(frozen=True)
class Gem5Config:
    core: str = 'board.processor.switch1.core.'
    ruby_l1_controller: str = 'board.cache_hierarchy.ruby_system.l1_controllers1.'
    ruby_llc_cache: str = 'board.cache_hierarchy.ruby_system.l3_controllers00.L2cache.'

    def format_selector(self, selector: str, *, llc: str | None = None) -> str:
        if selector.startswith(("{memory}", "{m2m}")):
            return memory_paths(selector)[0]
        return selector.format(
            core=self.core, controller=self.ruby_l1_controller,
            llc=llc or self.ruby_llc_cache,
            core_index=self.core.rsplit("switch", 1)[1].split(".")[0],
        )

    def for_core(self, index: int) -> "Gem5Config":
        return Gem5Config(
            core=self.core.replace("switch1.", f"switch{index}."),
            ruby_l1_controller=self.ruby_l1_controller.replace(
                "l1_controllers1.", f"l1_controllers{index}."),
            ruby_llc_cache=self.ruby_llc_cache,
        )


@dataclass(frozen=True)
class MetricDefinition:
    id: str
    pmu: str
    gem5: str
    scope: str


def register(events):
    """Resolve Intel names against model selectors and their measured scope."""
    roots = {"core": Gem5Config.core, "private": Gem5Config.ruby_l1_controller,
             "llc": Gem5Config.ruby_llc_cache,
             "m2m": M2M_ROOT + "0.",
             "board": "board.", "network": "board.cache_hierarchy.ruby_system.network.",
             "global": ""}
    catalog = events["declarations"]
    events["gem5"] = {}
    for owner, entries in catalog.items():
        for name, metadata in entries.items():
            path = memory_paths(name)[0] if owner == "memory" else roots[owner] + name
            if path in events["gem5"]:
                raise ValueError(f"duplicate gem5 statistic: {path}")
            events["gem5"][path] = metadata

    # Strip only known component prefixes. A suffix match would admit
    # similarly named model diagnostics and synthetic counter masks.
    metrics = {}
    paths = {"core": ("", "mmu.itb.", "mmu.itb.walker.", "mmu.dtb.", "mmu.dtb.walker."),
             "private": ("L2cache.", "Dcache."), "llc": ("",), "memory": ("",),
             "m2m": ("",)}
    for owner, prefixes in paths.items():
        source = "uncore" if owner in ("llc", "memory", "m2m") else "pmu"
        template = "{controller}" if owner == "private" else "{" + owner + "}"
        for name in catalog.get(owner, {}):
            for prefix in prefixes:
                if not name.startswith(prefix):
                    continue
                identity = name[len(prefix):]
                if identity not in events[source] or identity in events["experimental_uncore"]:
                    continue
                if identity in metrics:
                    raise ValueError(f"ambiguous gem5 registration: {identity}")
                scope = "core" if source == "pmu" else "socket"
                metrics[identity] = MetricDefinition(identity, identity, template + name, scope)
    return metrics


def selection(catalog, metrics, baseline, requests, *, implicit=False):
    """Bind qualified names to relative board statistics before boot."""
    groups = {owner: set() for owner in catalog}
    unmatched = []
    for request in requests:
        name, _, scope = request.partition("@")
        if name in ("baseline", "pmu") and not implicit:
            if scope:
                raise ValueError(f"unsupported group scope: {request}")
            for event in (baseline if name == "baseline" else metrics):
                _bind(groups, catalog, metrics, event)
        elif implicit and (name not in metrics or scope and
                           (scope != "workers" or name not in SOURCE_TOR)):
            unmatched.append(request)
        else:
            _bind(groups, catalog, metrics, request)
    return {"events": {owner: sorted(names) for owner, names in groups.items()},
            "unmatched": sorted(set(unmatched))}


def _bind(groups, catalog, metrics, request):
    name, _, scope = request.partition("@")
    if name in metrics and not scope:
        selector = metrics[name].gem5
    elif scope == "workers" and name in SOURCE_TOR and name in metrics:
        selector = SOURCE_TOR[name]
    else:
        owner, _, key = request.partition(":")
        if not scope and key in catalog.get(owner, {}) and not key.endswith("_GAP"):
            groups[owner].add(key)
            return
        raise ValueError(f"unknown or unsupported gem5 statistic: {request}")
    owner, key = selector[1:].split("}", 1)
    groups["private" if owner == "controller" else owner].add(key)


def covers(windows, observation, cores):
    names = set().union(*(fields.keys() for fields in windows.values()))
    selected = observation["events"]
    if any(field["status"] != "ok" for window in windows.values() for field in window.values()):
        return False
    for owner, prefix in (("board", "board."), ("global", ""),
                          ("network", "board.cache_hierarchy.ruby_system.network.")):
        if any(prefix + name not in names for name in selected.get(owner, ())):
            return False
    config = Gem5Config()
    for i in range(1, cores + 1):
        local = config.for_core(i)
        for owner, prefix in (("core", local.core), ("private", local.ruby_l1_controller)):
            if any(prefix + event not in names for event in selected[owner]):
                return False
    for event in selected["llc"]:
        if any(config.ruby_llc_cache.replace("controllers00.", f"controllers{i:02d}.") + event
               not in names for i in range(52)):
            return False
    return all(names.issuperset(memory_paths("{" + owner + "}" + name))
               for owner in ("memory", "m2m") for name in selected[owner])
