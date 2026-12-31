/*
 * Copyright (c) 2010, 2016, 2021, 2025 Arm Limited
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2004-2006 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __CPU_O3_DYN_INST_HH__
#define __CPU_O3_DYN_INST_HH__

#include <algorithm>
#include <array>
#include <cstdint>
#include <deque>
#include <list>
#include <memory>
#include <optional>
#include <queue>
#include <span>
#include <string>
#include <vector>

#include "base/refcnt.hh"
#include "base/trace.hh"
#include "cpu/base.hh"
#include "cpu/exec_context.hh"
#include "cpu/inst_res.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/allocation_group.hh"
#include "cpu/o3/core_functional_facts.hh"
#include "cpu/o3/sml/operand_progress.hh"
#include "cpu/o3/sml/rename_value.hh"
#include "cpu/o3/stage_claim.hh"
#include "cpu/o3/stage_demand.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/int_execution.hh"
#include "cpu/o3/register_segments.hh"
#include "cpu/o3/lsq_unit.hh"
#include "cpu/op_class.hh"
#include "cpu/pred/bpred_unit.hh"
#include "cpu/reg_class.hh"
#include "cpu/static_inst.hh"
#include "arch/x86/regs/float.hh"
#include "mem/functional_mmu_controls.hh"
#include "debug/HtmCpu.hh"
#include "mem/functional/fst_translation_facts.hh"

namespace gem5
{

class Packet;

namespace trace
{
class InstRecord;
}

namespace o3
{

class CPU;
class IQUnit;
class LSQUnit;
class LSQRequest;
class ThreadState;
class LSQEntry;
class SQEntry;
class TimedAction;

/** Storage shared by the producer and final consumer of one local value. */
struct InternalLoadValue
{
    PhysRegIdPtr reg = nullptr;
    bool producerComplete = false;
    bool consumerComplete = false;
};

class DynInst : public RefCounted
{
  public:
    struct SourceStatus
    {
        PhysRegIndex version : 31 = PhysRegFile::Unbound;
        PhysRegIndex ready : 1 = false;
    };
    static_assert(sizeof(SourceStatus) == sizeof(PhysRegIndex));

    struct Destination
    {
        RegId flat;
        PhysRegIndex reg = PhysRegFile::Unbound;
        PhysRegIndex previous = PhysRegFile::Unbound;
        Tick deadline = MaxTick;
        unsigned port = 0;
        bool staged = false;
        bool captured = false;
    };

    struct BranchState
    {
        branch_prediction::BPredUnit::HistoryHandle history;
        uint64_t version = 0;
        uint64_t checkpointEnd = MaxTick;
        uint64_t resolvedVersion = 0;
        std::shared_ptr<const PCStateBase> resolvedTarget;
        bool resolvedTaken = false;
        bool sent = false;
    };

  private:
    struct Layout
    {
        size_t numSrcs;
        size_t numDests;
        bool hasDivideResults;
        bool control;
        Destination *destinations = nullptr;
        SourceStatus *sources = nullptr;
        BranchState *branch = nullptr;
    };
    static void *operator new(size_t count, Layout &layout);
    DynInst(const Layout &layout, const StaticInstPtr &instruction,
            const StaticInstPtr &macro, std::unique_ptr<PCStateBase> at,
            std::unique_ptr<PCStateBase> predicted, InstSeqNum seq, CPU *owner);

  public:
    static DynInstPtr create(const StaticInstPtr &instruction,
            const StaticInstPtr &macro, std::unique_ptr<PCStateBase> at,
            std::unique_ptr<PCStateBase> predicted, InstSeqNum seq, CPU *owner);
    static void operator delete(void *ptr);
    ~DynInst();

    /** Executes the instruction.*/
    Fault execute(bool capture = false,
                  const std::vector<RegVal> *inputs = nullptr);
    void clearSourceResults() { hasTimedSources = false; }
    bool hasSourceResults() const { return hasTimedSources; }
    struct SourceSegment
    {
        uint64_t mask;
        PhysRegIdPtr reg;
        bool ready = false;
    };
    void setSourceSegments(unsigned index,
                           const std::vector<RegisterSegments::Source> &parts);
    void markSegmentSourceReady(unsigned index, PhysRegIdPtr reg);
    void bindSegmentSources(unsigned index, const ResultForwarding &forwarding);
    std::span<const SourceSegment> sourceSegments(unsigned index) const
    {
        if (!segmentedSources || index >= _numSrcs)
            return {};
        return segmentedSources[index];
    }
    bool hasMultipleSourceVersions() const
    {
        if (segmentedSources) {
            for (size_t i = 0; i < _numSrcs; ++i)
                if (segmentedSources[i].size() > 1)
                    return true;
        }
        return false;
    }
    Tick sourceValueReadyAt(unsigned index) const
    {
        const auto &parts = sourceSegments(index);
        if (parts.empty()) return renamedSrcIdx(index)->valueReadyAt();
        Tick latest = 0;
        for (const auto &part : parts)
            latest = std::max(latest, part.reg->valueReadyAt());
        return latest;
    }
    void setDestSegments(unsigned index, const RegisterSegments &segments)
    {
        assert(index < _numDests);
        if (!segmentedDests)
            segmentedDests = std::make_unique<DestParts[]>(_numDests);
        segmentedDests[index] = segments;
    }
    void setOldDestSegments(unsigned index, const RegisterSegments &segments)
    {
        assert(index < _numDests);
        if (!oldSegmentedDests)
            oldSegmentedDests = std::make_unique<DestParts[]>(_numDests);
        oldSegmentedDests[index] = segments;
    }
    const RegisterSegments *destSegments(unsigned index) const
    {
        return segmentedDests && index < _numDests && segmentedDests[index] ?
            &*segmentedDests[index] : nullptr;
    }
    void
    noteSource(PhysRegIdPtr reg, const ResultForwarding &forwarding)
    {
        hasTimedSources |= forwarding.timedSource(reg);
    }
    // One grant can either name one time for the entire instruction or
    // publish destinations independently. A captured value need not be
    // readable until its deadline.
    void prepareResultValues(unsigned port, Tick nominal_at,
                             Tick scheduled = MaxTick);
    std::span<Destination> prepareIndependentResults(unsigned port);
    void setNamedResultPort(uint64_t outputs, unsigned port);
    void evaluateComputation(unsigned operation, uint64_t outputs, Tick available,
                             const std::vector<RegVal> &inputs);
    void finishComputations() { clearSourceResults(); }
    Tick scheduledResultAt(RegIndex i) const
    {
        return _destinations[i].deadline;
    }
    void evaluateResultValues(Tick available_at,
                              const std::vector<RegVal> *inputs = nullptr);
    void writeResultValues();
    bool hasResultValue(RegIndex i) const
    {
        return i < _numDests && _destinations[i].captured &&
            (!divisionManaged || scheduledResultAt(i) != MaxTick);
    }
    RegVal resultValue(RegIndex i) const
    {
        panic_if(!hasResultValue(i), "Destination has no result");
        const auto &dest = _destinations[i];
        return dest.staged ? sharedResults[i] : cpu->forwardReg(renamedDestIdx(i));
    }
    Tick resultAvailableAt(RegIndex i) const
    {
        return separateDeadlines ? scheduledResultAt(i) : resultAvailableTick;
    }
    Tick resultNominalAt(RegIndex i) const
    {
        return separateDeadlines ? scheduledResultAt(i) : resultNominalTick;
    }
    bool divisionManaged = false;
    bool softwarePrefetchActionSeen = false;
    // Non-owning link to the issuing IQ. Only the IQ retires a grant.
    TimedAction *timedAction = nullptr;
    Tick fpDividerEnd = MaxTick;
    // Only the actual transfer can publish a divide result.
    void publishDivideResult(RegIndex index, Tick time)
    { _destinations[index].deadline = time; }
    bool divideResultWoken(RegIndex index) const
    { return divideResults().wakeMask & (1u << index); }
    void markDivideResultWoken(RegIndex index)
    { divideResults().wakeMask |= 1u << index; }
    bool allDivideResultsWoken() const { return divideResults().wakeMask == 3; }
    void writeResultValue(RegIndex index);
    unsigned resultProducerPort(RegIndex index) const
    { return _destinations[index].port; }
    bool wasEvaluatedByResource() const { return resourceEvaluated; }
    bool wereResultsWoken() const { return resourceResultsWoken; }
    void setResultsWoken() { resourceResultsWoken = true; }

