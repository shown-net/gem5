// SPDX-License-Identifier: BSD-3-Clause
// Observe native statistics at Marker retirement.
#pragma once
#include <array>
#include <memory>
#include <string>
#include <utility>
#include <vector>
#include "base/types.hh"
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
    void holdMarkerHandoff(bool at_start);
    void resumeMarkerHandoff();
    static void traceMarkerHandoff(gem5::ThreadContext *tc);
    static void traceSourceRoiCheckpoint(gem5::ThreadContext *tc);
  private:
    struct Session;
    static Session roi;
    CPU *marker_cpu_;
    std::unique_ptr<LinuxServiceStats> linux_service_;
    SimObject *fill_source_ = nullptr;
    ProbeListenerPtr<> fill_listener_;
    void observeDemandFill(const bool &active);
    const bool coordinator_only_;
    uint64_t marker_address_space_ = 0;
    enum class Phase { AwaitStart, Measuring, Ended };
    Phase phase_ = Phase::AwaitStart;
    // Keep early shared fills until the START snapshot is taken.
    std::vector<std::array<int64_t, 7>> shared_fills_;
    gem5::ThreadContext *heldOwner() const;
    void captureReadTags();
    void observeBoundary(bool begin);
    void observeMarkerCommit(const DynInstPtr &inst);
};
} }
