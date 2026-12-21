# SPDX-License-Identifier: BSD-3-Clause
"""Bind static operand and instruction facts to their producer source."""

import hashlib
from pathlib import Path

TRANSLATION_ORIGINS_VERSION = 3
STATIC_ORDERING_MAP_VERSION = 1
CORE_FUNCTIONAL_FACTS_VERSION = 2

POLICY_FILES = (
    "extras/ftc/scheduler.hh",
    "extras/ftc/scheduler.cc",
    "src/arch/x86/decoder.cc",
    "src/arch/x86/decoder.hh",
    "src/arch/x86/pagetable_walker.cc",
    "src/arch/x86/pcstate.hh",
    "src/arch/x86/tlb.cc",
    "src/cpu/o3/commit.cc",
    "src/cpu/o3/core_functional_facts.hh",
    "src/cpu/o3/dyn_inst.hh",
    "src/cpu/o3/fetch.cc",
    "src/cpu/o3/frontend_fetch.cc",
    "src/cpu/o3/frontend_record.cc",
    "src/cpu/o3/lsq.cc",
    "src/cpu/o3/rename.cc",
    "extras/ftc/FstCapture.py",
    "extras/ftc/fst_address_observation.hh",
    "extras/ftc/fst_capture.cc",
    "extras/ftc/retired_writers.hh",
    "src/cpu/o3/probe/fst_core_functional_facts.hh",
    "extras/ftc/fst_instruction_map.cc",
    "extras/ftc/fst_instruction_map.hh",
    "extras/ftc/fst_dependencies.hh",
    "src/mem/functional_architectural_boundaries.hh",
    "src/mem/functional_mmu_controls.hh",
    "src/mem/functional/fst_architectural_boundaries.hh",
    "src/mem/functional/fst_instruction_fetch.hh",
    "extras/ftc/fst_instruction_translations.hh",
    "src/mem/functional/fst_mmu_controls_v2.hh",
    "extras/ftc/fst_retirement.hh",
    "extras/ftc/fst_static_uops.hh",
    "extras/ftc/fst_store_requests.hh",
    "src/mem/request.hh",
    "extras/ftc/functional_store_pair.hh",
    "extras/ftc/generate_static_uop_policy.py",
    "src/cpu/o3/probe/retired_frontend_facts.hh",
    "src/cpu/reg_class.hh",
    "src/cpu/static_inst.hh",
    "src/mem/functional_translation.hh",
    "extras/ftc/fst_dynamic_translation_writer.hh",
    "src/mem/functional/fst_gzip_member.hh",
    "src/mem/functional/fst_translation_facts.hh",
)
POLICY_TREES = ("src/arch/x86/isa", "src/arch/x86/insts", "src/arch/x86/regs")


def policy_files(root):
    root = Path(root)
    files = set(POLICY_FILES)
    for tree in POLICY_TREES:
        directory = root / tree
        if not directory.is_dir():
            raise ValueError(f"missing static decoder source tree: {directory}")
        for path in directory.rglob("*"):
            if path.is_file() and path.suffix in (".isa", ".py", ".hh", ".cc"):
                files.add(path.relative_to(root).as_posix())
    return tuple(sorted(files))


def policy_digest(root):
    root = Path(root)
    digest = hashlib.sha256(b"fst-static-uop-policy-v1\0")
    for relative in policy_files(root):
        blob = (root / relative).read_bytes()
        digest.update(relative.encode() + b"\0")
        digest.update(len(blob).to_bytes(8, "little"))
        digest.update(blob)
    return digest.digest()


def write_header(root, target):
    literal = ", ".join(f"0x{byte:02x}" for byte in policy_digest(root))
    Path(target).write_text(
        "#pragma once\n#include <array>\n#include <cstdint>\n"
        "namespace fastsim::fst {\n"
        "inline constexpr std::array<std::uint8_t, 32> "
        "kStaticUopPolicySha256{\n    " + literal + "};\n"
        "}\n"
    )