  private:
    friend class IntegerDivider;
    RegVal readSource(PhysRegIdPtr reg) const;
    struct DivideResults
    {
        IntegerDivider *owner = nullptr;
        uint8_t wakeMask = 0;
    };
    DivideResults &divideResults() const;
    void
    markSquashed()
    {
        if (!isSquashed() && isControl() && !staticInst->isMicrocodeControl())
            cpu->releaseBranchCheckpoint(threadNumber, seqNum);
        status.set(Squashed);
        renameValue.squash();
        if (divisionManaged && divideResults().owner)
            divideResults().owner->noticeSquash();
    }
    // The operand counts are fixed at decode. Only partial-register
    // operations need these extra arrays.
    using SourceParts = std::vector<SourceSegment>;
    using DestParts = std::optional<RegisterSegments>;
    std::unique_ptr<SourceParts[]> segmentedSources;
    std::unique_ptr<DestParts[]> segmentedDests;
    std::unique_ptr<DestParts[]> oldSegmentedDests;
    // Only a pinned or shared destination may still contain a live old value.
    std::unique_ptr<RegVal[]> sharedResults;
    bool resourceEvaluated = false;
    bool resourceResultsWoken = false;
    bool hasTimedSources = false;
    bool separateDeadlines = false;
    Tick resultAvailableTick = 0;
    Tick resultNominalTick = 0;

  public:

    /** Initiates the access.  Only valid for memory operations. */
    Fault initiateAcc();

    /** Completes the access.  Only valid for memory operations. */
    Fault completeAcc(PacketPtr pkt);

    /** The sequence number of the instruction. */
    InstSeqNum seqNum = 0;
    // Dynamic macro expansion identity, assigned by the component frontend.
    InstSeqNum macroInstance = 0;

    /** The StaticInst used by this member. */
    const StaticInstPtr staticInst;

    // Optional observer facts owned by this instruction, discarded on squash.
    std::unique_ptr<CoreFunctionalSnapshot> coreFunctionalFacts;
    functional_arch::BoundaryToken functionalBoundary;
    functional_arch::MacroOrigin functionalMacroOrigin;

    /** Pointer to the Impl's CPU object. */
    CPU *cpu = nullptr;

    BaseCPU *getCpuPtr();

    /** Pointer to the thread state. */
    ThreadState *thread = nullptr;
    std::uint32_t mmuControlGeneration = 0;

    /** The kind of fault this instruction has generated. */
    Fault fault = NoFault;

    /** InstRecord that tracks this instructions. */
    trace::InstRecord *traceData = nullptr;

  protected:
    enum Status
    {
        LsqEntry,                /// Instruction is in the LSQ
        RatAccepted,             /// Positive allocation passed Rename
        Completed,               /// Instruction has completed
        ResultReady,             /// Instruction has its result
        CanIssue,                /// Instruction can issue and execute
        Issued,                  /// Instruction has issued
        Executed,                /// Instruction has executed
        CanCommit,               /// Instruction can commit
        AtCommit,                /// Instruction has reached commit
        Committed,               /// Instruction has committed
        Squashed,                /// Instruction is squashed
        SquashedInIQ,            /// Instruction is squashed in the IQ
        SquashedInLSQ,           /// Instruction is squashed in the LSQ
        SquashedInROB,           /// Instruction is squashed in the ROB
        PinnedRegsRenamed,       /// Pinned registers are renamed
        PinnedRegsWritten,       /// Pinned registers are written back
        PinnedRegsSquashDone,    /// Regs pinning status updated after squash
        RecoverInst,             /// Is a recover instruction
        BlockingInst,            /// Is a blocking instruction
        ThreadsyncWait,          /// Is a thread synchronization instruction
        SerializeBefore,         /// Needs to serialize on
                                 /// instructions ahead of it
        SerializeAfter,          /// Needs to serialize instructions behind it
        SerializeHandled,        /// Serialization has been handled
        NumStatus
    };

