# SPDX-License-Identifier: BSD-3-Clause
"""Marker window control."""

from m5.objects.Probe import ProbeListenerObject
from m5.params import NULL, Param, VectorParam
from m5.SimObject import PyBindMethod


class CalibrationMarker(ProbeListenerObject):
    type = "CalibrationMarker"
    cxx_class = "gem5::o3::CalibrationMarker"
    cxx_header = "cpu/o3/probe/calibration_marker.hh"

    cxx_exports = [
        PyBindMethod("holdMarkerHandoff"),
        PyBindMethod("resumeMarkerHandoff"),
        PyBindMethod("restoreWarmup"),
        PyBindMethod("seedHandoffLlc"),
    ]

    marker_start_pc = Param.Addr(0, "START LFENCE PC")
    marker_end_pc = Param.Addr(0, "END LFENCE PC")
    marker_complete_pc = Param.Addr(0, "Group COMPLETE NOP PC")
    marker_exec_pc = Param.Addr(0, "Post-exec address-space NOP, zero for in-process HANDOFF")
    marker_copies = Param.Bool(False, "Independent workload processes with a parent coordinator")
    marker_sampled = Param.Bool(False, "Sample on the coordinator window")
    marker_capture_stats = Param.Bool(True, "Capture statistics at Marker endpoints")
    marker_stat_names = VectorParam.String([], "Selected Marker statistics")
    marker_kernel_pcs = VectorParam.Addr(
        [], "Verified Linux entry PCs in LinuxServiceStats event order"
    )
    marker_fill_source = Param.SimObject(NULL, "Local L1D demand-fill probe")
    marker_l2_source = Param.SimObject(NULL, "Private L2 tags at first-read boundaries")
    marker_icache_source = Param.SimObject(NULL, "Private instruction tags at first-read boundaries")
    warmup_ruby = Param.RubySystem(NULL, "Ruby hierarchy for KVM warmup")
