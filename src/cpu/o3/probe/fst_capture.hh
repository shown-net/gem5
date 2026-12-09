// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_CAPTURE_HH__
#define __CPU_O3_PROBE_FST_CAPTURE_HH__

#include <memory>

#include "cpu/o3/dyn_inst_ptr.hh"
#include "params/FstCapture.hh"
#include "sim/probe/probe_listener_object.hh"

namespace gem5::o3
{

struct KernelEntryEvent;

class FstCapture : public ProbeListenerObject
{
  public:
    explicit FstCapture(const FstCaptureParams &params);
    ~FstCapture() override;
    void startup() override;
    void regProbeListeners() override;
    void startFunctionalMeasurement();
    void startTeamCapture();
    void finishTeamCapture();

  private:
    struct Stream;
    std::unique_ptr<Stream> stream;
    void preCommit(const DynInstPtr &inst);
    void commit(const DynInstPtr &inst);
    void postCommit(const DynInstPtr &inst);
    void kernelEntry(const KernelEntryEvent &event);
    void taskClockActive(const uint64_t &delta);
    void taskClockSleeping(const bool &sleeping);
    void taskClockCycles(const uint64_t &delta);
};

} // namespace gem5::o3

#endif // __CPU_O3_PROBE_FST_CAPTURE_HH__