    enum Flags
    {
        NotAnInst,
        TranslationStarted,
        TranslationCompleted,
        DataTlbMissObserved,
        EffAddrValid,
        RecordResult,
        Predicate,
        MemAccPredicate,
        PredTaken,
        BranchPredMispredicted,
        IsStrictlyOrdered,
        ReqMade,
        MemOpDone,
        HtmFromTransaction,
        NoCapableFU,           /// Processor does not have capability to
                               /// execute the instruction
        MaxFlags
    };

  private:
    /* An amalgamation of a lot of boolean values into one */
    std::bitset<MaxFlags> instFlags;

    /** The status of this member.  Several bits can be set. */
    std::bitset<NumStatus> status;

  protected:
    /** The result of the instruction; assumes an instruction can have many
     *  destination registers.
     */
    std::unique_ptr<std::queue<InstResult>> instResult;

    /** PC state for this instruction. */
    std::unique_ptr<PCStateBase> pc;

    // Commit deferred replacements in order, then merge sticky bits.
    struct MiscWrites
    {
        std::vector<std::pair<int, RegVal>> replacements;
        std::vector<std::pair<int, RegVal>> sticky;
    };
    std::unique_ptr<MiscWrites> miscWrites;
    MiscWrites &pendingWrites()
    {
        if (!miscWrites)
            miscWrites = std::make_unique<MiscWrites>();
        return *miscWrites;
    }

    size_t _numSrcs;
    size_t _numDests;

    Destination *_destinations;

    SourceStatus *_sources;

  public:
    size_t numSrcs() const { return _numSrcs; }
    size_t numDests() const { return _numDests; }

    // Returns the flattened register index of the idx'th destination
    // register.
    const RegId &
    flattenedDestIdx(int idx) const
    {
        return _destinations[idx].flat;
    }

    // Flattens a destination architectural register index into a logical
    // index.
    void
    flattenedDestIdx(int idx, const RegId &reg_id)
    {
        _destinations[idx].flat = reg_id;
    }

    // Returns the physical register index of the idx'th destination
    // register.
    PhysRegIdPtr
    renamedDestIdx(int idx) const
    {
        return cpu->version(_destinations[idx].reg);
    }

    // Set the renamed dest register id.
    void
    renamedDestIdx(int idx, PhysRegIdPtr phys_reg_id)
    {
        _destinations[idx].reg = PhysRegFile::id(phys_reg_id);
    }

    // Returns the physical register index of the previous physical
    // register that remapped to the same logical register index.
    PhysRegIdPtr
    prevDestIdx(int idx) const
    {
        return cpu->version(_destinations[idx].previous);
    }

    // Set the previous renamed dest register id.
    void
    prevDestIdx(int idx, PhysRegIdPtr phys_reg_id)
    {
        _destinations[idx].previous = PhysRegFile::id(phys_reg_id);
    }

    // Returns the physical register index of the i'th source register.
    PhysRegIdPtr
    renamedSrcIdx(int idx) const
    {
        return cpu->version(_sources[idx].version);
    }

    void
    renamedSrcIdx(int idx, PhysRegIdPtr phys_reg_id)
    {
        _sources[idx].version = PhysRegFile::id(phys_reg_id);
    }

    bool readySrcIdx(int idx) const { return _sources[idx].ready; }
    void readySrcIdx(int idx, bool ready) { _sources[idx].ready = ready; }

    /** The thread this instruction is from. */
    ThreadID threadNumber = 0;

    bool followsFullFence = false;
    bool verifyMxcsr = false;
    bool directionBarrier = false;
    uint32_t sampledMxcsr = 0;
    RecoveryCause replayCause = RecoveryCause::OtherMachine;
    // Offset captured when this member reads RSP, including a sync.
    int64_t stackSourceDelta = 0;
    bool stackTrackedWrite = false;
    bool stackAbsorbed = false;
    bool stackSync = false;
    bool stackSyncSatisfied = false;
    AllocationGroupPtr allocationGroup;
    StageDemand stageDemand;
    std::shared_ptr<InternalLoadValue> internalLoadValue;
    bool allocatesInternalLoadValue() const;
    bool isInternalLoadDest(unsigned index) const
    {
        return internalLoadValue && staticInst->isFirstMicroop() &&
            index == macroop->internalLoadValue->destination;
    }
    bool allocatesTemporaryEntry(unsigned index) const
    {
        const auto &demand = staticInst->temporaryDemand;
        return demand && demand->allocatedDestination == index;
    }
    PhysRegIdPtr lastTemporaryOperand() const;
    // A hint may grant a port before the actual read. The same lifecycle
    // covers a configured action with more than one latch point.
    OperandProgress operandRead;
    // Earliest completion notification; bypass data may be usable sooner.
    Tick completionNotBefore = 0;
    unsigned hardwareDestEntries(RegClassType type) const;
    bool allocatesFlagEntry() const;
    bool allocatesOffsetFlags() const
    { return embeddedInteger && renameValue.offsetWaiting(); }
    unsigned allocationSlots() const
    { return stageDemand.allocationUnits; }
    void setRatAccepted() { status.set(RatAccepted); }
    bool ratAccepted() const { return status[RatAccepted]; }
    InstSeqNum allocationKey() const
    { return stageDemand.allocationGroup ? stageDemand.allocationGroup : seqNum; }
    InstSeqNum allocationEnd() const
    { return allocationGroup && stageDemand.allocationGroup ? allocationGroup->end :
        stageDemand.allocationLast ? stageDemand.allocationLast : seqNum; }
    InstSeqNum robKey() const
    { return stageDemand.robGroup ? stageDemand.robGroup : seqNum; }
    InstSeqNum robEnd() const
    { return allocationGroup && stageDemand.robGroup ? allocationGroup->end :
        stageDemand.robLast ? stageDemand.robLast : seqNum; }
    InstSeqNum retirementKey() const
    { return stageDemand.retirementGroup ? stageDemand.retirementGroup : seqNum; }
    InstSeqNum retirementEnd() const
    { return allocationGroup && stageDemand.retirementGroup ? allocationGroup->end :
        stageDemand.retirementLast ? stageDemand.retirementLast : seqNum; }
    unsigned retirementGroupSlots() const
    { return stageDemand.retirementUnits; }
    unsigned retirementSlots() const
    { return seqNum == retirementEnd() ? stageDemand.retirementUnits : 0; }
    bool retirementGroupEnd() const { return seqNum == retirementEnd(); }
    unsigned backendSlots() const
    { return stageDemand.robUnits; }
    unsigned iqSlots() const
    { return stageDemand.schedulerUnits; }
    unsigned issueSlots() const
    { return stageDemand.schedulerActions; }
    InstSeqNum schedulerKey() const
    { return stageDemand.schedulerGroup ? stageDemand.schedulerGroup : seqNum; }
    bool fusedLeader() const
    { return allocationGroup && allocationGroup->branch && allocationGroup->branchProducer == seqNum; }
    bool fusedFollower() const
    { return allocationGroup && allocationGroup->branch && allocationGroup->branch == seqNum; }
    BranchState *const branch;
    bool executionBranchMispredicted = false;
    bool executionBranchResolved = false;
    bool executionBranchTaken = false;
    void recordExecutionBranch()
    {
        if (isControl() && !staticInst->isMicrocodeControl() && isExecuted()) {
            // Rename may have computed the target already. Its credit stays
            // live until execution observes the result or the fault.
            if (branch->checkpointEnd == MaxTick)
                branch->checkpointEnd =
                    cpu->releaseBranchCheckpoint(threadNumber, seqNum);
            if (getFault() != NoFault)
                return;
            executionBranchResolved = true;
            executionBranchTaken = isUncondCtrl() || pcState().branching();
        }
    }
    std::array<Addr, 2> fetchedCodeBlocks{};
    unsigned fetchedCodeBlockCount = 0;
    bool staleCode = false;

