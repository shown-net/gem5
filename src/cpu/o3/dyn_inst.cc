/*
 * Copyright (c) 2010-2011, 2021 ARM Limited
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
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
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

#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/frontend_record.hh"
#include "cpu/o3/stack_engine.hh"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>

#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/instruction_action.hh"
#include "arch/x86/isa.hh"
#include "arch/x86/regs/ccr.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"

#include "arch/generic/pcstate.hh"
#include "base/amo.hh"
#include "base/bitfield.hh"
#include "base/cprintf.hh"
#include "base/intmath.hh"
#include "base/trace.hh"
#include "base/types.hh"
#include "cpu/base.hh"
#include "cpu/checker/cpu.hh"
#include "cpu/exetrace.hh"
#include "cpu/inst_seq.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/inst_queue.hh"
#include "cpu/o3/lsq_unit.hh"
#include "cpu/o3/thread_state.hh"
#include "cpu/reg_class.hh"
#include "cpu/static_inst.hh"
#include "cpu/static_inst_fwd.hh"
#include "cpu/thread_context.hh"
#include "debug/DynInst.hh"
#include "debug/IQ.hh"
#include "debug/O3PipeView.hh"
#include "mem/request.hh"

namespace gem5
{

namespace o3
{

bool
DynInst::allowsBufferedStores() const
{
    return cpu->frontend && isNonSpeculative() && !isMemRef() &&
        X86ISA::spr::allowsBufferedStores(*staticInst);
}

bool
DynInst::repFunctional() const
{
    return repStringKind(macroop.get()) != RepStringKind::None &&
        !staticInst->isMemRef() && !isStoreData() &&
        !staticInst->isFirstMicroop() &&
        !staticInst->isLastMicroop();
}

Cycles
DynInst::repSetupLatency(Cycles &interval)
{
    const auto *x86 = static_cast<const X86ISA::X86StaticInst *>(macroop.get());
    const auto &form = x86->machInst;
    if (form.addrSize != 8 || form.segmentOverride ||
        form.mode.submode != X86ISA::SixtyFourBitMode ||
        !(tcBase()->readMiscRegNoEffect(X86ISA::misc_reg::MiscEnable) & 1))
        return Cycles(1);
    const bool copy = form.iform == XED_IFORM_REP_MOVSQ;
    const bool wide = copy || form.iform == XED_IFORM_REP_STOSQ;
    if (!wide && form.iform != XED_IFORM_REP_MOVSB &&
        form.iform != XED_IFORM_REP_STOSB)
        return Cycles(1);

    // Only read ready renamed inputs, never architectural register state.
    RegVal count = 0, source = 0, destination = 0;
    for (int i = 0; i < numSrcRegs(); ++i) {
        const auto r = srcRegIdx(i);
        if (r == X86ISA::int_reg::Rcx)
            count = getRegOperand(staticInst.get(), i);
        if (r == X86ISA::cc_reg::Df &&
            (getRegOperand(staticInst.get(), i) & X86ISA::DFBit))
            return Cycles(1);
        if (r == X86ISA::int_reg::Rdi)
            destination = getRegOperand(staticInst.get(), i);
        if (copy && r == X86ISA::int_reg::Rsi)
            source = getRegOperand(staticInst.get(), i);
    }

    // The SPR startup is paid by the first control operation only.
    // The selector and its redirected stream still take their normal
    // pipeline time. A scalar MOVSQ has a distinct delivery gap.
    if (wide && ((source | destination) & 7)) {
        // Scalar delivery is one qword per cycle. Only reserve the
        // first block: a longer string must re-enter selection.
        if (count)
            interval = Cycles(84 + std::min<RegVal>(count, 128));
        return Cycles(count ? 68 : 96);
    }
    if (wide && !count)
        return Cycles(48);
    if (!wide && count <= 128) {
        auto *isa = static_cast<X86ISA::ISA *>(tcBase()->getIsaPtr());
        const bool movsb = form.iform == XED_IFORM_REP_MOVSB;
        if (!isa->cpuid->supportsShortString(movsb, count == 0))
            return Cycles(1);
        interval = Cycles(movsb ? 10 : 9);
        return Cycles(7);
    }
    if (count <= (wide ? 48 : 384))
        return Cycles(wide ? 13 : 9);
    // The long path delivers pairs of lines. A partial first line
    // starts with the three-piece path, which reselects the remainder
    // itself. Do not charge the full long launch before that prefix.
    // A partial final pair incurs a separate masked-tail startup.
    const unsigned head = destination & 63;
    const bool tail = (head + (wide ? 8 * count : count)) & 127;
    return Cycles((head ? 7 : 19) + (tail ? 6 : 0));
}

bool
DynInst::canBatchRepCopy(Addr destination, unsigned bytes) const
{
    if (cpu->checker || inHtmTransactionalState() || !fetchedCodeBlockCount ||
        cpu->cacheLineSize() != 64)
        return false;
    for (unsigned i = 0; i < fetchedCodeBlockCount; ++i) {
        const Addr code = fetchedCodeBlocks[i];
        if (code >= destination && code - destination < bytes)
            return false;
    }
    return true;
}

bool
DynInst::isDelayedCommit() const
{
    // The ordinary loop has updated count and both pointers by its final ADD.
    // It is an architectural progress boundary, including unsupported fast
    // directions/forms. No speculative progress is committed here.
    if (repFunctional() && staticInst->microopRole() == MicroopRole::Add &&
        numDestRegs() == 1) {
        const auto dest = destRegIdx(0);
        const auto kind = repStringKind(macroop.get());
        if (dest.is(IntRegClass) &&
            ((kind == RepStringKind::Copy && dest == X86ISA::int_reg::Rsi) ||
             (kind == RepStringKind::Store && dest == X86ISA::int_reg::Rdi)))
            return false;
    }
    return staticInst->isDelayedCommit();
}

bool
DynInst::allocatesFlagEntry() const
{
    // TEST/CMP expose several CC fragments for one integer result.
    // An arithmetic instruction writing a GPR already owns its entry.
    if (eliminatedMove || !numDestRegs(CCRegClass) ||
        numDestRegs(CCRegClass) != numDestRegs())
        return false;
    for (unsigned i = 0; i < numDestRegs(); ++i)
        if (destRegIdx(i) == X86ISA::cc_reg::Zaps)
            return true;
    return false;
}

unsigned
DynInst::hardwareDestEntries(RegClassType type) const
{
    if (eliminatedMove)
        return 0;
    auto *isa = tcBase()->getIsaPtr();
    unsigned groups = allocatesInternalLoadValue() &&
        macroop->internalLoadValue->operand.is(type);
    if (type == IntRegClass && allocatesFlagEntry())
        ++groups;
    for (unsigned i = 0; i < numDestRegs(); ++i) {
        const auto reg = destRegIdx(i).flatten(*isa);
        if (!reg.is(type) || (reg.regClass().isFunctional(reg) &&
                             !allocatesTemporaryEntry(i)) ||
            (stackTrackedWrite && reg == X86ISA::int_reg::Rsp.flatten(*isa)))
            continue;
        const auto group = reg.regClass().regAllocationGroup(reg);
        bool seen = false;
        for (unsigned j = 0; j < i; ++j) {
            const auto prior = destRegIdx(j).flatten(*isa);
            if (prior.is(type) && !prior.regClass().isFunctional(prior) &&
                !(stackTrackedWrite &&
                  prior == X86ISA::int_reg::Rsp.flatten(*isa)) &&
                prior.regClass().regAllocationGroup(prior) == group) {
                seen = true;
                break;
            }
        }
        groups += !seen;
    }
    return type == FloatRegClass && groups && stageDemand.floatWideEntries ?
        stageDemand.floatWideEntries : groups;
}

bool
DynInst::allocatesInternalLoadValue() const
{
    // Only an allocation/retirement group carries the whole instruction
    // through admission, fault handling, and re-execution as one unit.
    return macroop && macroop->internalLoadValue && allocationGroup &&
        !cpu->checker && staticInst->isFirstMicroop() &&
        allocationGroup->leader == seqNum && retirementKey() == seqNum &&
        allocationGroup->end == seqNum +
            allocationGroup->stride * (allocationGroup->branch ? 2 : 1) &&
        retirementEnd() == allocationGroup->end;
}

PhysRegIdPtr
DynInst::lastTemporaryOperand() const
{
    const auto &demand = staticInst->temporaryDemand;
    if (demand && demand->lastUse) {
        for (unsigned i = 0; i < numSrcRegs(); ++i)
            if (srcRegIdx(i) == *demand->lastUse)
                return renamedSrcIdx(i);
    }
    return nullptr;
}

DynInst::DynInst(const Arrays &arrays, const StaticInstPtr &static_inst,
        const StaticInstPtr &_macroop, InstSeqNum seq_num, CPU *_cpu)
    : seqNum(seq_num), staticInst(static_inst), cpu(_cpu),
      _numSrcs(arrays.numSrcs), _numDests(arrays.numDests),
      _flatDestIdx(arrays.flatDestIdx), _destIdx(arrays.destIdx),
      _prevDestIdx(arrays.prevDestIdx), _srcIdx(arrays.srcIdx),
      _readySrcIdx(arrays.readySrcIdx), macroop(_macroop)
{
    std::fill(_readySrcIdx, _readySrcIdx + (numSrcs() + 7) / 8, 0);

    status.reset();

    instFlags.reset();
    instFlags[RecordResult] = cpu && cpu->checker;
    instFlags[Predicate] = true;
    instFlags[MemAccPredicate] = true;

#ifndef NDEBUG
    ++cpu->instcount;
    // ROB/IDQ capacity counts hardware units. REP functional followers and
    // squashed members awaiting normal cleanup have no one-to-one relation
    // to those units, so a fixed DynInst population limit is not valid.

    DPRINTF(DynInst,
        "DynInst: [sn:%lli] Instruction created. Instcount for %s = %i\n",
        seqNum, cpu->name(), cpu->instcount);
#endif

#ifdef GEM5_DEBUG
    cpu->snList.insert(seqNum);
#endif

}

DynInst::DynInst(const Arrays &arrays, const StaticInstPtr &static_inst,
        const StaticInstPtr &_macroop, const PCStateBase &_pc,
        const PCStateBase &pred_pc, InstSeqNum seq_num, CPU *_cpu)
    : DynInst(arrays, static_inst, _macroop, seq_num, _cpu)
{
    set(pc, _pc);
    set(predPC, pred_pc);
}

DynInst::DynInst(const Arrays &arrays, const StaticInstPtr &_staticInst,
        const StaticInstPtr &_macroop)
    : DynInst(arrays, _staticInst, _macroop, 0, nullptr)
{}

DynInst::DynInst(const Arrays &arrays, const StaticInstPtr &instruction,
        const StaticInstPtr &macro, std::unique_ptr<PCStateBase> at,
        std::unique_ptr<PCStateBase> predicted, InstSeqNum seq, CPU *owner)
    : DynInst(arrays, instruction, macro, seq, owner)
{
    pc = std::move(at);
    predPC = std::move(predicted);
}

/*
 * This custom "new" operator uses the default "new" operator to allocate space
 * for a DynInst, but also pads out the number of bytes to make room for some
 * extra structures the DynInst needs. We save time and improve performance by
 * only going to the heap once to get space for all these structures.
 *
 * When a DynInst is allocated with new, the compiler will call this "new"
 * operator with "count" set to the number of bytes it needs to store the
 * DynInst. We ultimately call into the default new operator to get those
 * bytes, but before we do, we pad out "count" so that there will be extra
 * space for some structures the DynInst needs. We take into account both the
 * absolute size of these structures, and also what alignment they need.
 *
 * Once we've gotten a buffer large enough to hold the DynInst itself and these
 * extra structures, we construct the extra bits using placement new. This
 * constructs the structures in place in the space we created for them.
 *
 * Next, we return the buffer as the result of our operator. The compiler takes
 * that buffer and constructs the DynInst in the beginning of it using the
 * DynInst constructor.
 *
 * To avoid having to calculate where these extra structures are twice, once
 * when making room for them and initializing them, and then once again in the
 * DynInst constructor, we also pass in a structure called "arrays" which holds
 * pointers to them. The fields of "arrays" are initialized in this operator,
 * and are then consumed in the DynInst constructor.
 */
