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
    bool directionValid = false;
    bool originalDirection = false;
    bool targetValid = false;
    bool noTargetTaken = false;
    bool requiresResteer = false;
    bool btbHit = false;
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
    std::unique_ptr<PCStateBase> originalBranchPredPC;
    bool originalBranchPredTaken = false;
    FrontendPrediction prediction;
    InstSeqNum sequence;
    InstSeqNum macroInstance = 0;
    ThreadID thread;
    FrontendSource source;
    Tick fetchedAt;
    bool fromUser = false;
    uint64_t addressSpace = 0;
    std::unique_ptr<CoreFunctionalContext> coreFunctionalContext;
    std::array<Addr, 2> codeBlocks{};
    unsigned codeBlockCount = 0;
    bool staleCode = false;
    bool notAnInstruction = false;
    bool dsbMiss = false;
    std::shared_ptr<bool> dsbMissExposed;
    uint64_t miteStartBaselineReady = 0;
    uint64_t miteStartReady = 0;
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
    uint64_t miteStartBaselineReady, miteStartReady;

    explicit FrontendDeliveryInfo(const FrontendRecord &record)
        : sequence(record.sequence), source(record.source),
          instruction(record.instruction), macroop(record.macroop),
          allocationGroup(record.allocationGroup),
          deliveryGroup(record.deliveryGroup),
          frontendUnits(record.demand.frontendUnits),
          dsbMissExposed(record.dsbMissExposed),
          miteStartBaselineReady(record.miteStartBaselineReady),
          miteStartReady(record.miteStartReady)
    {}
};
enum class RepStringKind { None, Copy, Store };
RepStringKind repStringKind(const StaticInst *macro);
NearStackControl nearStackControl(const StaticInst *macro);
StaticMemberGroup instructionMemberGroup(const StaticInst *macro,
                                          unsigned member, bool delivery);
StageDemand initialDemand(const StaticInst &instruction);
}
#endif
