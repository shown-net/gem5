# SPDX-License-Identifier: BSD-3-Clause
"""Runtime inputs for the fixed gem5 model and observation."""
import argparse
import json
from pathlib import Path
from types import SimpleNamespace


def parse_run(argv=None):
    parser = argparse.ArgumentParser()
    parser.add_argument("workflow", choices=("boot", "kernel"))
    parser.add_argument("--tables", type=Path, default=Path(__file__).resolve().parent)
    parser.add_argument("--model", type=json.loads, required=True)
    parser.add_argument("--observation", type=json.loads)
    parser.add_argument("--stats-identity", type=json.loads, default={})
    parser.add_argument("--fs-kernel", default="")
    parser.add_argument("--fs-initrd", default="")
    parser.add_argument("--fs-root-image", default="")
    parser.add_argument("--fs-root-partition", default="")
    parser.add_argument("--fs-root-uuid", required=True)
    parser.add_argument("--fs-checkpoint", default="")
    phase = parser.add_mutually_exclusive_group(required=True)
    phase.add_argument("--save-checkpoint", default="")
    phase.add_argument("--restore-marker-handoff", action="store_true")
    parser.add_argument("--checkpoint-base", default="")
    parser.add_argument("--takeover", choices=("handoff", "cold", "both"),
                        default="handoff")
    readfile = parser.add_mutually_exclusive_group()
    readfile.add_argument("--readfile-command", default="")
    readfile.add_argument("--readfile-archive")
    for endpoint in ("start", "end", "complete", "exec"):
        parser.add_argument(f"--marker-{endpoint}-pc", type=lambda value: int(value, 0), default=0)
    parser.add_argument("--capture-ftc", action="store_true")
    parser.add_argument("--ftc-stage", choices=("marker", "observe", "capture"),
                        default="capture")
    parser.add_argument("--marker-copies", action="store_true")
    parser.add_argument("--kvm-cpus", default="")
    parser.add_argument("--num-cores", type=int, required=True)
    values = vars(parser.parse_args(argv))
    if values["save_checkpoint"]:
        cpus = [int(v) for v in values["kvm_cpus"].split(",") if v]
        if len(cpus) != values["num_cores"] or len(set(cpus)) != len(cpus):
            parser.error("KVM requires a distinct host CPU per guest vCPU")
        values["kvm_cpus"] = cpus
    elif values["kvm_cpus"]:
        parser.error("CPU restore does not use KVM threads")
    if values["workflow"] == "boot" and not values["save_checkpoint"]:
        parser.error("boot requires --save-checkpoint")
    if values["workflow"] == "kernel" and not values["fs_checkpoint"]:
        parser.error("kernel requires a boot or HANDOFF checkpoint")
    preparing = values["workflow"] == "kernel" and values["save_checkpoint"]
    takeover = values["takeover"]
    if takeover == "both" and not preparing:
        parser.error("both stops require preparation")
    if takeover != "handoff":
        if (values["workflow"] != "kernel" or values["num_cores"] != 2
                or values["marker_copies"] or values["marker_exec_pc"]
                or values["capture_ftc"] or not values["marker_start_pc"]
                or not values["marker_end_pc"]):
            parser.error("START requires one in-process worker and stats only")
        if not preparing and values["observation"] is None:
            parser.error("START restore requires a statistics observation")
    if bool(preparing) != bool(values["readfile_archive"]):
        parser.error("only HANDOFF preparation requires --readfile-archive")
    return SimpleNamespace(**values)