void *
DynInst::operator new(size_t count, Arrays &arrays)
{
    // Convenience variables for brevity.
    const auto num_dests = arrays.numDests;
    const auto num_srcs = arrays.numSrcs;

    // Figure out where everything will go.
    uintptr_t inst = 0;
    size_t inst_size = count;

    uintptr_t flat_dest_idx = roundUp(inst + inst_size, alignof(RegId));
    size_t flat_dest_idx_size = sizeof(*arrays.flatDestIdx) * num_dests;

    uintptr_t dest_idx =
        roundUp(flat_dest_idx + flat_dest_idx_size, alignof(PhysRegIdPtr));
    size_t dest_idx_size = sizeof(*arrays.destIdx) * num_dests;

    uintptr_t prev_dest_idx =
        roundUp(dest_idx + dest_idx_size, alignof(PhysRegIdPtr));
    size_t prev_dest_idx_size = sizeof(*arrays.prevDestIdx) * num_dests;

    uintptr_t src_idx =
        roundUp(prev_dest_idx + prev_dest_idx_size, alignof(PhysRegIdPtr));
    size_t src_idx_size = sizeof(*arrays.srcIdx) * num_srcs;

    uintptr_t ready_src_idx =
        roundUp(src_idx + src_idx_size, alignof(uint8_t));
    size_t ready_src_idx_size =
        sizeof(*arrays.readySrcIdx) * ((num_srcs + 7) / 8);

    // Figure out how much space we need in total.
    size_t total_size = ready_src_idx + ready_src_idx_size;
    const auto divide_offset = roundUp(total_size, alignof(DivideResults));
    if (arrays.hasDivideResults)
        total_size = divide_offset + sizeof(DivideResults);

    // Actually allocate it.
    uint8_t *buf = (uint8_t *)::operator new(total_size);

    // Fill in "arrays" with pointers to all the arrays.
    arrays.flatDestIdx = (RegId *)(buf + flat_dest_idx);
    arrays.destIdx = (PhysRegIdPtr *)(buf + dest_idx);
    arrays.prevDestIdx = (PhysRegIdPtr *)(buf + prev_dest_idx);
    arrays.srcIdx = (PhysRegIdPtr *)(buf + src_idx);
    arrays.readySrcIdx = (uint8_t *)(buf + ready_src_idx);

    // Initialize all the extra components.
    new (arrays.flatDestIdx) RegId[num_dests];
    new (arrays.destIdx) PhysRegIdPtr[num_dests];
    new (arrays.prevDestIdx) PhysRegIdPtr[num_dests];
    new (arrays.srcIdx) PhysRegIdPtr[num_srcs];
    new (arrays.readySrcIdx) uint8_t[ready_src_idx_size];
    if (arrays.hasDivideResults)
        new (buf + divide_offset) DivideResults;

    return buf;
}

