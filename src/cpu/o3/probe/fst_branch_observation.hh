// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_BRANCH_OBSERVATION_HH__
#define __CPU_O3_PROBE_FST_BRANCH_OBSERVATION_HH__

#include <cstdint>
#include <memory>

namespace gem5
{
class ThreadContext;

namespace o3
{

// Same-source branch state for the optional M9 supplemental pass.
class FstBranchObservation
{
  public:
    explicit FstBranchObservation(unsigned core);
    ~FstBranchObservation();

    void observe(uint64_t ordinal, uint64_t pc, uint64_t next_pc,
                 uint64_t asid, gem5::ThreadContext *context);
    void finish(uint64_t records);

  private:
    struct State;
    std::unique_ptr<State> state;
};

} // namespace o3
} // namespace gem5

#endif
