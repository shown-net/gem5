# SPDX-License-Identifier: BSD-3-Clause
"""Resolve the SPR model from explicit board inputs and timing leaves."""

from pathlib import Path

import yaml


def load_yaml(path: Path):
    class UniqueLoader(yaml.SafeLoader):
        pass

    def mapping(loader, node):
        names = set()
        for key_node, _ in node.value:
            if key_node.tag == "tag:yaml.org,2002:merge":
                continue
            key = loader.construct_object(key_node)
            if key in names:
                raise ValueError(f"duplicate YAML definition: {key} in {path}")
            names.add(key)
        loader.flatten_mapping(node)
        return loader.construct_mapping(node)

    UniqueLoader.add_constructor(yaml.resolver.BaseResolver.DEFAULT_MAPPING_TAG, mapping)
    payload = yaml.load(path.read_text(encoding="utf-8"), Loader=UniqueLoader) or {}
    if not isinstance(payload, dict):
        raise ValueError(f"YAML root must be a mapping: {path}")
    return payload


def normalize_instruction_widths(values):
    """Use the same keys for YAML widths and their JSON representation."""
    if "instructions" not in values:
        return values
    normalized = dict(values)
    instructions = {}
    for form, entries in values["instructions"].items():
        result = {}
        for key, value in entries.items():
            text = str(key)
            canonical = str(int(text)) if text.isdigit() else key
            if canonical in result:
                raise ValueError(f"{form}: duplicate instruction width {canonical}")
            result[canonical] = value
        instructions[form] = result
    normalized["instructions"] = instructions
    return normalized


def _override(defaults, changes, path=""):
    """A candidate can only change existing timing leaves."""
    if not isinstance(changes, dict):
        raise ValueError(f"{path} requires a mapping")
    seen = set()
    for name, value in changes.items():
        key = name
        if key not in defaults and str(key).isdigit():
            key = int(key)
        field = f"{path}.{key}" if path else str(key)
        if key in seen or key not in defaults:
            raise ValueError(f"unknown or duplicate dev parameter {field}")
        seen.add(key)
        current = defaults[key]
        if isinstance(current, dict):
            _override(current, value, field)
        elif type(value) is type(current):
            defaults[key] = value
        else:
            raise ValueError(f"invalid override for {field}")


def resolve_microarchitecture(parameters, platform, *, root):
    values = load_yaml(root / "microarchitecture.yaml")
    values.update(normalize_instruction_widths(
        load_yaml(root / "instructions.yaml")
    ))
    if parameters.keys() & {"isa", "kvm", "system"}:
        raise ValueError("a variant cannot change the shared boot platform")
    cache = parameters.get("cache", {})
    if isinstance(cache, dict) and cache.keys() & {"num_l3_banks", "l3_size", "l3_assoc"}:
        raise ValueError("a variant cannot change LLC capacity or bank count")
    _override(values, normalize_instruction_widths(parameters))
    # A 32-bit subchannel alone cannot distinguish 8 x4 from 4 x8.
    dram = values["memory"]["mem_ctrl"]["dram"]
    if (dram["devices_per_rank"], dram["device_bus_width"]) != (8, 4):
        raise ValueError("Spr8457C requires eight x4 devices per rank")
    values["system"].update(
        sys_clock=platform["core_frequency"],
        uncore_clock=platform["uncore_frequency"],
    )
    values["cache"].update(
        l3_assoc=platform["llc_ways"], l3_size=platform["llc_size"]
    )
    values["isa"]["tsc_frequency"] = platform["tsc_hz"]
    return values