DynInst::DivideResults &
DynInst::divideResults() const
{
    assert(staticInst->intDivide().bytes);
    auto address = reinterpret_cast<uintptr_t>(_readySrcIdx) +
                   (numSrcRegs() + 7) / 8;
    return *reinterpret_cast<DivideResults *>(
        roundUp(address, alignof(DivideResults)));
}

// Because of the custom "new" operator that allocates more bytes than the
// size of the DynInst object, AddressSanitizer throw new-delete-type-mismatch.
// Adding a custom delete function is enough to shut down this false positive
void
DynInst::operator delete(void *ptr)
{
    ::operator delete(ptr);
}

DynInst::~DynInst()
{
    if (thread) functional_mmu::destroy(tcBase(), seqNum, mmuControlGeneration);
    if (stackSync && isSquashed() && cpu && cpu->stackEngine)
        cpu->stackEngine->noteSyncSquashed();
    /*
     * The buffer this DynInst occupies also holds some of the structures it
     * points to. We need to call their destructors manually to make sure that
     * they're cleaned up appropriately, but we don't need to free their memory
     * explicitly since that's part of the DynInst's buffer and is already
     * going to be freed as part of deleting the DynInst.
     */
    for (int i = 0; i < _numDests; i++) {
        _flatDestIdx[i].~RegId();
        _destIdx[i].~PhysRegIdPtr();
        _prevDestIdx[i].~PhysRegIdPtr();
    }

    for (int i = 0; i < _numSrcs; i++)
        _srcIdx[i].~PhysRegIdPtr();

    for (int i = 0; i < ((_numSrcs + 7) / 8); i++)
        _readySrcIdx[i].~uint8_t();

#if TRACING_ON
    if (debug::O3PipeView) {
        Tick fetch = fetchTick;
        // fetchTick can be -1 if the instruction fetched outside the trace
        // window.
        if (fetch != -1) {
            Tick val;
            // Print info needed by the pipeline activity viewer.
            DPRINTFR(O3PipeView, "O3PipeView:fetch:%llu:0x%08llx:%d:%llu:%s\n",
                     fetch,
                     pcState().instAddr(),
                     pcState().microPC(),
                     seqNum,
                     staticInst->disassemble(pcState().instAddr()));

            val = (decodeTick == -1) ? 0 : fetch + decodeTick;
            DPRINTFR(O3PipeView, "O3PipeView:decode:%llu\n", val);
            val = (renameTick == -1) ? 0 : fetch + renameTick;
            DPRINTFR(O3PipeView, "O3PipeView:rename:%llu\n", val);
            val = (dispatchTick == MaxTick) ? 0 : dispatchTick;
            DPRINTFR(O3PipeView, "O3PipeView:dispatch:%llu\n", val);
            val = (issueTick == -1) ? 0 : fetch + issueTick;
            DPRINTFR(O3PipeView, "O3PipeView:issue:%llu\n", val);
            val = (completeTick == -1) ? 0 : fetch + completeTick;
            DPRINTFR(O3PipeView, "O3PipeView:complete:%llu\n", val);
            val = (commitTick == -1) ? 0 : fetch + commitTick;

            Tick valS = (storeTick == -1) ? 0 : fetch + storeTick;
            DPRINTFR(O3PipeView, "O3PipeView:retire:%llu:store:%llu\n",
                    val, valS);
        }
    }
#endif

    delete [] memData;
    delete traceData;
    fault = NoFault;

#ifndef NDEBUG
    --cpu->instcount;

    DPRINTF(DynInst,
        "DynInst: [sn:%lli] Instruction destroyed. Instcount for %s = %i\n",
        seqNum, cpu->name(), cpu->instcount);
#endif
#ifdef GEM5_DEBUG
    cpu->snList.erase(seqNum);
#endif
};