    bool markCodeWrite(ThreadID tid, InstSeqNum after, Addr block)
    {
        if (threadNumber != tid || seqNum <= after || isSquashed()) return false;
        for (unsigned i = 0; i < fetchedCodeBlockCount; ++i) {
            if (fetchedCodeBlocks[i] == block) {
                staleCode = true;
                return true;
            }
        }
        return false;
    }

    ////////////////////// Branch Data ///////////////
    // Null means the ISA's sequential advance of the original PC. Save
    // that successor before any write to the current PC, even for an
    // instruction that was not decoded as a control.
    std::unique_ptr<PCStateBase> predPC;
    void saveSequentialTarget()
    {
        predPC.reset(pc->clone());
        staticInst->advancePC(*predPC);
    }

    /** The Macroop if one exists */
    const StaticInstPtr macroop;

    /** How many source registers are ready. */
    uint8_t readyRegs = 0;

  public:
    /////////////////////// Load Store Data //////////////////////
    // The slot owns address generation and the current attempt. Clearing
    // it severs this link before the slot can be used by another operation.
    LSQEntry *memorySlot = nullptr;
    LSQRequest *memoryRequest() const
    { return memorySlot ? memorySlot->request() : nullptr; }
    Addr virtualAddress() const
    { return memorySlot ? memorySlot->virtualAddress : 0; }
    Addr physicalAddress() const
    { return memorySlot ? memorySlot->physicalAddress : 0; }
    unsigned accessBytes() const
    { return memorySlot ? memorySlot->accessBytes : 0; }
    Request::Flags accessFlags() const
    { return memorySlot ? memorySlot->accessFlags : Request::Flags(0); }

    const auto &functionalTranslations() const
    {
        static const std::vector<fastsim::fst::TranslationFragment> empty;
        return coreFunctionalFacts ? coreFunctionalFacts->translations : empty;
    }

    bool bypassedMemDep = false;
    // The IQ may schedule the address early. Only the original ROB
    // non-speculative grant permits this locked load to return data.
    bool lockedAddressProbe = false;
    // An ordinary read behind internal locked barriers normally only
    // requests a fill. A watched operand must replay on any line write.
    bool lockedReadProbe = false;
    bool lockedReadInvalid = false;

    /** Load queue index. */
    ssize_t lqIdx = -1;

    /** Store queue index. */
    ssize_t sqIdx = -1;

    /////////////////////// Checker //////////////////////
    struct Verification
    {
        RequestPtr request;
        std::shared_ptr<uint8_t[]> bytes;
    };
    std::unique_ptr<Verification> verification;

  public:
    /** Records changes to result? */
    void recordResult(bool f) { instFlags[RecordResult] = f; }

    /** Is the effective virtual address valid. */
    bool effAddrValid() const { return instFlags[EffAddrValid]; }
    void effAddrValid(bool b) { instFlags[EffAddrValid] = b; }

    /** Whether or not the memory operation is done. */
    bool memOpDone() const { return instFlags[MemOpDone]; }
    void memOpDone(bool f) { instFlags[MemOpDone] = f; }

    bool notAnInst() const { return instFlags[NotAnInst]; }
    void setNotAnInst() { instFlags[NotAnInst] = true; }


    ////////////////////////////////////////////
    //
    // INSTRUCTION EXECUTION
    //
    ////////////////////////////////////////////

    void demapPage(Addr vaddr, uint64_t asn);

    Fault initiateMemRead(Addr addr, unsigned size, Request::Flags flags,
            const std::vector<bool> &byte_enable);

    Fault initiateMemMgmtCmd(Request::Flags flags);

    Fault initiateStoreAddress(Addr addr, unsigned size,
                               Request::Flags flags);
    Fault writeStoreData(uint8_t *data, unsigned size);

    Fault writeMem(uint8_t *data, unsigned size, Addr addr,
                   Request::Flags flags, uint64_t *res,
                   const std::vector<bool> &byte_enable);

    Fault initiateMemAMO(Addr addr, unsigned size, Request::Flags flags,
                         AtomicOpFunctorPtr amo_op);

    /** True if the DTB address translation has started. */
    bool translationStarted() const { return instFlags[TranslationStarted]; }
    void translationStarted(bool f) { instFlags[TranslationStarted] = f; }

