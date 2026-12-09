// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_INSTRUCTION_MAP_HH__
#define __CPU_O3_PROBE_FST_INSTRUCTION_MAP_HH__

#include <cstdint>
#include <memory>
#include <string>

#include "cpu/o3/dyn_inst_ptr.hh"

namespace gem5::o3
{

class FstInstructionMap
{
  public:
    explicit FstInstructionMap(unsigned core);
    ~FstInstructionMap();

    void observe(uint64_t asid, const DynInstPtr &inst);
    void finish(const std::string &hot_path, uint64_t records);

  private:
    struct State;
    std::unique_ptr<State> state;
};

} // namespace gem5::o3

#endif
