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
struct RoiEndpoint;

class FstCapture : public ProbeListenerObject
{
  public:
    explicit FstCapture(const FstCaptureParams &params);
    ~FstCapture() override;
    void regProbeListeners() override;
    void startCapture();
    void beginMeasurement();
    void finishCapture();

  private:
    struct Stream;
    std::unique_ptr<Stream> stream;
    void activeCycles(const uint64_t &delta);
    void endpoint(const RoiEndpoint &event);
    void commit(const DynInstPtr &inst);
    void postCommit(const DynInstPtr &inst);
    void kernelEntry(const KernelEntryEvent &event);
    void postAdvance(const DynInstPtr &inst);
};

} // namespace gem5::o3

#endif // __CPU_O3_PROBE_FST_CAPTURE_HH__
