// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <memory>

#include "cpu/simple/atomic_observer.hh"
#include "params/FstCapture.hh"
#include "sim/sim_object.hh"

namespace gem5::ftc
{

class FstCapture : public SimObject, public AtomicObserver
{
  public:
    explicit FstCapture(const FstCaptureParams &params);
    ~FstCapture() override;
    void startCapture();
    void resumeMarkerHandoff();

  private:
    struct Stream;
    std::unique_ptr<Stream> stream;
    void fetch(const RequestPtr &) override;
    void begin(const StaticInstPtr &, const StaticInstPtr &) override;
    void memory(const RequestPtr &) override;
    void commit(const SimpleExecContext &) override;
    void advanced() override;
    void beforeFault(const Fault &) override;
};

} // namespace gem5::ftc