#ifdef GEM5_DEBUG
void
DynInst::dumpSNList()
{
    std::set<InstSeqNum>::iterator sn_it = cpu->snList.begin();

    int count = 0;
    while (sn_it != cpu->snList.end()) {
        cprintf("%i: [sn:%lli] not destroyed\n", count, (*sn_it));
        count++;
        sn_it++;
    }
}
#endif

void
DynInst::dump()
{
    cprintf("T%d : %#08d `", threadNumber, pc->instAddr());
    std::cout << staticInst->disassemble(pc->instAddr());
    cprintf("'\n");
}

void
DynInst::dump(std::string &outstring)
{
    std::ostringstream s;
    s << "T" << threadNumber << " : 0x" << pc->instAddr() << " "
      << staticInst->disassemble(pc->instAddr());

    outstring = s.str();
}

void
DynInst::setSourceSegments(unsigned index,
                           const std::vector<RegisterSegments::Source> &parts)
{
    panic_if(index >= numSrcRegs() || parts.empty() || readySrcIdx(index),
             "Invalid segmented source");
    if (segmentedSources.empty()) segmentedSources.resize(numSrcRegs());
    auto &target = segmentedSources.at(index);
    panic_if(!target.empty(), "Segmented source bound twice");
    uint64_t masks = 0;
    for (const auto &part : parts) {
        panic_if(!part.reg || !part.mask || (masks & part.mask),
                 "Invalid segmented source component");
        target.push_back({part.mask, part.reg, false, {}});
        masks |= part.mask;
    }
    renameSrcReg(index, parts.front().reg);
}

