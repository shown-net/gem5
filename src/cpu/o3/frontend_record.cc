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
    using Form = OrderingForm;
    using Trait = StaticInst::TimingTrait;
    switch (root.timingTrait) {
      case Trait::ArchitecturalPause:
        return cpu.pauseServiceCycles ? Form::Pause : Form::None;
      case Trait::ArchitecturalLoadFence: return Form::LoadFence;
      case Trait::ArchitecturalFullFence: return Form::FullFence;
      case Trait::ArchitecturalStoreFence: return Form::StoreFence;
      case Trait::OrderedTimestamp: return Form::Timestamp;
      case Trait::TimestampRead:
        return cpu.frontend ? Form::TimestampRead : Form::None;
      case Trait::CacheLineFlush:
        return cpu.frontend ? Form::Flush : Form::None;
      case Trait::LockedCompareExchange:
        return cpu.frontend ? Form::LockedCompareExchange : Form::None;
      case Trait::LockedAdd:
        return cpu.frontend ? Form::LockedAdd : Form::None;
      case Trait::LockedArithmetic:
        return cpu.frontend ? Form::LockedArithmetic : Form::None;
      case Trait::Exchange:
        return cpu.frontend ? Form::Exchange : Form::None;
      default: return Form::None;
    }
}

StageDemand
initialDemand(const StaticInst &instruction, FrontendSource source,
              OrderingForm ordering, unsigned member)
{
    if (ordering != OrderingForm::None)
        return orderingDemand(ordering, source == FrontendSource::Dsb, member);
    StageDemand demand;
    if (instruction.memberDemand) {
        const auto &declared = *instruction.memberDemand;
        demand.frontendUnits = declared.frontendUnits;
        demand.idqUnits = declared.idqUnits;
        demand.allocationUnits = declared.allocationUnits;
        demand.robUnits = declared.robUnits;
        demand.schedulerUnits = declared.schedulerUnits;
        demand.schedulerActions = declared.schedulerActions;
        demand.retirementUnits = declared.retirementUnits;
        demand.retirementUops = declared.retirementUops;
    }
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
