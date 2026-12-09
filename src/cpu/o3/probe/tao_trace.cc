// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/probe/tao_trace.hh"

#include "cpu/o3/probe/calibration_marker.hh"
#include "params/TaoTrace.hh"

namespace gem5::o3
{
TaoTrace::TaoTrace(const TaoTraceParams &params)
    : ProbeListenerObject(params),
      marker(std::make_unique<CalibrationMarker>(*this, params))
{}

TaoTrace::~TaoTrace() = default;

void
TaoTrace::regProbeListeners()
{
    marker->regProbeListeners();
}

void
TaoTrace::startMarkerCapture(const std::string &directory)
{
    marker->startMarkerCapture(directory);
}

void
TaoTrace::selectMarkerWindow(uint64_t begin, uint64_t end)
{
    marker->selectMarkerWindow(begin, end);
}

void
TaoTrace::restoreMarkerHandoff(uint32_t context)
{
    marker->restoreMarkerHandoff(context);
}

uint32_t
TaoTrace::markerHandoffContext() const
{
    return marker->markerHandoffContext();
}

void
TaoTrace::resumeMarkerHandoff()
{
    marker->resumeMarkerHandoff();
}

void
TaoTrace::traceMarkerHandoff(gem5::ThreadContext *tc)
{
    CalibrationMarker::traceMarkerHandoff(tc);
}

void
TaoTrace::traceSourceRoiCheckpoint(gem5::ThreadContext *tc)
{
    if (CalibrationMarker::hasInstances())
        CalibrationMarker::traceSourceRoiCheckpoint(tc);
}
} // namespace gem5::o3
