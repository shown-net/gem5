# SPDX-License-Identifier: BSD-3-Clause
"""Resolve calibrated service and edge values for the generated XED index."""

# Resolve the short names here. The pool sees the same service name
# whether an operation reaches it via an XED action or an ISA opcode.
ACTION_SERVICES = {
    "convert": "scalar_convert",
    "shuffle": "shuffle",
    "vector_add": "vector_add",
    "multiply": "integer_multiply",
    "double_shift": "double_shift",
    "alu": "integer_alu",
    "vector": "vector_alu",
}
NATIVE = ("load", "store_address", "store_data", "fp_divider", "fp_pipeline",
          "mmx_state", "integer_alu")
ACTION_ONLY = ("scalar_convert", "shuffle", "double_shift")


def _merge(base, override):
    result = base.copy()
    for key, value in override.items():
        if isinstance(value, dict) and key in result:
            value = _merge(result[key], value)
        result[key] = value
    return result


# Native actions can name a group for statistics (e.g. fp_pipeline).
# Their opcode still chooses the physical service at issue.
# A native fixed-latency grant and an explicit action can share a service.
UNITS = tuple(dict.fromkeys((*ACTION_SERVICES.values(), *NATIVE)))
NON_PIPELINED = ("integer_divide_step", "fp_long")


def _ports(context, ports):
    if (not isinstance(ports, list) or not ports or
            any(type(p) is not int or not 0 <= p < 12 for p in ports) or
            len(ports) != len(set(ports))):
        raise ValueError(f"{context}: invalid execution ports")
    return ports


def _cycles(context, value):
    if type(value) is not int or value < 1:
        raise ValueError(f"{context}: expected a positive cycle count")
    return value


def _compile(form, width, name, domain, params, services):
    key = f"{form}.{name}"
    rule = params.get(name, {})
    if not isinstance(rule, dict):
        raise ValueError(f"{key}: expected numeric timing fields")
    native = domain in NATIVE
    fields = {"ports", "interval", "publishAt"}
    if not native:
        fields.update(("executionCycles", "edgeLatencies"))
    if domain == "store_data":
        fields.add("foldedInputCycles")
    if domain == "alu":
        fields.update(("foldedInputCycles", "foldedIssueCycles"))
    if name == "scalar_convert":
        fields.add("sourceToResult")
    extra = rule.keys() - fields
    if extra:
        raise ValueError(f"{key}: unknown timing fields {sorted(extra)}")

    unit = domain if native else ACTION_SERVICES[domain]
    service = services.get(unit, {}) if native else services[unit]
    ports = [] if native else service["ports"]
    if "ports" in rule:
        ports = _ports(key, rule["ports"])
        if "ports" in service and not set(ports) <= set(service["ports"]):
            raise ValueError(f"{key}: port outside {domain}")
    interval = 0 if native else service.get("interval", 1)
    for field in ("foldedInputCycles", "foldedIssueCycles"):
        value = rule.get(field, 0)
        if type(value) is not int or value < 0:
            raise ValueError(f"{key}: invalid {field}")
    for field in ("interval", "publishAt", "executionCycles"):
        if field in rule:
            _cycles(f"{key}.{field}", rule[field])

    edges = rule.get("edgeLatencies", {})
    if "sourceToResult" in rule:
        # Only this path has a measured total and one unknown serial edge.
        if "edgeLatencies" in rule:
            raise ValueError(f"{key}: ambiguous sourceToResult")
        total = rule["sourceToResult"]
        tail = (params.get("scalar_merge", {}).get("edgeLatencies", {})
                .get("converted", {}).get("result"))
        if (type(total) is not int or type(tail) is not int or tail <= 0 or
                total - tail < rule.get("executionCycles", 1) or
                tail < params["scalar_merge"].get("executionCycles", 1)):
            raise ValueError(f"{key}: invalid conversion path")
        edges = {"source": {"converted": total - tail}}
    if not isinstance(edges, dict) or (not native and bool(edges) == ("publishAt" in rule)):
        raise ValueError(f"{key}: specify edges or a uniform result cycle")
    inputs, outputs, latencies = [], [], []
    for src, targets in edges.items():
        if not isinstance(src, str) or not src or not isinstance(targets, dict) or not targets:
            raise ValueError(f"{key}: invalid input role")
        for dst, delay in targets.items():
            if not isinstance(dst, str) or not dst:
                raise ValueError(f"{key}: invalid output role")
            inputs.append(src)
            outputs.append(dst)
            latencies.append(_cycles(key, delay))
    return dict(form=form, operandBytes=width, action=name, unit=UNITS.index(unit),
                nativeService=native, ports=ports, interval=rule.get("interval", interval),
                executionCycles=rule.get("executionCycles", 1),
                foldedInputCycles=rule.get("foldedInputCycles", 0),
                foldedIssueCycles=rule.get("foldedIssueCycles", 0),
                publishAt=rule.get("publishAt", 0),
                edgeInputs=inputs, edgeOutputs=outputs, edgeLatencies=latencies)