    /** True if the DTB address translation has completed. */
    bool
    translationCompleted() const
    {
        return instFlags[TranslationCompleted];
    }
    void translationCompleted(bool f) { instFlags[TranslationCompleted] = f; }

    /** True when at least one data-translation fragment required a hardware
     * page-table walk. Unlike isTranslationDelayed(), this sticky retirement
     * fact remains available after translation completes. */
    bool dataTlbMissObserved() const
    {
        return instFlags[DataTlbMissObserved];
    }
    void dataTlbMissObserved(bool f) { instFlags[DataTlbMissObserved] = f; }

    /**
     * Returns true if the DTB address translation is being delayed due to a hw
     * page table walk.
     */
    bool
    isTranslationDelayed() const
    {
        return (translationStarted() && !translationCompleted());
    }

  public:
#ifdef GEM5_DEBUG
    void dumpSNList();
#endif

    /** Renames a destination register to a physical register.  Also records
     *  the previous physical register that the logical register mapped to.
     */
    void
    renameDestReg(int idx, PhysRegIdPtr renamed_dest,
                  PhysRegIdPtr previous_rename)
    {
        renamedDestIdx(idx, renamed_dest);
        prevDestIdx(idx, previous_rename);
        if (renamed_dest->isPinned())
            setPinnedRegsRenamed();
    }

    /** Renames a source logical register to the physical register which
     *  has/will produce that logical register's result.
     *  @todo: add in whether or not the source register is ready.
     */
    void
    renameSrcReg(int idx, PhysRegIdPtr renamed_src)
    {
        renamedSrcIdx(idx, renamed_src);
    }

    /** Dumps out contents of this member. */
    void dump();

    /** Dumps out contents of this member into given string. */
    void dump(std::string &outstring);

    /** Read this CPU's ID. */
    int cpuId() const;

    /** Read this CPU's Socket ID. */
    uint32_t socketId() const;

    /** Read this CPU's data requestor ID */
    RequestorID requestorId() const;

    /** Read this context's system-wide ID **/
    ContextID contextId() const;

    /** Returns the fault type. */
    Fault getFault() const { return fault; }
    /** TODO: This I added for the LSQRequest side to be able to modify the
     * fault. There should be a better mechanism in place. */
    Fault& getFault() { return fault; }

    /** Checks whether or not this instruction has had its branch target
     *  calculated yet.  For now it is not utilized and is hacked to be
     *  always false.
     *  @todo: Actually use this instruction.
     */
    bool doneTargCalc() { return false; }

    /** Set the predicted target of this current instruction. */
    void setPredTarg(const PCStateBase &pred_pc) { set(predPC, pred_pc); }

    const PCStateBase &readPredTarg()
    {
        if (!predPC)
            saveSequentialTarget();
        return *predPC;
    }

    /** Returns whether the instruction was predicted taken or not. */
    bool
    readPredTaken() const
    {
        return instFlags[PredTaken];
    }

    void
    setPredTaken(bool predicted_taken)
    {
        instFlags[PredTaken] = predicted_taken;
    }

    /** Remember that the original fetch prediction caused a redirect.
     *
     * Decode may repair a direct target in predPC before this instruction
     * retires. DynInst::mispredicted() is therefore a current-PC comparison,
     * not persistent branch-predictor history. This sticky bit preserves the
     * original BPred miss until retirement.
     */
    bool
    branchPredMispredicted() const
    {
        return instFlags[BranchPredMispredicted];
    }

    void
    setBranchPredMispredicted()
    {
        instFlags[BranchPredMispredicted] = true;
    }

    /** Returns whether the instruction mispredicted. */
    bool
    mispredicted() const
    {
        if (!predPC)
            return false;
        std::unique_ptr<PCStateBase> next_pc(pc->clone());
        staticInst->advancePC(*next_pc);
        return *next_pc != *predPC;
    }

    const PCStateBase *explicitPrediction() const { return predPC.get(); }

