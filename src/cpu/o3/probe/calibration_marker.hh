// SPDX-License-Identifier: BSD-3-Clause
// Observe native statistics at Marker retirement.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include "base/statistics.hh"
#include "cpu/o3/dyn_inst.hh"
#include "params/TaoTrace.hh"
#include "sim/probe/probe.hh"
#include "sim/probe/probe_listener_object.hh"

namespace gem5 { class ThreadContext;
class SimObject;
namespace o3 {
class CPU;
class TaoTrace;
class CalibrationMarker
{
  public:
    enum class Endpoint { Start, End };
    struct EndpointEvent
    {
        Endpoint endpoint;
        InstSeqNum sequence;
        Addr pc;
        Addr addressSpace;
        Tick tick;
    };
    using EndpointListener = std::function<void(const EndpointEvent &)>;

    CalibrationMarker(TaoTrace &owner, const TaoTraceParams &params);
    ~CalibrationMarker();
    void regProbeListeners();
    static bool hasInstances() { return !marker_instances_.empty(); }
    void startMarkerCapture();
    uint32_t markerHandoffContext() const;
    void restoreMarkerHandoff(uint32_t context);
    void resumeMarkerHandoff();
    static void traceMarkerHandoff(gem5::ThreadContext *tc);
    static void traceSourceRoiCheckpoint(gem5::ThreadContext *tc);
    static void setTeamEndpointListener(CPU *cpu, EndpointListener listener);
    static bool withinExecution(const CPU *cpu, InstSeqNum sequence);
  private:
    TaoTrace &owner_;
    bool marker_capture_started_ = false;
    const Addr marker_start_pc_, marker_end_pc_, marker_complete_pc_;
    CPU *marker_cpu_;
    const bool copies_;
    const bool coordinator_only_;
    const bool capture_stats_;
    EndpointListener endpoint_listener_;
    uint64_t marker_address_space_ = 0;
    std::unordered_set<std::string> stat_names_;
    enum class Phase { AwaitStart, Measuring, Ended };
    Phase phase_ = Phase::AwaitStart;
    void observeMarkerCommit(const DynInstPtr &inst);
    static uint64_t marker_address_root_;
    static const CPU *completion_cpu_;
    static InstSeqNum completion_seq_;
    static gem5::ThreadContext *marker_handoff_context_;
    static std::unordered_set<CalibrationMarker *> marker_instances_;
};
} }
