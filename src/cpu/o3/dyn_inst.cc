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
DynInst::isMxcsrStore() const
{
    const auto *x86 = dynamic_cast<const X86ISA::X86StaticInst *>(
        macroop.get());
    return x86 && x86->machInst.iclass == XED_ICLASS_STMXCSR;
}

int
DynInst::directionDestination() const
{
    if (!isLastMicroop() || !macroop || !macroop->usesMicrocodeService())
        return -1;
    const auto &op = static_cast<const X86ISA::X86StaticInst &>(*macroop);
    if (op.machInst.iclass != XED_ICLASS_CLD &&
        op.machInst.iclass != XED_ICLASS_STD)
        return -1;
    for (unsigned i = 0; i < numDestRegs(); ++i)
        if (destRegIdx(i) == X86ISA::cc_reg::Df)
            return i;
    return -1;
}

bool
DynInst::changesStringDirection() const
{
    const int i = directionDestination();
    if (i < 0)
        return false;
    const auto &op = static_cast<const X86ISA::X86StaticInst &>(*macroop);
    const bool next = op.machInst.iclass == XED_ICLASS_STD;
    const auto old = cpu->getReg(prevDestIdx(i), threadNumber);
    return bool(old & X86ISA::DFBit) != next;
}

bool
DynInst::repFunctional() const
{
    return repStringKind(macroop.get()) != RepStringKind::None &&
        !staticInst->isMemRef() && !isStoreData() &&
        !staticInst->isFirstMicroop() &&
        !staticInst->isLastMicroop();
}

RepService
DynInst::repService()
{
    const auto *x86 = static_cast<const X86ISA::X86StaticInst *>(macroop.get());
    const auto &form = x86->machInst;
    if (form.addrSize != 8 || form.segmentOverride ||
        form.mode.submode != X86ISA::SixtyFourBitMode ||
        !(tcBase()->readMiscRegNoEffect(X86ISA::misc_reg::MiscEnable) & 1))
        return {};
    const bool copy = form.iform == XED_IFORM_REP_MOVSQ ||
                      form.iform == XED_IFORM_REP_MOVSB;
    const bool wide = form.iform == XED_IFORM_REP_MOVSQ ||
                      form.iform == XED_IFORM_REP_STOSQ;
    if (!copy && !wide && form.iform != XED_IFORM_REP_STOSB)
        return {};

    // The selector reads its own inputs, including the direction flag.
    RegVal count = 0, source = 0, destination = 0;
    bool backwards = false;
    for (int i = 0; i < numSrcRegs(); ++i) {
        const auto r = srcRegIdx(i);
        if (r == X86ISA::int_reg::Rcx)
            count = getRegOperand(staticInst.get(), i);
        if (r == X86ISA::cc_reg::Df)
            backwards = getRegOperand(staticInst.get(), i) & X86ISA::DFBit;
        if (r == X86ISA::int_reg::Rdi)
            destination = getRegOperand(staticInst.get(), i);
        if (copy && r == X86ISA::int_reg::Rsi)
            source = getRegOperand(staticInst.get(), i);
    }
    auto *isa = static_cast<X86ISA::ISA *>(tcBase()->getIsaPtr());
    const bool shortString = !wide && count <= 128 &&
        isa->cpuid->supportsShortString(copy, count == 0);
    if (!wide && !backwards && count <= 128 && !shortString)
        return {};
    return RepService::select(copy, wide, count, source, destination,
                              backwards, shortString);
}