void
DynInst::markSegmentSourceReady(unsigned index, PhysRegIdPtr reg)
{
    auto &parts = segmentedSources.at(index);
    bool found = false;
    for (auto &part : parts) {
        if (part.reg == reg) {
            part.ready = true;
            found = true;
        }
    }
    panic_if(!found, "Unmatched segmented source wakeup");
    if (!readySrcIdx(index) && std::all_of(parts.begin(), parts.end(),
            [](const auto &part) { return part.ready; }))
        markSrcRegReady(index);
}

void
DynInst::bindSegmentSources(unsigned index, const ResultForwarding &forwarding)
{
    for (auto &part : segmentedSources.at(index))
        part.forwarding = forwarding.source(part.reg);
}

void
DynInst::markSrcRegReady()
{
    DPRINTF(IQ, "[sn:%lli] has %d ready out of %d sources. RTI %d)\n",
            seqNum, readyRegs+1, numSrcRegs(), readyToIssue());
    if (++readyRegs == numSrcRegs()) {
        setCanIssue();
    }
}

void
DynInst::markSrcRegReady(RegIndex src_idx)
{
    readySrcIdx(src_idx, true);
    markSrcRegReady();
}


void
DynInst::setSquashed()
{
    markSquashed();

    if (!isPinnedRegsRenamed() || isPinnedRegsSquashDone())
        return;

    // This inst has been renamed already so it may go through rename
    // again (e.g. if the squash is due to memory access order violation).
    // Reset the write counters for all pinned destination register to ensure
    // that they are in a consistent state for a possible re-rename. This also
    // ensures that dest regs will be pinned to the same phys register if
    // re-rename happens.
    for (int idx = 0; idx < numDestRegs(); idx++) {
        PhysRegIdPtr phys_dest_reg = renamedDestIdx(idx);
        if (phys_dest_reg->isPinned()) {
            phys_dest_reg->incrNumPinnedWrites();
            if (isPinnedRegsWritten())
                phys_dest_reg->incrNumPinnedWritesToComplete();
        }
    }
    setPinnedRegsSquashDone();
}

void
DynInst::prepareResultValues(unsigned port, Tick nominal_at, Tick available_at)
{
    resultValues.resize(numDestRegs());
    resultPort = port;
    resultNominalTick = nominal_at;
    scheduledResultTick = available_at;
}

void
DynInst::prepareEdgeResultValues(unsigned port, std::vector<Tick> available)
{
    panic_if(available.size() != numDestRegs(), "Invalid edge result times");
    prepareResultValues(port, MaxTick);
    // One grant fixes the port for every edge output. Only separately
    // captured named computations can require distinct result ports.
    stagedResultTicks = std::move(available);
}

void
DynInst::prepareNamedResultValues(unsigned port)
{
    prepareResultValues(port, MaxTick);
    stagedResultTicks.assign(numDestRegs(), MaxTick);
    stagedResultPorts.assign(numDestRegs(), port);
}

void
DynInst::setNamedResultPort(uint64_t outputs, unsigned port)
{
    for (uint64_t pending = outputs; pending; pending &= pending - 1)
        stagedResultPorts.at(findLsbSet(pending)) = port;
}

void
DynInst::evaluateComputation(unsigned operation, uint64_t outputs,
        Tick available, const std::vector<RegVal> &inputs)
{
    panic_if(isSquashed() || fault != NoFault,
             "Attempt to compute a cancelled instruction");
    for (uint64_t pending = outputs; pending; pending &= pending - 1)
        stagedResultTicks.at(findLsbSet(pending)) = available;
    captureResultValues = true;
    computationOutputMask = outputs;
    sampledActionInputs = &inputs;
    const bool previous = thread->noSquashFromTC;
    thread->noSquashFromTC = true;
    fault = staticInst->executeComputation(operation, this, traceData);
    thread->noSquashFromTC = previous;
    sampledActionInputs = nullptr;
    computationOutputMask = ~uint64_t(0);
    captureResultValues = false;
    resourceEvaluated = true;
}

