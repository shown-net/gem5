# SPDX-License-Identifier: BSD-3-Clause

from m5.objects.Probe import ProbeListenerObject
from m5.params import Param, VectorParam
from m5.SimObject import PyBindMethod


class FstCapture(ProbeListenerObject):
    type = "FstCapture"
    cxx_class = "gem5::o3::FstCapture"
    cxx_header = "ftc/fst_capture.hh"
    cxx_exports = [
        PyBindMethod("startCapture"),
        PyBindMethod("beginMeasurement"),
        PyBindMethod("finishCapture"),
    ]

    identity_pc = Param.Addr("Worker identity NOP in the O3 prefix")
    roi_endpoints = Param.Bool(False, "Listen for validated RoiEndpoint events")
    scheduler = VectorParam.Addr("Verified Linux task offsets and hook PCs")
    core = Param.Unsigned("Physical stream ordinal")
    output_dir = Param.String("Fresh container payload directory")
    participant_count = Param.Unsigned("Number of participating O3 cores")