    //
    //  Instruction types.  Forward checks to StaticInst object.
    //
    bool isNop()          const { return staticInst->isNop(); }
    bool eliminatedMove = false;
    // A full-width offset or literal still writes its own functional
    // version, but does not consume a new integer data entry.
    bool embeddedInteger = false;
    bool untrackedFrontendBranch = false;
    bool frontendDsbMiss = false;
    unsigned idqUnits = 0;
    bool frontendMicrocode = false;
    // A speculative arithmetic detection only becomes a machine clear
    // when this operation survives to the head of the ROB.
    StaticInst::DivideAssist divideAssist = StaticInst::DivideAssist::None;
    X86ISA::X87StackState x87Before;
    std::shared_ptr<bool> frontendDsbMissExposed;
    unsigned frontendEmptyDeliveryGap = 0;
    uint8_t frontendFetchMisses = 0;
    bool frontendAfterBubbles = false;
    RenameValue renameValue;
    bool bypassesIQ() const
    { return isNop() || staticInst->isZeroIdiom() || eliminatedMove ||
             renameValue.bypassesIQ() ||
             stackAbsorbed; }
    bool isMemRef()       const { return staticInst->isMemRef(); }
    bool isLoad()         const { return staticInst->isLoad(); }
    bool isStore()        const { return staticInst->isStore(); }
    bool isStoreAddress() const { return staticInst->isStoreAddress(); }
    bool isStoreData()    const { return staticInst->isStoreData(); }
    bool isAtomic()       const { return staticInst->isAtomic(); }
    bool isStoreConditional() const
    { return staticInst->isStoreConditional(); }
    bool isInstPrefetch() const { return staticInst->isInstPrefetch(); }
    bool isDataPrefetch() const { return staticInst->isDataPrefetch(); }
    bool isInteger()      const { return staticInst->isInteger(); }
    bool isFloating()     const { return staticInst->isFloating(); }
    bool isVector()       const { return staticInst->isVector(); }
    bool isControl()      const { return staticInst->isControl(); }
    bool isCall()         const { return staticInst->isCall(); }
    bool isReturn()       const { return staticInst->isReturn(); }
    bool isDirectCtrl()   const { return staticInst->isDirectCtrl(); }
    bool isIndirectCtrl() const { return staticInst->isIndirectCtrl(); }
    bool isCondCtrl()     const { return staticInst->isCondCtrl(); }
    bool isUncondCtrl()   const { return staticInst->isUncondCtrl(); }
    bool isSerializing()  const { return staticInst->isSerializing(); }
    bool
    isSerializeBefore() const
    {
        return staticInst->isSerializeBefore() || status[SerializeBefore];
    }
    bool
    isSerializeAfter() const
    {
        return staticInst->isSerializeAfter() || status[SerializeAfter];
    }
    bool isSquashAfter() const { return staticInst->isSquashAfter(); }
    bool isFullMemBarrier()   const { return staticInst->isFullMemBarrier(); }
    bool allowsBufferedStores() const;
    bool isMxcsrStore() const;
    int directionDestination() const;
    bool changesStringDirection() const;
    bool
    isArchitecturalMfence() const
    {
        // Only the terminal MFENCE barrier. Keep fence_enter, SFENCE and
        // the internal barriers of locked operations separate.
        return isFullMemBarrier() && (!isMicroop() || isLastMicroop()) &&
            (macroop ? macroop : staticInst)->decodeCost.ordering ==
                OrderingForm::FullFence;
    }
    bool
    holdsRenameAtFence() const
    {
        // A cold read followed by LFENCE holds SCOREBOARD even with
        // independent younger work. No younger allocation is admitted
        // until the ordering point releases the thread.
        if (staticInst->isArchitecturalLfence() || directionBarrier)
            return true;
        // Release the successor when the local state update commits, not
        // when an unrelated ordinary store finishes publication. A change
        // of CS still uses its normal squash and decoder restart.
        if (staticInst->isSerializeAfter() && !isSquashAfter() &&
            (!isMicroop() || isLastMicroop()) && allowsBufferedStores())
            return true;
        return isArchitecturalMfence();
    }
    bool
    isInternalLockedBarrier() const
    {
        return isFullMemBarrier() && !isMemRef() && macroop &&
            macroop->isArchitecturalLockedMemory();
    }
    bool isReadBarrier() const { return staticInst->isReadBarrier(); }
    bool isWriteBarrier() const { return staticInst->isWriteBarrier(); }
    bool isNonSpeculative() const
    {
        return !verifyMxcsr && staticInst->isNonSpeculative();
    }
    bool isQuiesce() const { return staticInst->isQuiesce(); }
    bool isUnverifiable() const { return staticInst->isUnverifiable(); }
    bool isSyscall() const { return staticInst->isSyscall(); }
    bool isMacroop() const { return staticInst->isMacroop(); }
    bool isMicroop() const { return staticInst->isMicroop(); }
    bool repFunctional() const;
    bool repOrdinaryProgress() const;
    RepService repService();
    Cycles repSetupLatency(Cycles &interval);
    bool canBatchRepCopy(Addr destination, unsigned bytes) const;
    bool isDelayedCommit() const;
    bool isLastMicroop() const { return staticInst->isLastMicroop(); }
    bool isFirstMicroop() const { return staticInst->isFirstMicroop(); }
    // hardware transactional memory
    bool isHtmStart() const { return staticInst->isHtmStart(); }
    bool isHtmStop() const { return staticInst->isHtmStop(); }
    bool isHtmCancel() const { return staticInst->isHtmCancel(); }
    bool isHtmCmd() const { return staticInst->isHtmCmd(); }

    uint64_t
    getHtmTransactionUid() const
    {
        assert(instFlags[HtmFromTransaction]);
        return htmUid;
    }

    uint64_t
    newHtmTransactionUid() const
    {
        panic("Not yet implemented\n");
        return 0;
    }

    bool
    inHtmTransactionalState() const
    {
        return instFlags[HtmFromTransaction];
    }

    uint64_t
    getHtmTransactionalDepth() const
    {
        if (inHtmTransactionalState())
            return htmDepth;
        else
            return 0;
    }

    void
    setHtmTransactionalState(uint64_t htm_uid, uint64_t htm_depth)
    {
        instFlags.set(HtmFromTransaction);
        htmUid = htm_uid;
        htmDepth = htm_depth;
    }

    void
    clearHtmTransactionalState()
    {
        if (inHtmTransactionalState()) {
            DPRINTF(HtmCpu,
                "clearing instuction's transactional state htmUid=%u\n",
                getHtmTransactionUid());

            instFlags.reset(HtmFromTransaction);
            htmUid = -1;
            htmDepth = 0;
        }
    }

    /** Temporarily sets this instruction as a serialize before instruction. */
    void setSerializeBefore() { status.set(SerializeBefore); }

    /** Clears the serializeBefore part of this instruction. */
    void clearSerializeBefore() { status.reset(SerializeBefore); }

    /** Checks if this serializeBefore is only temporarily set. */
    bool isTempSerializeBefore() { return status[SerializeBefore]; }

    /** Temporarily sets this instruction as a serialize after instruction. */
    void setSerializeAfter() { status.set(SerializeAfter); }

    /** Clears the serializeAfter part of this instruction.*/
    void clearSerializeAfter() { status.reset(SerializeAfter); }

    /** Checks if this serializeAfter is only temporarily set. */
    bool isTempSerializeAfter() { return status[SerializeAfter]; }

    /** Sets the serialization part of this instruction as handled. */
    void setSerializeHandled() { status.set(SerializeHandled); }

    /** Checks if the serialization part of this instruction has been
     *  handled.  This does not apply to the temporary serializing
     *  state; it only applies to this instruction's own permanent
     *  serializing state.
     */
    bool isSerializeHandled() { return status[SerializeHandled]; }

    /** Returns the opclass of this instruction. */
    OpClass opClass() const { return staticInst->opClass(); }

    /** Returns the branch target address. */
    std::unique_ptr<PCStateBase>
    branchTarget() const
    {
        return staticInst->branchTarget(*pc);
    }

    /** Returns the number of source registers. */
    size_t numSrcRegs() const { return numSrcs(); }

    /** Returns the number of destination registers. */
    size_t numDestRegs() const { return numDests(); }

    size_t
    numDestRegs(RegClassType type) const
    {
        return staticInst->numDestRegs(type);
    }