void
DynInst::evaluateResultValues(Tick available_at,
                              const std::vector<RegVal> *inputs)
{
    panic_if(resourceEvaluated, "Integer operation evaluated twice");
    captureResultValues = true;
    sampledActionInputs = inputs;
    execute();
    if (!readPredicate())
        forwardOldRegs();
    captureResultValues = false;
    sampledActionInputs = nullptr;
    resourceEvaluated = true;
    resultAvailableTick = available_at;
    // All input values have been consumed. Downstream work uses our results,
    // not this chain of producer references; retaining it delays reclamation
    // and makes a long recurrence unwind recursively at the window boundary.
    clearSourceResults();
}

void
DynInst::writeResultValues()
{
    for (RegIndex i = 0; i < resultValues.size(); ++i) {
        if (resultValues[i])
            cpu->setReg(renamedDestIdx(i), *resultValues[i], threadNumber);
    }
}

Fault
DynInst::execute()
{
    if (stackSync && cpu->stackEngine)
        cpu->stackEngine->noteSyncExecuted();
    // @todo: Pretty convoluted way to avoid squashing from happening
    // when using the TC during an instruction's execution
    // (specifically for instructions that have side-effects that use
    // the TC).  Fix this.
    bool no_squash_from_TC = thread->noSquashFromTC;
    thread->noSquashFromTC = true;

    fault = staticInst->execute(this, traceData);

    thread->noSquashFromTC = no_squash_from_TC;

    return fault;
}

Fault
DynInst::initiateAcc()
{
    // @todo: Pretty convoluted way to avoid squashing from happening
    // when using the TC during an instruction's execution
    // (specifically for instructions that have side-effects that use
    // the TC).  Fix this.
    bool no_squash_from_TC = thread->noSquashFromTC;
    thread->noSquashFromTC = true;

    fault = staticInst->initiateAcc(this, traceData);

    thread->noSquashFromTC = no_squash_from_TC;

    return fault;
}

Fault
DynInst::completeAcc(PacketPtr pkt)
{
    // @todo: Pretty convoluted way to avoid squashing from happening
    // when using the TC during an instruction's execution
    // (specifically for instructions that have side-effects that use
    // the TC).  Fix this.
    bool no_squash_from_TC = thread->noSquashFromTC;
    thread->noSquashFromTC = true;

    if (cpu->checker) {
        if (isStoreConditional()) {
            reqToVerify->setExtraData(pkt->req->getExtraData());
        }
    }

    fault = staticInst->completeAcc(pkt, this, traceData);

    thread->noSquashFromTC = no_squash_from_TC;

    return fault;
}

void
DynInst::trap(const Fault &fault)
{
    cpu->trap(fault, threadNumber, staticInst);
}

Fault
DynInst::initiateMemRead(Addr addr, unsigned size, Request::Flags flags,
                               const std::vector<bool> &byte_enable)
{
    assert(byte_enable.size() == size);
    return cpu->pushRequest(
        dynamic_cast<DynInstPtr::PtrType>(this),
        /* ld */ true, nullptr, size, addr, flags, nullptr, nullptr,
        byte_enable);
}

Fault
DynInst::initiateMemMgmtCmd(Request::Flags flags)
{
    const unsigned int size = 8;
    return cpu->pushRequest(
            dynamic_cast<DynInstPtr::PtrType>(this),
            /* ld */ true, nullptr, size, 0x0ul, flags, nullptr, nullptr,
            std::vector<bool>(size, true));
}

Fault
DynInst::writeMem(uint8_t *data, unsigned size, Addr addr,
                        Request::Flags flags, uint64_t *res,
                        const std::vector<bool> &byte_enable)
{
    assert(byte_enable.size() == size);
    return cpu->pushRequest(
        dynamic_cast<DynInstPtr::PtrType>(this),
        /* st */ false, data, size, addr, flags, res, nullptr,
        byte_enable);
}

Fault
DynInst::initiateStoreAddress(Addr addr, unsigned size, Request::Flags flags)
{
    return writeMem(nullptr, size, addr, flags, nullptr,
                    std::vector<bool>(size, true));
}

Fault
DynInst::writeStoreData(uint8_t *data, unsigned size)
{
    return cpu->writeStoreData(this, data, size);
}

Fault
DynInst::initiateMemAMO(Addr addr, unsigned size, Request::Flags flags,
                              AtomicOpFunctorPtr amo_op)
{
    // atomic memory instructions do not have data to be written to memory yet
    // since the atomic operations will be executed directly in cache/memory.
    // Therefore, its `data` field is nullptr.
    // Atomic memory requests need to carry their `amo_op` fields to cache/
    // memory
    return cpu->pushRequest(
            dynamic_cast<DynInstPtr::PtrType>(this),
            /* atomic */ false, nullptr, size, addr, flags, nullptr,
            std::move(amo_op), std::vector<bool>(size, true));
}

void
DynInst::demapPage(Addr vaddr, uint64_t asn)
{
    functional_mmu::OwnerScope mmu_owner(
        tcBase(), seqNum, fastsim::fst::mmuctl::Application::Immediate,
        mmuControlGeneration);
    cpu->demapPage(vaddr, asn);
}

