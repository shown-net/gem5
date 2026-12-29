// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/frontend_record.hh"
#include "arch/x86/pcstate.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"

namespace gem5::o3
{
RepStringKind
repStringKind(const StaticInst *macro)
{
    if (!macro) return RepStringKind::None;
    if (macro->macroopKind() == MacroopKind::RepCopy)
        return RepStringKind::Copy;
    if (macro->macroopKind() == MacroopKind::RepStore)
        return RepStringKind::Store;
    return RepStringKind::None;
}

NearStackControl
nearStackControl(const StaticInst *macro)
{
    return macro ? macro->nearStackControl() : NearStackControl::None;
}

OrderingForm
orderingForm(const CPU &cpu, const StaticInst &root)
{
    const auto form = root.decodeCost.ordering;
    if (form == OrderingForm::Pause && !cpu.pauseServiceCycles)
        return OrderingForm::None;
    if (!cpu.frontend && (lockedSequence(form) ||
        form == OrderingForm::Flush || form == OrderingForm::TimestampRead))
        return OrderingForm::None;
    return form;
}

unsigned
deliveryCost(const StaticInst &instruction, FrontendSource source,
             OrderingForm ordering)
{
    const auto &declared = instruction.memberDemand;
    if (!declared) return 1;
    if (ordering != OrderingForm::None) {
        const auto &work = declared->ordered;
        return source == FrontendSource::Dsb ? work.cached : work.uncached;
    }
    return declared->deliveryUnits;
}

// Finalize group ownership only as the member leaves IDQ. A fused branch
// can extend the tail, and a redirect can truncate it before then.
StageDemand
FrontendRecord::stageDemand() const
{
    StageDemand demand;
    if (instruction->memberDemand) {
        const auto &declared = *instruction->memberDemand;
        if (ordering != OrderingForm::None && declared.ordered.slots) {
            demand = orderingDemand(declared.ordered);
        } else {
            demand.allocationUnits = declared.allocationUnits;
            demand.robUnits = declared.robUnits;
            demand.retirementUnits = declared.retirementUnits;
            demand.retirementUops = declared.retirementUops;
        }
        demand.schedulerUnits = declared.schedulerUnits;
        demand.schedulerActions = declared.schedulerActions;
    }
    if (!allocationGroup) return demand;
    const auto &g = *allocationGroup;
    const bool first = sequence == g.leader;
    demand.allocationUnits = first;
    demand.allocationGroup = g.leader;
    demand.allocationLast = g.end;
    if (!g.independentBackendEntries) {
        demand.robUnits = first;
        demand.robGroup = g.leader;
        demand.robLast = g.end;
        demand.schedulerGroup = g.leader;
    }
    demand.retirementGroup = g.leader;
    demand.retirementLast = g.end;
    demand.retirementUops = first;
    demand.schedulerActions = sequence != g.branch;
    return demand;
}

FrontendRecord::FrontendRecord(CPU *cpu, ThreadID tid,
        const StaticInstPtr &inst, const StaticInstPtr &macro,
        const PCStateBase &at, FrontendSource supply, OrderingForm form, bool trace)
    : instruction(inst), macroop(macro), pc(at.clone()),
      sequence(cpu->getAndIncrementInstSeq()),
      thread(tid), source(supply), fetchedAt(curTick()), ordering(form)
{
    if (cpu->coreFunctionalObservation) {
        coreFunctionalContext = std::make_unique<CoreFunctionalContext>();
        auto &context = *coreFunctionalContext;
        context.observeDecoder(at.as<X86ISA::PCState>());
        context.addressSpace = cpu->tcBase(tid)->readMiscRegNoEffect(
            X86ISA::misc_reg::Cr3) & ~uint64_t(0xfff);
        context.fromUser = cpu->inUserMode(tid);
        context.frontendKnown = true;
        context.origin = fastsim::fst::CoreFrontendOrigin::ObserverRecord;
    }
#if TRACING_ON
    if (trace)
        traceData.reset(cpu->getTracer()->getInstRecord(
            fetchedAt, cpu->tcBase(tid), inst, at, macro));
#endif
}

DynInstPtr
FrontendRecord::materialize(CPU *cpu) &&
{
    const auto demand = stageDemand();
    DynInst::Arrays arrays;
    arrays.numSrcs = instruction->numSrcRegs();
    arrays.numDests = instruction->numDestRegs();
    arrays.hasDivideResults = instruction->intDivide().bytes != 0;
    DynInstPtr inst = new (arrays) DynInst(
        arrays, instruction, macroop, std::move(pc), std::move(predictedPC),
        sequence, cpu);
    const auto &at = inst->pcState().as<X86ISA::PCState>();
    inst->functionalBoundary = at.functionalBoundary();
    inst->functionalMacroOrigin = at.functionalMacroOrigin();
    inst->macroInstance = macroInstance;
    inst->setTid(thread);
    inst->setThreadState(cpu->thread[thread]);
    inst->setPredTaken(prediction.taken);
    inst->untrackedFrontendBranch = prediction.untrackedBranch;
    inst->predictionTransaction = prediction.transaction;
    inst->predictionVersion = prediction.version;
    if (auto history = prediction.transaction.lock();
        history && history->valid && (history->pendingTarget || history->noTargetTaken))
        history->lateInstruction = inst;
    inst->frontendDsbMiss = dsbMiss;
    inst->frontendMicrocode = source == FrontendSource::Microcode;
    inst->frontendDsbMissExposed = dsbMissExposed;
    inst->frontendEmptyDeliveryGap = emptyDeliveryGap;
    inst->frontendFetchMisses = fetchMisses;
    inst->frontendAfterBubbles = afterBubbles;
    if (coreFunctionalContext) {
        inst->coreFunctionalFacts = std::make_unique<CoreFunctionalSnapshot>(
            inst->numSrcRegs(), inst->numDestRegs());
        inst->coreFunctionalFacts->context = *coreFunctionalContext;
    }
    inst->fetchedCodeBlocks = codeBlocks;
    inst->fetchedCodeBlockCount = codeBlockCount;
    inst->staleCode = staleCode;
    inst->allocationGroup = allocationGroup;
    inst->stageDemand = demand;
    inst->fetchTick = fetchedAt;
    inst->fault = fault;
    if (notAnInstruction)
        inst->setNotAnInst();
    if (inst->numSrcRegs() == 0)
        inst->setCanIssue();
    inst->traceData = traceData.release();
    cpu->addInst(inst);
    return inst;
}
}
