// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_FRONTEND_RECORD_HH__
#define __CPU_O3_FRONTEND_RECORD_HH__

#include <array>
#include <memory>
#include "arch/generic/pcstate.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/allocation_group.hh"
#include "cpu/o3/delivery_group.hh"
#include "cpu/o3/core_functional_facts.hh"
#include "cpu/o3/ordering.hh"
#include "cpu/o3/stage_demand.hh"
#include "cpu/pred/bpred_unit.hh"
#include "cpu/static_inst.hh"
#include "sim/faults.hh"
#include "sim/insttracer.hh"

namespace gem5::o3
{
class CPU;

struct FrontendPrediction
{
    bool taken = false;
    bool targetValid = false;
    bool noTargetTaken = false;
    bool requiresResteer = false;
    bool untrackedBranch = false;
    branch_prediction::BPredUnit::HistoryHandle transaction;
    uint64_t version = 0;
};

enum class FrontendSource { Mite, Dsb, Microcode };

/** Functional fetch context survives until the IDQ creates the DynInst. */
struct FrontendRecord
{
    StaticInstPtr instruction;
    StaticInstPtr macroop;
    std::unique_ptr<PCStateBase> pc;
    std::unique_ptr<PCStateBase> predictedPC;
    FrontendPrediction prediction;
    InstSeqNum sequence;
    InstSeqNum macroInstance = 0;
    ThreadID thread;
    FrontendSource source;
    Tick fetchedAt;
    std::unique_ptr<CoreFunctionalContext> coreFunctionalContext;
    std::array<Addr, 2> codeBlocks{};
    unsigned codeBlockCount = 0;
    bool staleCode = false;
    bool notAnInstruction = false;
    bool dsbMiss = false;
    OrderingForm ordering = OrderingForm::None;
    std::shared_ptr<bool> dsbMissExposed;
    unsigned emptyDeliveryGap = 0;
    Fault fault = NoFault;
    std::unique_ptr<trace::InstRecord> traceData;
    AllocationGroupPtr allocationGroup;
    DeliveryGroupPtr deliveryGroup;
    // These domains do not inherit Rename's macro-fusion accounting.
    StageDemand demand;
    FrontendRecord(CPU *cpu, ThreadID tid, const StaticInstPtr &inst,
                   const StaticInstPtr &macro, const PCStateBase &at,
                   FrontendSource supply, bool trace);
    DynInstPtr materialize(CPU *cpu) &&;
    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr block)
    {
        if (thread != tid || sequence <= after) return false;
        for (unsigned i = 0; i < codeBlockCount; ++i) {
            if (codeBlocks[i] == block) {
                staleCode = true;
                return true;
            }
        }
        return false;
    }
};

using FrontendRecordPtr = std::unique_ptr<FrontendRecord>;

// Source-side accounting must outlive a record already handed to Rename.
struct FrontendDeliveryInfo
{
    InstSeqNum sequence;
    FrontendSource source;
    StaticInstPtr instruction, macroop;
    AllocationGroupPtr allocationGroup;
    DeliveryGroupPtr deliveryGroup;
    unsigned frontendUnits;
    std::shared_ptr<bool> dsbMissExposed;

    explicit FrontendDeliveryInfo(const FrontendRecord &record)
        : sequence(record.sequence), source(record.source),
          instruction(record.instruction), macroop(record.macroop),
          allocationGroup(record.allocationGroup),
          deliveryGroup(record.deliveryGroup),
          frontendUnits(record.demand.frontendUnits),
          dsbMissExposed(record.dsbMissExposed)
    {}
};
enum class RepStringKind { None, Copy, Store };
RepStringKind repStringKind(const StaticInst *macro);
NearStackControl nearStackControl(const StaticInst *macro);
// The ISA validates ordered, disjoint ranges when binding the macro.
inline StaticMemberGroup
instructionMemberGroup(const StaticInst *macro, unsigned member, bool delivery)
{
    if (macro && macro->instructionGroups) {
        const auto &groups = delivery ? macro->instructionGroups->delivery :
                                        macro->instructionGroups->allocation;
        for (const auto &group : groups) {
            if (member < group.first)
                break;
            if (member - group.first < group.count)
                return group;
        }
    }
    return {member, 1, false};
}

OrderingForm orderingForm(const CPU &cpu, const StaticInst &root);
StageDemand initialDemand(const StaticInst &instruction, FrontendSource source,
                          OrderingForm ordering, unsigned member);
}
#endif
