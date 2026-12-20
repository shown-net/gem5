// SPDX-License-Identifier: BSD-3-Clause
// Observe native statistics at Marker retirement.
#pragma once
#include <memory>
#include <string>
#include <unordered_set>
#include "base/types.hh"
#include "cpu/o3/probe/roi_endpoint.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "sim/probe/probe.hh"
#include "sim/probe/probe_listener_object.hh"

namespace gem5 { class ThreadContext;
struct CalibrationMarkerParams;
class SimObject;
namespace o3 {
class CPU;
class LinuxServiceStats;
class CalibrationMarker : public ProbeListenerObject
{
  public:
    explicit CalibrationMarker(const CalibrationMarkerParams &params);
    ~CalibrationMarker() override;
    void regProbeListeners() override;
    void startMarkerCapture();
    uint32_t markerHandoffContext() const;
    void restoreMarkerHandoff(uint32_t context);
    void resumeMarkerHandoff();
    static void traceMarkerHandoff(gem5::ThreadContext *tc);
    static void traceSourceRoiCheckpoint(gem5::ThreadContext *tc);
  private:
    ProbePointArg<RoiEndpoint> endpoint_;
    bool marker_capture_started_ = false;
    const Addr marker_start_pc_, marker_end_pc_, marker_complete_pc_;
    const Addr marker_exec_pc_;
    bool awaiting_exec_;
    CPU *marker_cpu_;
    std::unique_ptr<LinuxServiceStats> linux_service_;
    SimObject *fill_source_ = nullptr;
    ProbeListenerPtr<> fill_listener_;
    void observeDemandFill(const bool &active);
    const bool copies_;
    const bool coordinator_only_;
    const bool capture_stats_;
    uint64_t marker_address_space_ = 0;
    std::unordered_set<std::string> stat_names_;
    enum class Phase { AwaitStart, Measuring, Ended };
    Phase phase_ = Phase::AwaitStart;
    bool heldOwner(gem5::ThreadContext *tc, uint64_t root) const;
    void observeBoundary(bool begin);
    void observeMarkerCommit(const DynInstPtr &inst);
    static uint64_t marker_address_root_;
    static gem5::ThreadContext *marker_handoff_context_;
    static std::unordered_set<CalibrationMarker *> marker_instances_;
};
} }