    /** Returns the logical register index of the i'th destination register. */
    const RegId& destRegIdx(int i) const { return staticInst->destRegIdx(i); }

    /** Returns the logical register index of the i'th source register. */
    const RegId& srcRegIdx(int i) const { return staticInst->srcRegIdx(i); }

    /** Return the size of the instResult queue. */
    uint8_t resultSize() { return instResult ? instResult->size() : 0; }

    /** Pops a result off the instResult queue.
     * If the result stack is empty, return the default value.
     * */
    InstResult
    popResult(InstResult dflt=InstResult())
    {
        if (instResult && !instResult->empty()) {
            InstResult t = instResult->front();
            instResult->pop();
            return t;
        }
        return dflt;
    }

    /** Pushes a result onto the instResult queue. */
    /** @{ */
    template<typename T>
    void
    setResult(const RegClass &reg_class, T &&t)
    {
        if (instFlags[RecordResult]) {
            if (!instResult)
                instResult = std::make_unique<std::queue<InstResult>>();
            instResult->emplace(reg_class, std::forward<T>(t));
        }
    }
    /** @} */

    /** Records that one of the source registers is ready. */
    void markSrcRegReady();

    /** Marks a specific register as ready. */
    void markSrcRegReady(RegIndex src_idx);

    /** Sets this instruction as completed. */
    void setCompleted() { status.set(Completed); }

    /** Returns whether or not this instruction is completed. */
    bool isCompleted() const { return status[Completed]; }

    /** Marks the result as ready. */
    void setResultReady() { status.set(ResultReady); }

    /** Returns whether or not the result is ready. */
    bool isResultReady() const { return status[ResultReady]; }

    /** Sets this instruction as ready to issue. */
    void setCanIssue() { status.set(CanIssue); }

    /** Returns whether or not this instruction is ready to issue. */
    bool readyToIssue() const { return status[CanIssue]; }

    /** Clears this instruction being able to issue. */
    void clearCanIssue() { status.reset(CanIssue); }

    /** Sets this instruction as issued from the IQ. */
    void setIssued();

    /** Returns whether or not this instruction has issued. */
    bool isIssued() const { return status[Issued]; }

    /** Clears this instruction as being issued. */
    void clearIssued();
    bool waitingForIssue() const
    {
        // A commit-gated fence keeps its IQ reservation while it waits
        // for ordering. It contributes no waiting consumer to RS.EMPTY.
        return isInIQ() && !isIssued() &&
            !staticInst->isArchitecturalLfence() && !isArchitecturalMfence();
    }

    /** Sets this instruction as executed. */
    void setExecuted() { status.set(Executed); }

    /** Returns whether or not this instruction has executed. */
    bool isExecuted() const { return status[Executed]; }

    /** Sets this instruction as ready to commit. */
    void setCanCommit() { status.set(CanCommit); }

    /** Clears this instruction as being ready to commit. */
    void clearCanCommit() { status.reset(CanCommit); }

    /** Returns whether or not this instruction is ready to commit. */
    bool readyToCommit() const { return status[CanCommit] || staleCode; }

    void setAtCommit() { status.set(AtCommit); }

    bool isAtCommit() { return status[AtCommit]; }

    /** Sets this instruction as committed. */
    void setCommitted() { status.set(Committed); }

    /** Returns whether or not this instruction is committed. */
    bool isCommitted() const { return status[Committed]; }

    /** Sets this instruction as squashed. */
    void setSquashed();

    /** Returns whether or not this instruction is squashed. */
    bool isSquashed() const { return status[Squashed]; }

    //Instruction Queue Entry
    //-----------------------
    StageClaim iqClaim;
    uint16_t iqPortDemand = 0;
    static constexpr uint16_t NoReadyQueue = UINT16_MAX;
    uint16_t readyQueue = NoReadyQueue;
    bool inReadyQueue() const { return readyQueue != NoReadyQueue; }
    void clearInIQ();
    bool isInIQ() const { return iqClaim.resident(); }

    /** Sets this instruction as squashed in the IQ. */
    void setSquashedInIQ() { status.set(SquashedInIQ); markSquashed(); }

    /** Returns whether or not this instruction is squashed in the IQ. */
    bool isSquashedInIQ() const { return status[SquashedInIQ]; }

    IQUnit *scheduler() const { return cpu->params().sharedIQ; }

    //Load / Store Queue Functions
    //-----------------------
    /** Sets this instruction as a entry the LSQ. */
    void setInLSQ() { status.set(LsqEntry); }

    /** Sets this instruction as a entry the LSQ. */
    void removeInLSQ() { status.reset(LsqEntry); }

    /** Returns whether or not this instruction is in the LSQ. */
    bool isInLSQ() const { return status[LsqEntry]; }

    /** Sets this instruction as squashed in the LSQ. */
    void setSquashedInLSQ() { status.set(SquashedInLSQ); status.set(Squashed);}

    /** Returns whether or not this instruction is squashed in the LSQ. */
    bool isSquashedInLSQ() const { return status[SquashedInLSQ]; }


    //Reorder Buffer Functions
    //-----------------------
    StageClaim robClaim;
    bool isInROB() const { return robClaim.resident(); }

    /** Sets this instruction as squashed in the ROB. */
    void setSquashedInROB() { status.set(SquashedInROB); }

    /** Returns whether or not this instruction is squashed in the ROB. */
    bool isSquashedInROB() const { return status[SquashedInROB]; }

    /** Mark this instruction as having attempted to execute
     * but CPU did not have a capable functional unit.
     */
    void setNoCapableFU() { instFlags.set(NoCapableFU); }

    /** Returns whether or not this instruction attempted
     * to execute and found not capable FU.
     */
    bool noCapableFU() const { return instFlags[NoCapableFU]; }

    /** Returns whether pinned registers are renamed */
    bool isPinnedRegsRenamed() const { return status[PinnedRegsRenamed]; }

    /** Sets the destination registers as renamed */
    void
    setPinnedRegsRenamed()
    {
        assert(!status[PinnedRegsSquashDone]);
        assert(!status[PinnedRegsWritten]);
        status.set(PinnedRegsRenamed);
    }

    /** Returns whether destination registers are written */
    bool isPinnedRegsWritten() const { return status[PinnedRegsWritten]; }