Cycles
DynInst::repSetupLatency(Cycles &interval)
{
    const auto service = repService();
    using Route = RepService::Route;
    switch (service.route) {
      case Route::None:
        return Cycles(1);
      case Route::Scalar:
        if (service.backwards) {
            // A descending copy uses one access per element. Hold the
            // selector through the first suffix but let the following
            // suffix claim its own resources. Scalar stores already
            // include the ordinary loop's entry and exit branches.
            if (!service.elements) {
                // Nothing reaches the data loop. The selector remains
                // occupied until the empty exit can redirect the stream.
                interval = Cycles(service.wide ? 62 : 43);
                return interval;
            }
            const unsigned startup = service.wide ? 53 :
                (service.longReverse() ? 50 : 34);
            interval = Cycles(startup + std::min<uint64_t>(
                service.elements, 128));
            return Cycles(service.copy ? startup - 13 :
                          (service.wide ? 19 : std::max(6u, startup - 33)));
        }
        if (service.elements)
            interval = Cycles(84 + std::min<uint64_t>(service.elements, 128));
        return Cycles(service.elements ? 68 : 96);
      case Route::Empty:
        interval = Cycles(48);
        return Cycles(48);
      case Route::Short:
        interval = Cycles(service.copy ? 10 : 9);
        return Cycles(7);
      case Route::Masked:
        // A younger selector cannot execute while the current selector
        // is still choosing the final masked group. The payload itself
        // can remain outstanding after steering is released.
        interval = Cycles((service.wide ? 13 : 9) + 6 * service.groups());
        return Cycles(service.wide ? 13 : 9);
      case Route::Lines:
        // A partial first line enters via the short template. A
        // partial final pair incurs a separate masked-tail startup.
        interval = Cycles(19 + 6 + (service.tail() ? 6 : 0));
        return Cycles((service.head ? 7 : 19) + (service.tail() ? 6 : 0));
    }
    panic("Unknown REP service route");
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
DynInst::repOrdinaryProgress() const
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
            return true;
    }
    return false;
}

