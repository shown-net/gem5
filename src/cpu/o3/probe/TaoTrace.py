# SPDX-License-Identifier: BSD-3-Clause
"""Marker window control and optional retirement traces."""

from m5.objects.Probe import ProbeListenerObject
from m5.params import Param, VectorParam
from m5.SimObject import PyBindMethod


class TaoTrace(ProbeListenerObject):
    type = "TaoTrace"
    cxx_class = "gem5::o3::TaoTrace"
    cxx_header = "cpu/o3/probe/tao_trace.hh"

    cxx_exports = [
        PyBindMethod("startMarkerCapture"),
        PyBindMethod("selectMarkerWindow"),
        PyBindMethod("resumeMarkerHandoff"),
    ]

    marker_pc = Param.Addr(0, "CPU calibration Marker PC")
    marker_pc_trace_file = Param.String("", "Committed PC protobuf stream")
    branch_observation = Param.Bool(False, "Observe retired conditional branches")
    marker_branch_trace_file = Param.String("", "Committed branch protobuf stream")
    marker_worker = Param.Unsigned(0, "Worker ordinal in the core-window contract")
    marker_begin_pcs = VectorParam.Addr([], "Fixed-work BEGIN NOP PCs in worker order")
    marker_end_pcs = VectorParam.Addr([], "Fixed-work END NOP PCs in worker order")
    marker_workids = VectorParam.UInt64([], "Fixed-work identities in worker order")
    marker_observed_cpus = VectorParam.BaseCPU(
        [], "O3 cores observed in the same commit-point Marker window"
    )
    marker_stat_names = VectorParam.String([], "Selected Marker statistics")
