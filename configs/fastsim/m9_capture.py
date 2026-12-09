# SPDX-License-Identifier: BSD-3-Clause
"""Compute-ready rate workload capture on the v26 SPR profile."""

import argparse
import hashlib
import importlib.util
import json
import sys
from pathlib import Path
from types import SimpleNamespace


def arguments():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--fastsim-root", type=Path, required=True)
    parser.add_argument("--calibration-root", type=Path)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--initrd", type=Path)
    parser.add_argument("--disk-root-partition", default="1")
    parser.add_argument("--workload-binary", type=Path, required=True)
    parser.add_argument("--workload-args", default="")
    parser.add_argument("--participant-cores", type=int, dest="omp_threads", required=True)
    parser.add_argument("--rate-copies", type=int, required=True)
    parser.add_argument("--rate-launcher", type=Path, required=True)
    parser.add_argument("--rate-serial-init", action="store_true")
    parser.add_argument("--rate-private-cwd", action="store_true")
    parser.add_argument("--housekeeping-cpu", type=int)
    parser.add_argument("--input-file", action="append", type=Path, default=[])
    parser.add_argument("--input-archive", action="append", type=Path, default=[])
    parser.add_argument("--prepare-workload-args", default="")
    parser.add_argument("--staging-size", choices=("512m", "1g", "2g"), default="512m")
    parser.add_argument("--mem-size", default="2GiB")
    parser.add_argument("--x86-large-memory", action="store_true")
    parser.add_argument("--thread-state", action="store_true")
    parser.add_argument("--task-clock", action="store_true")
    parser.add_argument("--scheduler-profile", type=Path)
    parser.add_argument("--compute-entry-pc", type=lambda value: int(value, 0), required=True)
    parser.add_argument("--warmup-insts", type=int, required=True)
    parser.add_argument("--functional-user-target", type=int, default=10_000_000)
    parser.add_argument("--functional-translation-origins", action="store_true")
    parser.add_argument("--kvm-quantum-us", type=float, default=1000)
    parser.add_argument("--max-ticks", type=int, default=0)
    parser.add_argument("--checkpoint-phase", choices=("compute-ready",), required=True)
    parser.add_argument("--checkpoint-only", action="store_true")
    checkpoint = parser.add_mutually_exclusive_group(required=True)
    checkpoint.add_argument("--save-checkpoint", type=Path, dest="save_boot_checkpoint")
    checkpoint.add_argument("--restore-checkpoint", type=Path, dest="restore_boot_checkpoint")
    parser.add_argument("--fst-container", action="store_true")
    parser.add_argument("--fst-container-verify-v7", action="store_true")
    parser.set_defaults(
        trace_subdir="tao_trace", trace_format="fst-container",
        functional_sync=False, functional_asid_static_map=True,
        extra_cores=0, omp_proc_bind="", omp_places="", omp_wait_policy="", warmup_steps=None,
        skip_workload_validation=False, rate_quiet_ready=True,
    )
    args = parser.parse_args()
    if args.checkpoint_only != bool(args.save_boot_checkpoint):
        parser.error("--checkpoint-only requires --save-checkpoint")
    if not 1 <= args.omp_threads <= 16 or args.rate_copies != args.omp_threads:
        parser.error("use one rate copy per participant core")
    if (args.max_ticks < 0 or args.kvm_quantum_us <= 0 or args.warmup_insts <= 0
        or not 0 < args.compute_entry_pc < 1 << 64
        or not 0 < args.functional_user_target < 1 << 64):
        parser.error("invalid compute entry, warmup, clock quantum or capture target")
    if not (args.thread_state and args.task_clock and args.scheduler_profile):
        parser.error("M9 rate capture requires the audited scheduler profile and task clock")
    return args


