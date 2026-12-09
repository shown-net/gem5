# SPDX-License-Identifier: BSD-3-Clause

from m5.objects.Probe import ProbeListenerObject
from m5.params import Param, VectorParam
from m5.SimObject import PyBindMethod


class FstCapture(ProbeListenerObject):
    type = "FstCapture"
    cxx_class = "gem5::o3::FstCapture"
    cxx_header = "cpu/o3/probe/fst_capture.hh"
    cxx_exports = [
        PyBindMethod("startFunctionalMeasurement"),
        PyBindMethod("startTeamCapture"),
        PyBindMethod("finishTeamCapture"),
    ]

    core = Param.Unsigned("Physical stream ordinal")
    output_dir = Param.String("Fresh container payload directory")
    mirror = Param.Bool(False, "Retain same-source v7 witness members")
    reference_only = Param.Bool(False, "Count the same window without FST I/O")
    marker_team = Param.Bool(False, "Use the CPU calibration Team Marker")
    functional_retirement = Param.Bool(
        False, "Emit functional retirement, frontend and static UOP facts"
    )
    functional_translation_origins = Param.Bool(
        False, "Bind data translation origins separately from retirement ASIDs"
    )
    thread_state_marker_pc = Param.Addr(0, "Committed fastsim_wait_marker PC")
    functional_task_clock = Param.Bool(
        False, "Observe native task cycles at the audited lifecycle cuts"
    )
    scheduler_account_out_pc = Param.Addr(0, "Audited task account-out PC")
    scheduler_account_in_pc = Param.Addr(0, "Audited task account-in PC")
    scheduler_switch_pc = Param.Addr(0, "Audited __switch_to_asm entry PC")
    scheduler_wakeup_pc = Param.Addr(0, "Audited trace_sched_wakeup entry PC")
    scheduler_pid_offset = Param.Unsigned(0, "Audited task_struct PID offset")
    scheduler_state_offset = Param.Unsigned(0, "Audited task_struct state offset")
    scheduler_current_task_gs_offset = Param.Unsigned(
        0, "Audited per-CPU GS displacement of current_task"
    )
    scheduler_profile_id = Param.String("", "SHA256 identity of scheduler profile")
    scheduler_kernel_sha256 = Param.String("", "SHA256 of the audited kernel ELF")
    common_user_target = Param.UInt64(
        0, "Close every stream when the first worker retires this many user records"
    )
    participant_count = Param.Unsigned(
        0, "Number of streams for Team Marker or an external measurement"
    )
    begin_pcs = VectorParam.Addr([], "Worker BEGIN PCs in physical core order")
    end_pcs = VectorParam.Addr([], "Worker END PCs in physical core order")
    work_ids = VectorParam.UInt64([], "Worker work IDs in physical core order")
    syscall_numbers = VectorParam.UInt64([], "Selected Linux syscall numbers")
    syscall_arg_counts = VectorParam.Unsigned([], "Valid argument counts")
