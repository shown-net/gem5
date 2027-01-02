# SPDX-License-Identifier: BSD-3-Clause
from m5.params import Param, VectorParam
from m5.SimObject import PyBindMethod, SimObject


class FstCapture(SimObject):
    type = "FstCapture"
    cxx_class = "gem5::ftc::FstCapture"
    cxx_header = "ftc/fst_capture.hh"
    cxx_exports = [
        PyBindMethod("startCapture"),
        PyBindMethod("resumeMarkerHandoff"),
    ]

    stage = Param.String("capture", "marker, observe, or capture")
    cpu = Param.BaseCPU("NonCaching CPU")
    scheduler = VectorParam.Addr("Verified Linux task offsets and hook PCs")
    output_dir = Param.String("Fresh container payload directory")
    participant_count = Param.Unsigned("Number of worker streams")
    marker_start_pc = Param.Addr("SERIALIZE")
    marker_end_pc = Param.Addr("LFENCE")
    marker_complete_pc = Param.Addr("Completion NOP")
    marker_exec_pc = Param.Addr("Post-exec NOP or zero")
    marker_copies = Param.Bool("Independent address spaces")