int
DynInst::cpuId() const
{ return cpu->cpuId(); }

uint32_t
DynInst::socketId() const
{ return cpu->socketId(); }

RequestorID
DynInst::requestorId() const
{ return cpu->dataRequestorId(); }

void
DynInst::armMonitor(Addr address, Addr paddr)
{ cpu->armMonitor(threadNumber, address, paddr); }

bool
DynInst::mwait(bool break_on_interrupt)
{ return cpu->mwait(threadNumber, break_on_interrupt); }

AddressMonitor *
DynInst::getAddrMonitor()
{ return cpu->getCpuAddrMonitor(threadNumber); }

RegVal
DynInst::readMiscReg(int misc_reg)
{ return cpu->readMiscReg(misc_reg, threadNumber); }

bool
DynInst::readX86FixedCounter(unsigned index, RegVal &value)
{
    // The SPR calibration CPU has one hardware thread. Its active cycle
    // statistic is an aggregate on O3 CPUs configured with SMT.
    if (cpu->numThreads != 1)
        return false;

    switch (index) {
      case 0:
        value = cpu->commitStats[threadNumber]->numInsts.value();
        return true;
      case 1:
        cpu->unhaltedClockStats.account();
        value = cpu->unhaltedClockStats.THREAD.value();
        return true;
      default:
        return false;
    }
}

void
DynInst::setMiscReg(int misc_reg, RegVal val)
{
    /** Writes to misc. registers are recorded and deferred until the
     * commit stage, when updateMiscRegs() is called. First, check if
     * the misc reg has been written before and update its value to be
     * committed instead of making a new entry. If not, make a new
     * entry and record the write.
     */
    for (auto &idx : _destMiscRegIdx) {
        if (idx == misc_reg) {
            return;
        }
    }

    _destMiscRegIdx.push_back(misc_reg);
    _destMiscRegVal.push_back(val);
}

RegVal
DynInst::readMiscRegOperand(const StaticInst *si, int idx)
{
    const RegId &reg = si->srcRegIdx(idx);
    assert(reg.is(MiscRegClass));
    return cpu->readMiscReg(reg.index(), threadNumber);
}

void
DynInst::setMiscRegOperand(const StaticInst *si, int idx, RegVal val)
{
    const RegId &reg = si->destRegIdx(idx);
    assert(reg.is(MiscRegClass));
    setMiscReg(reg.index(), val);

    // An interrupt flag write is ordered by the committed misc-register
    // scoreboard. Publishing it in execute also would expose IF before
    // retirement and lose the old IF needed to recognize an STI shadow.
    if (reg.index() != X86ISA::misc_reg::Rflags &&
        !reg.regClass().isSerializing(reg)) {
        assert(isNonSpeculative());
        const bool no_squash_from_TC = thread->noSquashFromTC;
        thread->noSquashFromTC = true;
        functional_mmu::OwnerScope mmu_owner(
            tcBase(), seqNum, fastsim::fst::mmuctl::Application::Immediate,
            mmuControlGeneration);
        cpu->setMiscReg(reg.index(), val, threadNumber);
        thread->noSquashFromTC = no_squash_from_TC;
    }
}

void
DynInst::updateMiscRegs()
{
    // Normal O3 stores retire before the memory response. They cannot
    // rely on the timing completeAcc hook to publish implicit MMX state.
    if (isStore() && isLastMicroop()) {
        const auto *op = dynamic_cast<const X86ISA::X86StaticInst *>(
            staticInst.get());
        if (op && op->entersMmx)
            op->writeMmxState(this);
    }
    // @todo: Pretty convoluted way to avoid squashing from happening when
    // using the TC during an instruction's execution (specifically for
    // instructions that have side-effects that use the TC).  Fix this.
    // See cpu/o3/dyn_inst_impl.hh.
    bool no_squash_from_TC = thread->noSquashFromTC;
    thread->noSquashFromTC = true;

    for (int i = 0; i < _destMiscRegIdx.size(); i++) {
        functional_mmu::OwnerScope mmu_owner(
            tcBase(), seqNum, fastsim::fst::mmuctl::Application::Deferred,
            mmuControlGeneration);
        cpu->setMiscReg(_destMiscRegIdx[i], _destMiscRegVal[i], threadNumber);
    }
    for (const auto &entry : _orMiscRegs) {
        functional_mmu::OwnerScope mmu_owner(
            tcBase(), seqNum, fastsim::fst::mmuctl::Application::Deferred,
            mmuControlGeneration);
        cpu->setMiscReg(entry.first,
            cpu->readMiscRegNoEffect(entry.first, threadNumber) | entry.second,
            threadNumber);
    }

    thread->noSquashFromTC = no_squash_from_TC;
}