    /** Sets destination registers as written */
    void
    setPinnedRegsWritten()
    {
        assert(!status[PinnedRegsSquashDone]);
        assert(status[PinnedRegsRenamed]);
        status.set(PinnedRegsWritten);
    }

    /** Return whether dest registers' pinning status updated after squash */
    bool
    isPinnedRegsSquashDone() const
    {
        return status[PinnedRegsSquashDone];
    }

    /** Sets dest registers' status updated after squash */
    void
    setPinnedRegsSquashDone()
    {
        assert(!status[PinnedRegsSquashDone]);
        status.set(PinnedRegsSquashDone);
    }

    /** Read the PC state of this instruction. */
    const PCStateBase &
    pcState() const
    {
        return *pc;
    }

    /** Set the PC state of this instruction. */
    void pcState(const PCStateBase &val)
    {
        if (!predPC && pc)
            saveSequentialTarget();
        set(pc, val);
    }

    bool readPredicate() const { return instFlags[Predicate]; }

    void
    setPredicate(bool val)
    {
        instFlags[Predicate] = val;

        if (traceData) {
            traceData->setPredicate(val);
        }
    }

    bool
    readMemAccPredicate() const
    {
        return instFlags[MemAccPredicate];
    }

    void
    setMemAccPredicate(bool val)
    {
        instFlags[MemAccPredicate] = val;
    }

    /** Sets the thread id. */
    void setTid(ThreadID tid) { threadNumber = tid; }

    /** Sets the pointer to the thread state. */
    void setThreadState(ThreadState *state) {
        thread = state;
        mmuControlGeneration = thread ? functional_mmu::generation(thread->getTC()) : 0;
    }

    /** Returns the thread context. */
    gem5::ThreadContext *tcBase() const;

  public:
    /** Is this instruction's memory access strictly ordered? */
    bool strictlyOrdered() const { return instFlags[IsStrictlyOrdered]; }
    void strictlyOrdered(bool so) { instFlags[IsStrictlyOrdered] = so; }

    /** Has this instruction generated a memory request. */
    bool hasRequest() const { return instFlags[ReqMade]; }
    /** Assert this instruction has generated a memory request. */
    void setRequest() { instFlags[ReqMade] = true; }
    /** Clear request and translation bookkeeping after request release. */
    void
    clearRequest()
    {
        instFlags.reset(ReqMade);
        translationStarted(false);
        translationCompleted(false);
    }

  public:
    /** Returns the number of consecutive store conditional failures. */
    unsigned int readStCondFailures() const;

    /** Sets the number of consecutive store conditional failures. */
    void setStCondFailures(unsigned int sc_failures);

  public:
    // monitor/mwait funtions
    void armMonitor(Addr address, Addr paddr);
    bool mwait(bool break_on_interrupt);
    AddressMonitor *getAddrMonitor();

  private:
    // hardware transactional memory
    uint64_t htmUid = -1;
    uint64_t htmDepth = 0;

  public:
    // Value -1 indicates that particular phase
    // hasn't happened (yet).
    /** Tick records used for the pipeline activity viewer. */
    Tick fetchTick = -1;      // instruction fetch is completed.
    Tick dispatchTick = MaxTick; // absolute IEW admission time
    int32_t decodeTick = -1;  // instruction enters decode phase
    int32_t renameTick = -1;  // instruction enters rename phase
    int32_t renameEndTick = -1; // instruction exits rename phase
    int32_t issueTick = -1;
    int32_t completeTick = -1;
    int32_t commitTick = -1;
    int32_t storeTick = -1;

    /* Values used by LoadToUse stat */
    // Source-read grant, before translation and any later cache retry.
    Cycles readGrant{0};
    Tick firstIssue = -1;
    Tick lastWakeDependents = -1;
    // Data bypass can precede the completion notice reaching the ROB.
    bool loadValueWritten = false;
    Tick loadCompleted = MaxTick;

    /** Reads a misc. register, including any side-effects the read
     * might have as defined by the architecture.
     */
    RegVal readMiscReg(int misc_reg);
    bool readX86FixedCounter(unsigned index, RegVal &value);

    /** Sets a misc. register, including any side-effects the write
     * might have as defined by the architecture.
     */
    void setMiscReg(int misc_reg, RegVal val);

    void orMiscReg(int misc_reg, RegVal bits)
    {
        if (!bits)
            return;
        auto &writes = pendingWrites().sticky;
        for (auto &[reg, mask] : writes) {
            if (reg == misc_reg) {
                mask |= bits;
                return;
            }
        }
        writes.emplace_back(misc_reg, bits);
    }

    /** Reads a misc. register, including any side-effects the read
     * might have as defined by the architecture.
     */
    RegVal readMiscRegOperand(const StaticInst *si, int idx);

    /** Sets a misc. register, including any side-effects the write
     * might have as defined by the architecture.
     */
    void setMiscRegOperand(const StaticInst *si, int idx, RegVal val);

    /** Called at the commit stage to update the misc. registers. */
    void updateMiscRegs();

    void forwardOldRegs(bool capture = false);
    /** Traps to handle specified fault. */
    void trap(const Fault &fault);

  public:

    // The register accessor methods provide the index of the
    // instruction's operand (e.g., 0 or 1), not the architectural
    // register index, to simplify the implementation of register
    // renaming.  We find the architectural register index by indexing
    // into the instruction's own operand index table.  Note that a
    // raw pointer to the StaticInst is provided instead of a
    // ref-counted StaticInstPtr to redice overhead.  This is fine as
    // long as these methods don't copy the pointer into any long-term
    // storage (which is pretty hard to imagine they would have reason
    // to do).

    RegVal getRegOperand(const StaticInst *si, int idx);

    void getRegOperand(const StaticInst *si, int idx, void *val);

    void *getWritableRegOperand(const StaticInst *si, int idx);

    /** @todo: Make results into arrays so they can handle multiple dest
     *  registers.
     */
    void setRegOperand(const StaticInst *si, int idx, RegVal val,
                       bool capture = false);

    void setRegOperand(const StaticInst *si, int idx,
                       const void *val);
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_DYN_INST_HH__