bool
DynInst::isDelayedCommit() const
{
    return staticInst->isDelayedCommit() && !repOrdinaryProgress();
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
      _destinations(arrays.destinations), _srcIdx(arrays.srcIdx),
      _sources(arrays.sources), macroop(_macroop)
{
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
    const auto dst = roundUp(count, alignof(Destination));
    const auto src = roundUp(dst + arrays.numDests * sizeof(Destination),
                             alignof(PhysRegIdPtr));
    const auto status = roundUp(src + arrays.numSrcs * sizeof(PhysRegIdPtr),
                                alignof(SourceStatus));
    size_t total = status + arrays.numSrcs * sizeof(SourceStatus);
    const auto divide = roundUp(total, alignof(DivideResults));
    if (arrays.hasDivideResults)
        total = divide + sizeof(DivideResults);

    auto *buf = static_cast<uint8_t *>(::operator new(total));
    arrays.destinations = new (buf + dst) Destination[arrays.numDests];
    arrays.srcIdx = new (buf + src) PhysRegIdPtr[arrays.numSrcs];
    arrays.sources = new (buf + status) SourceStatus[arrays.numSrcs];
    if (arrays.hasDivideResults)
        new (buf + divide) DivideResults;

    return buf;
}

DynInst::DivideResults &
DynInst::divideResults() const
{
    assert(staticInst->intDivide().bytes);
    auto address = reinterpret_cast<uintptr_t>(_sources + numSrcRegs());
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
    for (int i = 0; i < _numDests; i++)
        _destinations[i].~Destination();

    for (int i = 0; i < _numSrcs; i++) {
        _srcIdx[i].~PhysRegIdPtr();
        _sources[i].~SourceStatus();
    }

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
    if (!segmentedSources)
        segmentedSources = std::make_unique<SourceParts[]>(_numSrcs);
    auto &target = segmentedSources[index];
    target.reserve(parts.size());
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
    assert(segmentedSources && index < _numSrcs);
    auto &parts = segmentedSources[index];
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
    assert(segmentedSources && index < _numSrcs);
    auto &parts = segmentedSources[index];
    for (auto &part : parts) {
        part.binding = forwarding.bind(part.reg);
        hasBindings |= part.binding != Binding::Register;
    }
    // A single fragment can participate in a fixed wakeup prediction.
    // Reuse its original binding without consulting the table twice.
    if (parts.size() == 1)
        _sources[index].binding = parts.front().binding;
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
DynInst::prepareResultValues(unsigned port, Tick nominal_at, Tick scheduled)
{
    separateDeadlines = false;
    resultNominalTick = nominal_at;
    for (auto &dest : std::span(_destinations, _numDests)) {
        dest.port = port;
        dest.deadline = scheduled;
    }
}

std::span<DynInst::Destination>
DynInst::prepareIndependentResults(unsigned port)
{
    separateDeadlines = true;
    std::span outputs(_destinations, _numDests);
    for (auto &dest : outputs) {
        // A projected GPR and its flags may already have been evaluated.
        dest.port = port;
        dest.deadline = MaxTick;
    }
    return outputs;
}

void
DynInst::setNamedResultPort(uint64_t outputs, unsigned port)
{
    for (; outputs; outputs &= outputs - 1)
        _destinations[findLsbSet(outputs)].port = port;
}

void
DynInst::evaluateComputation(unsigned operation, uint64_t outputs,
        Tick available, const std::vector<RegVal> &inputs)
{
    panic_if(isSquashed() || fault != NoFault,
             "Attempt to compute a cancelled instruction");
    for (uint64_t pending = outputs; pending; pending &= pending - 1)
        _destinations[findLsbSet(pending)].deadline = available;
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
    // A separately scheduled flag action still checks the input paths
    // at its actual port. It drops these references on that grant.
    if (renameValue.offsetQueued())
        return;
    // All inputs have been consumed. Later accesses use the PRF.
    clearSourceResults();
}

void
DynInst::writeResultValues()
{
    for (const auto &dest : std::span(_destinations, _numDests))
        if (dest.captured)
            cpu->setReg(dest.reg, dest.value, threadNumber);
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
    // Keep the first replacement for this register in the instruction.
    for (const auto &write : _destMiscRegs) {
        if (write.first == misc_reg)
            return;
    }
    _destMiscRegs.emplace_back(misc_reg, val);
}

RegVal
DynInst::readMiscRegOperand(const StaticInst *si, int idx)
{
    const RegId &reg = si->srcRegIdx(idx);
    assert(reg.is(MiscRegClass));
    if (x87Before.owns(reg))
        return x87Before.read(reg.index());
    const RegVal value = cpu->readMiscReg(reg.index(), threadNumber);
    if (verifyMxcsr) {
        assert(reg.index() == X86ISA::misc_reg::Mxcsr);
        sampledMxcsr = value;
    }
    return value;
}

void
DynInst::setMiscRegOperand(const StaticInst *si, int idx, RegVal val)
{
    const RegId &reg = si->destRegIdx(idx);
    assert(reg.is(MiscRegClass));
    setMiscReg(reg.index(), val);
    if (x87Before.owns(reg))
        return; // Deferred writes are published in program order at commit.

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

    for (const auto &[reg, value] : _destMiscRegs) {
        functional_mmu::OwnerScope mmu_owner(
            tcBase(), seqNum, fastsim::fst::mmuctl::Application::Deferred,
            mmuControlGeneration);
        cpu->setMiscReg(reg, value, threadNumber);
    }
    for (const auto &[reg, bits] : _orMiscRegs) {
        functional_mmu::OwnerScope mmu_owner(
            tcBase(), seqNum, fastsim::fst::mmuctl::Application::Deferred,
            mmuControlGeneration);
        const auto current = cpu->readMiscRegNoEffect(reg, threadNumber);
        cpu->setMiscReg(reg, current | bits, threadNumber);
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
            if (oldSegmentedDests && oldSegmentedDests[idx]) {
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

    RegVal value = 0;
    const auto &segments = sourceSegments(idx);
    if (segments.empty()) {
        const auto reg = renamedSrcIdx(idx);
        if (reg->is(InvalidRegClass))
            return 0;
        value = readSource(reg, binding(idx));
    } else {
        for (const auto &part : segments)
            value |= readSource(part.reg, part.binding) & part.mask;
    }
    if (stackSourceDelta && X86ISA::isStackPointer(srcRegIdx(idx)))
        value += uint64_t(stackSourceDelta);
    return value;
}

RegVal
DynInst::readSource(PhysRegIdPtr reg, Binding source) const
{
    if (hasBindings && source == Binding::Bypass)
        return cpu->resultForwarding->readValue(reg, seqNum);
    return cpu->getReg(reg, threadNumber);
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
    if (stackSourceDelta && X86ISA::isStackPointer(srcRegIdx(idx)))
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
    if (captureResultValues) {
        auto &dest = _destinations[idx];
        dest.value = val;
        dest.captured = true;
    } else {
        cpu->setReg(reg, val, threadNumber);
    }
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
DynInst::setIssued()
{
    if (waitingForIssue())
        iq->endWaiting(threadNumber);
    status.set(Issued);
}

void
DynInst::clearIssued()
{
    if (!isIssued())
        return;
    status.reset(Issued);
    if (waitingForIssue())
        iq->beginWaiting(threadNumber);
}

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