def load_guest_helper(path):
    spec = importlib.util.spec_from_file_location("fastsim_rate_guest", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def write_json(path, document):
    path.write_text(json.dumps(document, indent=2) + "\n")


def main():
    args = arguments()
    import m5
    from gem5.resources.resource import DiskImageResource, KernelResource
    from m5.objects import FstCapture, PcCountTrackerManager
    from m5.params import PcCountPair
    from m5.util.convert import toMemorySize

    fastsim_root = args.fastsim_root.resolve()
    calibration_root = args.calibration_root or (
        fastsim_root.parents[1] / "calibration" / "cpu_microarchitecture"
    )
    sys.path[:0] = [str(calibration_root.resolve()), str(fastsim_root / "tools")]
    from spec_rate_checkpoint import RateCheckpointFlow, sha256, validate_receipt, write_receipt
    from src.collection.gem5.models.ruby_board import MICROARCHITECTURE_CONFIG, build_model
    from src.config.environment import resolve_environment

    if toMemorySize(args.mem_size) > 3 * 2**30 and not args.x86_large_memory:
        raise ValueError("guest memory above the PCI hole requires --x86-large-memory")
    guest_helper_path = fastsim_root / "scripts" / "run_gem5_sync_probe.py"
    guest = load_guest_helper(guest_helper_path)
    guest.validate_rate_options(args)
    thread_params, scheduler = guest.thread_state_profile(
        args.scheduler_profile, args.kernel, task_clock=True,
    )
    marker = guest.static_marker_identity(
        args.workload_binary, "fastsim_wait_marker", "fastsim-wait-marker-v1", weak_only=True,
    )
    boot_script = guest.boot_script(args)
    environment = resolve_environment()
    workload_sha = sha256(args.workload_binary)
    kernel_sha = sha256(args.kernel)
    disk_sha = sha256(args.disk)
    identity = dict(
        phase="compute-ready", gem5_sha256=sha256(Path("/proc/self/exe")),
        launcher_source_sha256=sha256(Path(__file__)),
        workload_sha256=workload_sha, kernel_sha256=kernel_sha, disk_sha256=disk_sha,
        initrd_sha256=sha256(args.initrd) if args.initrd else None,
        readfile_sha256=hashlib.sha256(boot_script.encode()).hexdigest(),
        scheduler_profile=scheduler["profile_id"],
        profile_sha256=sha256(MICROARCHITECTURE_CONFIG),
        instructions_sha256=sha256(MICROARCHITECTURE_CONFIG.with_name("instructions.yaml")),
        environment=environment, mem_size=args.mem_size, participants=args.omp_threads,
        disk_root_partition=args.disk_root_partition, kvm_quantum_us=args.kvm_quantum_us,
    )
    if args.restore_boot_checkpoint:
        receipt = args.restore_boot_checkpoint / "fastsim-checkpoint.json"
        validate_receipt(args.restore_boot_checkpoint, json.loads(receipt.read_text()), identity)
    elif args.save_boot_checkpoint.exists():
        raise ValueError(f"refusing to overwrite {args.save_boot_checkpoint}")

    outdir = Path(m5.options.outdir).resolve()
    trace_dir = outdir / args.trace_subdir
    # Select one board/profile for both checkpoint creation and replay.
    run = SimpleNamespace(num_cores=args.omp_threads, workflow="rate",
                          model={"environment": environment})
    board = build_model(run, cache_protocol="mesif",
                        system={"mem_size": args.mem_size, "housekeeping_o3": True})
    kernel = KernelResource(local_path=str(args.kernel.resolve()))
    disk = DiskImageResource(local_path=str(args.disk.resolve()),
                             root_partition=args.disk_root_partition)
    board.set_kernel_disk_workload(kernel=kernel, disk_image=disk,
                                   readfile_contents=boot_script, exit_on_work_items=False)
    if args.initrd:
        board.workload.initrd = str(args.initrd.resolve())
    processor = board.get_processor()
    cores = processor._switchable_cores["switch"]
    trackers = []
    if not args.checkpoint_only:
        trace_dir.mkdir()
        probe_options = dict(
            output_dir=str(trace_dir), participant_count=args.omp_threads,
            common_user_target=args.functional_user_target,
            begin_pcs=[], end_pcs=[], work_ids=[], functional_retirement=True,
            thread_state_marker_pc=marker["marker_pc"], functional_task_clock=True,
            mirror=args.fst_container_verify_v7,
            functional_translation_origins=args.functional_translation_origins,
            **thread_params,
        )
        for index, wrapper in enumerate(cores):
            cpu = wrapper.get_simobject()
            cpu.fst_probe = FstCapture(manager=cpu, core=index, **probe_options)
            targets = [PcCountPair(args.compute_entry_pc, 1)]
            tracker = PcCountTrackerManager(targets=targets)
            wrapper.add_pc_tracker_probe(targets, tracker)
            trackers.append(tracker)
    request = dict(
        schema="fastsim-spr-collection-request-v1", participant_core_ids=list(range(args.omp_threads)),
        arguments=vars(args), scheduler_identity=scheduler,
        binary_identity=dict(binary=str(args.workload_binary), binary_sha256=workload_sha,
                             thread_state_marker_pc=marker["marker_pc"],
                             thread_state_marker_abi=marker["marker_abi"]),
        kernel=dict(path=str(args.kernel), sha256=kernel_sha),
        disk=dict(path=str(args.disk), root_partition=args.disk_root_partition),
        staged_checkpoint=dict(phase="compute-ready", restored=bool(args.restore_boot_checkpoint),
                               identity=identity,
                               receipt_sha256=sha256(receipt) if args.restore_boot_checkpoint else None),
    )
    request["arguments"] = json.loads(json.dumps(request["arguments"], default=str))
    write_json(outdir / "sync-run-request.json", request)

    root = board._pre_instantiate()
    if args.restore_boot_checkpoint:
        for core in processor.get_cores():
            core.get_simobject().eventq_index = 0
        root.sim_quantum = 0
        m5.instantiate(str(args.restore_boot_checkpoint.resolve()))
    else:
        if args.omp_threads > 1:
            root.sim_quantum = m5.ticks.fromSeconds(args.kvm_quantum_us * 1e-6)
        m5.instantiate()
    board._post_instantiate()
    if args.restore_boot_checkpoint:
        from m9_profile import write_profile

        write_profile(trace_dir / "uarch_profile.json", board, cores,
                      config_ini=outdir / "config.ini")
        simulation = m5._simulate_module
        tick = m5.curTick()
        if (not simulation.need_startup or not simulation._drain_manager.isDrained()
            or any(int(obj.eventq_index) != 0 for obj in root.descendants())):
            raise RuntimeError("compute-ready restore did not start drained on one event queue")
        processor.switch(restored_before_first_tick=True)
        if m5.curTick() != tick or not simulation.need_startup:
            raise RuntimeError("compute-ready handoff advanced the guest")

    flow = RateCheckpointFlow("compute-ready", bool(args.restore_boot_checkpoint))
    released = armed = measuring = False
    while True:
        remaining = args.max_ticks - m5.curTick()
        if args.max_ticks and remaining <= 0:
            raise RuntimeError("rate capture reached its tick limit")
        event = m5.simulate(remaining) if args.max_ticks else m5.simulate()
        cause = event.getCause()
        if cause == "checkpoint":
            action = flow.checkpoint()
            if action == "save" and args.checkpoint_only:
                m5.checkpoint(str(args.save_boot_checkpoint.resolve()))
                write_receipt(args.save_boot_checkpoint, identity)
                write_json(outdir / "sync-run-result.json",
                           dict(checkpoint_saved=True, tick=int(m5.curTick())))
                return
            if action == "switch" and args.restore_boot_checkpoint:
                released = True
            elif action != "continue":
                raise RuntimeError(f"unexpected rate launcher checkpoint: {action}")
        elif cause == "a thread reached the max instruction count" and armed and not measuring:
            m5.stats.reset()
            cores[0].get_simobject().fst_probe.startFunctionalMeasurement()
            measuring = True
        elif cause == "FST team END" and measuring:
            break
        elif cause != "simpoint starting point found":
            raise RuntimeError(f"rate capture stopped before its requested boundary: {cause}")
        if (released and not armed
            and all(tracker.getPcCount(args.compute_entry_pc) > 0 for tracker in trackers)):
            cores[0].get_simobject().scheduleInstStopAnyThread(args.warmup_insts)
            armed = True

    write_json(outdir / "sync-run-result.json",
               dict(common_end=True, measurement_open=True, tick=int(m5.curTick())))
    from finalize_gem5_fst_container import seal_capture

    receipt = seal_capture(outdir, verify=args.fst_container_verify_v7)
    print(f"FST capture published at {receipt['container']}")