void
DynInst::forwardOldRegs()
{
    for (int idx = 0; idx < numDestRegs(); idx++) {
        PhysRegIdPtr prev_phys_reg = prevDestIdx(idx);
        const RegId &original_dest_reg = staticInst->destRegIdx(idx);
        const auto bytes = original_dest_reg.regClass().regBytes();

        // Registers which aren't renamed don't need to be forwarded.
        if (!original_dest_reg.isRenameable()) {
            continue;
        }

        if (bytes == sizeof(RegVal)) {
            RegVal old = cpu->getReg(prev_phys_reg, threadNumber);
            if (idx < oldSegmentedDests.size() && oldSegmentedDests[idx]) {
                old = 0;
                for (const auto &part : oldSegmentedDests[idx]->sources)
                    old |= cpu->getReg(part.reg, threadNumber) & part.mask;
            }
            setRegOperand(staticInst.get(), idx, old);
        } else {
            const size_t size = original_dest_reg.regClass().regBytes();
            auto val = std::make_unique<uint8_t[]>(size);
            cpu->getReg(prev_phys_reg, val.get(), threadNumber);
            setRegOperand(staticInst.get(), idx, val.get());
        }
    }
}

RegVal
DynInst::getRegOperand(const StaticInst *si, int idx)
{
    if (sampledActionInputs)
        return sampledActionInputs->at(idx);
    const auto &segments = sourceSegments(idx);
    if (!segments.empty()) {
        RegVal value = 0;
        for (const auto &part : segments) {
            RegVal fragment;
            const auto *live = std::get_if<ResultForwarding::LiveIntegerSource>(
                &part.forwarding);
            if (live) {
                panic_if(!live->producer->hasResultValue(live->destination) ||
                         live->producer->resultAvailableAt(live->destination) > curTick(),
                         "Consumer read a segmented result before its value was available");
                fragment = live->producer->resultValue(live->destination);
            } else {
                fragment = cpu->getReg(part.reg, threadNumber);
            }
            value |= fragment & part.mask;
        }
        if (idx < 64 && (stackSourceMask & (uint64_t(1) << idx)))
            value += uint64_t(stackSourceDelta);
        return value;
    }
    const PhysRegIdPtr reg = renamedSrcIdx(idx);
    if (reg->is(InvalidRegClass)) {
        return 0;
    }
    RegVal value;
    const auto *ref = idx < sourceResultValues.size() ?
        std::get_if<ResultForwarding::LiveIntegerSource>(
            &sourceResultValues[idx]) : nullptr;
    if (ref) {
        panic_if(!ref->producer->hasResultValue(ref->destination) ||
                 ref->producer->resultAvailableAt(ref->destination) > curTick(),
                 "Consumer read a result before its value was available");
        value = ref->producer->resultValue(ref->destination);
    } else {
        value = cpu->getReg(reg, threadNumber);
    }
    if (idx < 64 && (stackSourceMask & (uint64_t(1) << idx)))
        value += uint64_t(stackSourceDelta);
    return value;
}

void
DynInst::getRegOperand(const StaticInst *si, int idx, void *val)
{
    if (!sourceSegments(idx).empty()) {
        *static_cast<RegVal *>(val) = getRegOperand(si, idx);
        return;
    }
    const PhysRegIdPtr reg = renamedSrcIdx(idx);
    if (reg->is(InvalidRegClass)) {
        return;
    }
    cpu->getReg(reg, val, threadNumber);
    if (idx < 64 && (stackSourceMask & (uint64_t(1) << idx)))
        *static_cast<RegVal *>(val) += uint64_t(stackSourceDelta);
}

void *
DynInst::getWritableRegOperand(const StaticInst *si, int idx)
{ return cpu->getWritableReg(renamedDestIdx(idx), threadNumber); }

void
DynInst::setRegOperand(const StaticInst *si, int idx, RegVal val)
{
    if (captureResultValues && idx < 64 &&
        !(computationOutputMask & (uint64_t(1) << idx)))
        return;
    const PhysRegIdPtr reg = renamedDestIdx(idx);
    if (reg->is(InvalidRegClass)) {
        return;
    }
    if (captureResultValues)
        resultValues.at(idx) = val;
    else
        cpu->setReg(reg, val, threadNumber);
    setResult(reg->regClass(), val);
}

void
DynInst::setRegOperand(const StaticInst *si, int idx, const void *val)
{
    const PhysRegIdPtr reg = renamedDestIdx(idx);
    if (reg->is(InvalidRegClass)) {
        return;
    }
    cpu->setReg(reg, val, threadNumber);
    setResult(reg->regClass(), val);
}

BaseCPU *
DynInst::getCpuPtr()
{ return cpu; }

ContextID
DynInst::contextId() const
{ return thread->contextId(); }

gem5::ThreadContext *
DynInst::tcBase() const
{ return thread->getTC(); }

void
DynInst::clearInIQ()
{
    assert(iq && isInIQ());
    iq->remove(this);
}

unsigned int
DynInst::readStCondFailures() const
{ return thread->storeCondFailures; }

void
DynInst::setStCondFailures(unsigned int sc_failures)
{ thread->storeCondFailures = sc_failures; }

} // namespace o3
} // namespace gem5
