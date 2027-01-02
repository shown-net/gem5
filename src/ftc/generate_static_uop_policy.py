# SPDX-License-Identifier: BSD-3-Clause
"""Bind static operand and instruction facts to their producer source."""

import hashlib
from pathlib import Path

POLICY_FILES = (
    "src/ftc/scheduler.hh",
    "src/ftc/scheduler.cc",
    "src/arch/x86/decoder.cc",
    "src/arch/x86/decoder.hh",
    "src/arch/x86/pagetable_walker.cc",
    "src/arch/x86/pcstate.hh",
    "src/arch/x86/tlb.cc",
    "src/cpu/simple/atomic.cc",
    "src/cpu/simple/noncaching.cc",
    "src/arch/x86/faults.hh",
    "src/cpu/simple/atomic.hh",
    "src/cpu/simple/base.cc",
    "src/cpu/simple/atomic_observer.hh",
    "src/ftc/instruction.hh",
    "src/ftc/FstCapture.py",
    "src/ftc/fst_address_observation.hh",
    "src/ftc/fst_capture.cc",
    "src/ftc/fst_span.hh",
    "src/ftc/fst_memory_requests.hh",
    "src/ftc/fst_instruction_translations.hh",
    "src/ftc/fst_retirement.hh",
    "src/mem/request.hh",
    "src/ftc/generate_static_uop_policy.py",
    "src/cpu/reg_class.hh",
    "src/cpu/static_inst.hh",
    "src/mem/functional_translation.hh",
    "src/ftc/fst_dynamic_translation_writer.hh",
    "src/mem/translation_facts.hh",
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
        "namespace gem5::ftc::fst {\n"
        "inline constexpr std::array<std::uint8_t, 32> "
        "kStaticUopPolicySha256{\n    " + literal + "};\n"
        "}\n"
    )
