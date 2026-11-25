// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "sim/probe/probe_listener_object.hh"

namespace gem5
{
class ThreadContext;
struct TaoTraceParams;

namespace o3
{
class CalibrationMarker;

class TaoTrace : public ProbeListenerObject
{
  public:
    explicit TaoTrace(const TaoTraceParams &params);
    ~TaoTrace() override;

    void regProbeListeners() override;
    void startMarkerCapture(const std::string &directory);
    void selectMarkerWindow(uint64_t begin, uint64_t end);
    void resumeMarkerHandoff();

    static void traceMarkerHandoff(ThreadContext *tc);
    static void traceSourceRoiCheckpoint(ThreadContext *tc);

  private:
    std::unique_ptr<CalibrationMarker> marker;
};
} // namespace o3
} // namespace gem5
