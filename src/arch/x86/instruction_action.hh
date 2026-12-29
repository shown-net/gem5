// SPDX-License-Identifier: BSD-3-Clause
#ifndef __ARCH_X86_INSTRUCTION_ACTION_HH__
#define __ARCH_X86_INSTRUCTION_ACTION_HH__

#include "cpu/instruction_action.hh"
#include "cpu/static_inst_fwd.hh"
#include "params/X86InstructionAction.hh"
#include "sim/sim_object.hh"

namespace gem5::X86ISA
{

class InstructionAction : public SimObject
{
  public:
    PARAMS(X86InstructionAction);
    InstructionActionTiming timing;
    std::string action;
    unsigned width;
    const bool nativeService;
    explicit InstructionAction(const Params &p);
};

struct Encoding;

namespace spr
{
enum class UserReturn { None, Far, Interrupt };
UserReturn userReturn(const StaticInst &inst);
bool userSystemCall(const StaticInst &inst);
bool allowsBufferedStores(const StaticInst &inst);
void bind(const StaticInstPtr &inst, const Encoding &encoding, bool standard,
          const std::vector<const InstructionAction *> *rules);
}

}
#endif