def resolve(services, families, instructions):
    """Compile numeric overrides once per board, before constructing cores."""
    missing = (set(ACTION_SERVICES.values()) | set(NON_PIPELINED)) - services.keys()
    if missing:
        raise ValueError(f"missing services {sorted(missing)}")
    physical = {}
    for name, service in services.items():
        required = {"ports", "interval"} if name in ACTION_ONLY else {"ports", "latency"}
        if required - service.keys() or service.keys() - required - {"interval"}:
            raise ValueError(f"{name}: invalid service fields")
        _ports(name, service["ports"])
        for field in ("latency", "interval"):
            if field in service:
                _cycles(name, service[field])
        if name not in ACTION_ONLY:
            physical[name] = dict(service)
            if name in NON_PIPELINED:
                physical[name]["pipelined"] = False

    from m5.xed_actions import CATALOG

    supported = {}
    for names, bindings in CATALOG.values():
        for family in names:
            supported.setdefault(family, set()).update(bindings)
    for family, defaults in families.items():
        if family not in supported or defaults.keys() - supported[family]:
            raise ValueError(f"{family}: unknown action or family")
    if instructions.keys() - CATALOG.keys():
        raise ValueError(f"unknown instruction forms {sorted(instructions.keys() - CATALOG.keys())}")

    actions = []
    for form, (names, bindings) in CATALOG.items():
        local, widths = {}, {}
        for key, value in instructions.get(form, {}).items():
            if str(key).isdigit():
                width = int(key)
                if width not in (1, 2, 4, 8) or width in widths:
                    raise ValueError(f"{form}: invalid or duplicate width {key}")
                widths[width] = value
            else:
                local[key] = value
        if local.keys() - bindings.keys():
            raise ValueError(f"{form}: unknown action in form override")
        defaults = {}
        for family in names:
            defaults = _merge(defaults, families.get(family, {}))
        defaults = _merge(defaults, local)
        for width in sorted({0} | widths.keys()):
            overrides = widths.get(width, {})
            if not bindings or overrides.keys() - bindings.keys():
                raise ValueError(f"{form}: invalid width or action {width}")
            params = _merge(defaults, overrides)
            for name, domain in bindings.items():
                actions.append(_compile(form, width, name, domain, params, services))
    return physical, actions


def install(cpus, actions):
    """Share resolved rules within one board. Each decoder indexes by XED form."""
    from m5.objects import X86InstructionAction

    # Group after applying every family, form and width override. Only
    # the form may differ. Compare all fields, including the ordered edges.
    by_action = {}
    for spec in actions:
        rule = spec.copy()
        form = rule.pop("form")
        variants = by_action.setdefault(rule["action"], [])
        for timing, forms in variants:
            if timing == rule:
                forms.append(form)
                break
        else:
            variants.append((rule, [form]))

    entries = [
        X86InstructionAction(form=forms, **timing)
        for variants in by_action.values()
        for timing, forms in variants
    ]
    # The first decoder parents the objects, the others reference them.
    for cpu in cpus:
        cpu.executionFUPool.instructionUnits = list(UNITS)
        for decoder in cpu.decoder:
            decoder.actions = entries
