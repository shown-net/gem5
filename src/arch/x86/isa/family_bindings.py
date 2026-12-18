# SPDX-License-Identifier: BSD-3-Clause
"""Generate x86 family constructors and action validation from ISA branches."""
import json


class FamilyBindings:
    def __init__(self):
        self.functions = []
        self.families = {}
        self.ordered_roles = {}
        self.iform_roles = {}
        self.iclass_roles = {}

    def instruction(self, fmt, name, Name, vars):
        semantic_roles = None
        direct_formats = {"BasicOperate", "CPUIDInst", "SyscallInst",
                          "NopInst", "MonitorInst", "MwaitInst",
                          "FailUnimpl", "WarnUnimpl"}
        semantic_block = vars.get("allBlocks") if fmt in {
            "StringInst", "StringTestInst"} else vars.get("blocks")
        if (semantic_block is not None and
            semantic_block.semantic_roles_seen and
            semantic_block.semantic_roles_complete):
            semantic_roles = {kind: {width: set(value) for width, value in widths.items()}
                              for kind, widths in semantic_block.semantic_roles.items()}
            # Other paths in these formats may yield an architectural
            # DecodeFault, MicroFault, or Unknown rather than a macroop.
            # Retaining their names is conservative, never a timing claim.
            for widths in semantic_roles.values():
                for values in widths.values():
                    values.update(("fault", "unknown", Name))
        elif fmt in direct_formats:
            semantic_roles = {kind: {width: {name, Name} for width in (1, 2, 4, 8)}
                              for kind in ("reg", "mem")}
        elif fmt == "Unknown":
            semantic_roles = {kind: {width: {"unknown"} for width in (1, 2, 4, 8)}
                              for kind in ("reg", "mem")}
        ordered = getattr(semantic_block, "ordered_roles", {})
        return semantic_roles, ordered, Name

    @staticmethod
    def merge(a, b):
        if a is None or b is None or a[0] is None or b[0] is None:
            return None
        roles = {kind: {w: a[0][kind][w] | b[0][kind][w] for w in (1, 2, 4, 8)}
                 for kind in ("reg", "mem")}
        return roles, {}, None

    def record(self, labels, code):
        roles, ordered, name = code.metadata or (None, {}, None)
        classes = [label.strip()[5:-1] for label in labels
                   if label.startswith("case XED_ICLASS_")]
        if classes:
            function = "bind_" + classes[0].removeprefix("XED_ICLASS_")
            self.functions.append(
                "static StaticInstPtr %s(const ExtMachInst &machInst) {\n"
                "    using namespace X86ISAInst;\n%s\n"
                "    GEM5_UNREACHABLE;\n}\n" % (function, code.decode_block))
            for key in classes:
                if key in self.families:
                    raise ValueError("duplicate x86 family " + key)
                self.families[key] = function
                # Use the actual ISA labels, including aliases and LOCK
                # variants. Ordinary RMW forms admit both functional paths.
                for (locked, shape), widths in ordered.items():
                    if key.endswith("_LOCK") and not locked:
                        continue
                    target = self.ordered_roles.setdefault(
                        (key, shape), {w: set() for w in (1, 2, 4, 8)})
                    for width, values in widths.items():
                        target[width].update(values)
                        target[width].update(("fault", "unknown", name))
        for label in labels:
            if label.startswith("case XED_IFORM_"):
                registry = self.iform_roles
            elif label.startswith("case XED_ICLASS_"):
                registry = self.iclass_roles
            else:
                continue
            if not label.rstrip().endswith(":"):
                continue
            key = label.strip()[len("case "):-1]
            # Any duplicate declaration leaves the identity unclassified.
            registry[key] = (
                None if key in registry or roles is None
                else {kind: {width: set(value) for width, value in widths.items()}
                      for kind, widths in roles.items()})

        # The family constructor replaces this entire case. Only the
        # explicit default (special forms and faults) remains in decodeInst.
        return bool(classes)

    def emit(self):
        entries, class_entries, ordered_entries, interned = [], [], [], {}
        def intern(roles):
            names = tuple(sorted(roles))
            if names not in interned:
                interned[names] = len(interned)
            return interned[names]
        for form, roles in sorted(self.iform_roles.items()):
            if roles is None:
                continue
            indexes = [intern(roles[kind][width])
                       for kind in ("reg", "mem") for width in (1, 2, 4, 8)]
            entries.append("{ %s, { %s } }," %
                           (form, ", ".join(map(str, indexes))))
        for iclass, roles in sorted(self.iclass_roles.items()):
            if roles is None:
                continue
            indexes = [intern(roles[kind][width])
                       for kind in ("reg", "mem") for width in (1, 2, 4, 8)]
            class_entries.append("{ %s, { %s } }," %
                                 (iclass, ", ".join(map(str, indexes))))
        for (iclass, signature), roles in sorted(
                self.ordered_roles.items()):
            indexes = [intern(roles[width]) for width in (1, 2, 4, 8)]
            ordered_entries.append("{ %s, %s, { %s } }," %
                                   (iclass, json.dumps(signature), ", ".join(map(str, indexes))))
        if len(interned) > 65536:
            raise ValueError("too many x86 semantic role sets for uint16_t")
        names = [""] * len(interned)
        for values, index in interned.items():
            names[index] = json.dumps("\n".join(values))
        role_function = """
using namespace gem5;
namespace {
struct GeneratedActionRoles {
    unsigned key;
    uint16_t roleSet[8];
};
constexpr std::string_view generatedRoleSets[] = { %s };
constexpr GeneratedActionRoles generatedRoleEntries[] = {
%s
};
constexpr GeneratedActionRoles generatedClassRoleEntries[] = {
%s
};
struct GeneratedOrderedRoles {
    unsigned iclass;
    std::string_view shape;
    uint16_t roleSet[4];
};
constexpr GeneratedOrderedRoles generatedOrderedRoles[] = {
%s
};
bool generatedContains(std::string_view list, std::string_view action)
{
    while (!list.empty()) {
        const auto end = list.find('\\n');
        if (list.substr(0, end) == action) return true;
        if (end == std::string_view::npos) break;
        list.remove_prefix(end + 1);
    }
    return false;
}
}
int X86ISA::generatedActionMembership(unsigned iform, unsigned iclass,
                                      unsigned addressKinds, const std::vector<std::string> &shapes,
                                      unsigned width, std::string_view action)
{
    static const auto index = [] {
        std::array<const GeneratedActionRoles *, XED_IFORM_LAST> result{};
        for (const auto &entry : generatedRoleEntries)
            if (entry.key < result.size()) result[entry.key] = &entry;
        return result;
    }();
    static const auto classes = [] {
        std::array<const GeneratedActionRoles *, XED_ICLASS_LAST> result{};
        for (const auto &entry : generatedClassRoleEntries)
            if (entry.key < result.size()) result[entry.key] = &entry;
        return result;
    }();
    unsigned first = 0, last = 4;
    if (width) {
        switch (width) {
          case 1: first = 0; break; case 2: first = 1; break;
          case 4: first = 2; break; case 8: first = 3; break;
          default: return -1;
        }
        last = first + 1;
    }
    const GeneratedActionRoles *roles = iform < index.size() ? index[iform] : nullptr;
    if (!roles && !shapes.empty()) {
        bool known = false;
        for (const auto &entry : generatedOrderedRoles) {
            if (entry.iclass != iclass ||
                std::find(shapes.begin(), shapes.end(), entry.shape) == shapes.end())
                continue;
            known = true;
            for (unsigned w = first; w < last; ++w)
                if (generatedContains(generatedRoleSets[entry.roleSet[w]], action))
                    return 1;
        }
        if (known) return 0;
    }
    if (!roles && iclass < classes.size()) roles = classes[iclass];
    if (!addressKinds || addressKinds > 3 || !roles)
        return -1;
    for (unsigned branch = 0; branch < 2; ++branch) {
        if (!(addressKinds & (1u << branch))) continue;
        for (unsigned w = first; w < last; ++w)
            if (generatedContains(generatedRoleSets[roles->roleSet[branch * 4 + w]],
                                  action)) return 1;
    }
    return 0;
}
""" % (", ".join(names), "\n".join(entries), "\n".join(class_entries),
       "\n".join(ordered_entries))
        return role_function + """
namespace gem5::X86ISA {
namespace {
%s
}
FamilyBuilder
familyBuilder(unsigned iclass)
{
    switch (iclass) {
%s
      default: return nullptr;
    }
}
} // namespace gem5::X86ISA
""" % ("".join(self.functions), "\n".join(
            "      case %s: return %s;" % entry
            for entry in sorted(self.families.items())))
