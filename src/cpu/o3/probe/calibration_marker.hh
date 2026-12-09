// SPDX-License-Identifier: BSD-3-Clause
// Observe native statistics at Marker retirement.
#pragma once
#include <functional>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>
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
    enum class Endpoint { Start, End, Complete };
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
    void startMarkerCapture(const std::string &directory);
    void selectMarkerWindow(uint64_t begin, uint64_t end);
    uint32_t markerHandoffContext() const;
    void restoreMarkerHandoff(uint32_t context);
    void resumeMarkerHandoff();
    static void traceMarkerHandoff(gem5::ThreadContext *tc);
    static void traceSourceRoiCheckpoint(gem5::ThreadContext *tc);
    static void setTeamEndpointListener(CPU *cpu, EndpointListener listener);
  private:
    TaoTrace &owner_;
    bool marker_capture_started_ = false;
    Addr marker_pc_;
    const Addr marker_completion_pc_;
    CPU *marker_cpu_;
    std::vector<CPU *> observed_cpus_;
    const bool local_window_;
    const bool team_;
    const bool capture_stats_;
    EndpointListener endpoint_listener_;
    uint64_t marker_ordinal_ = 0, marker_begin_ = 1, marker_end_ = 2;
    uint64_t marker_address_space_ = 0;
    bool selected_ = false;
    unsigned worker_;
    std::vector<Addr> begin_pcs_, end_pcs_;
    std::vector<uint64_t> workids_;
    std::unordered_set<std::string> stat_names_;
    enum class MarkerMeasurementPhase { Warming, Measuring, Closing, Complete };
    MarkerMeasurementPhase marker_measurement_phase_ = MarkerMeasurementPhase::Warming;
    void observeMarkerCommit(const DynInstPtr &inst);
    static uint64_t marker_address_root_;
    static gem5::ThreadContext *marker_handoff_context_;
    static std::unordered_set<CalibrationMarker *> marker_instances_;
};
} }
