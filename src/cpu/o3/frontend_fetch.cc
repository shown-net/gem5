// SPDX-License-Identifier: BSD-3-Clause
// Native request and x86 functional-decode adapter for the component frontend.
#include "cpu/o3/fetch.hh"
#include <algorithm>
#include <cstring>
#include <optional>
#include "arch/x86/decoder.hh"
#include "arch/x86/pcstate.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "debug/Fetch.hh"
#include "mem/functional_translation.hh"
#include "mem/inst_code.hh"
#include "params/BaseO3CPU.hh"

namespace gem5::o3
{
void
Fetch::accountIcacheStalls()
{
    const uint64_t now = uint64_t(cpu->curCycle());
    // Translation, response and marker callbacks can share a core edge.
    // Only the first one closes an elapsed interval.
    if (now <= lastIcacheAccounting) {
        lastIcacheAccounting = now;
        return;
    }
    const auto elapsed = now - lastIcacheAccounting;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        // Demand translation can block a physical tag comparison even
        // when the eventual L1I access hits. Keep this separate from
        // confirmed L1I misses and their data waits.
        uint64_t tag_start = now, data_start = now;
        InstructionTagInterval wait{lastIcacheAccounting, now};
        auto &stats = cpu->icacheStallStats;
        bool translating = false, demand_translation = false;
        const auto observe = [&](const RequestPtr &request, bool demand) {
            const auto facts = request->getExtension<TaoTraceRubyResponseExtension>();
            if (!facts || !facts->hasL1MissTick) return;
            const auto began = uint64_t(cpu->ticksToCycles(facts->firstL1MissTick));
            tag_start = std::min(tag_start, began);
            if (demand && !stalls[tid].decode)
                data_start = std::min(data_start, began);
        };
        if (cpu->unhaltedClockStats.running[tid]) {
            if (frontend) {
                const Addr address = pc[tid]->instAddr() + fetchOffset[tid];
                for (const auto &[request, state] : byteRequests) {
                    if (state.progress.detached() ||
                        state.epoch != frontend->translationEpoch() ||
                        cpu->contextToThread(request->contextId()) != tid)
                        continue;
                    // memReq can refer to a continuation beyond the
                    // resident first fragment of a cross-line instruction.
                    const bool demand = (request == memReq[tid] && !byteLookahead[tid]) ||
                        (request->getVaddr() == fetchBufferAlignPC(address) &&
                         !frontend->instructionBytes->contains(address));
                    if (state.progress.issued())
                        observe(request, demand);
                    else if (state.progress.translating()) {
                        if (state.needsBytes && !stalls[tid].decode)
                            wait.translating(state.started,
                                frontend->instructionBytes->tagLookupOverlap);
                        translating = true;
                        demand_translation |= demand && !stalls[tid].decode;
                    }
                }
            } else if (fetchStatus[tid] == IcacheWaitResponse && memReq[tid]) {
                observe(memReq[tid], true);
            } else if (fetchStatus[tid] == ItlbWait && !stalls[tid].decode) {
                demand_translation = true;
            }
        }
        const auto tags = now - std::max(lastIcacheAccounting, tag_start);
        fetchStats.modelMissToResponseCycles += tags;
        if (demand_translation)
            fetchStats.demandTranslationWaitCycles += elapsed;
        if (frontend) {
            const auto depth = frontend->instructionBytes->requestDepth;
            const auto limit = depth - (memReq[tid] ? 0 : 1);
            if (depth > 1 && byteRequests.size() >= limit) {
                stats.fullRefills += tags;
                if (byteBufferBlocked[tid])
                    wait.blocked(*byteBufferBlocked[tid], tag_start);
            }
            stats.tagTranslation += wait.translation;
            stats.isb += wait.buffer;
            stats.tagStalls += wait.stalled();
        } else {
            stats.tagStalls += tags;
        }
        if (translating)
            fetchStats.translationWithoutTagMiss += elapsed - tags;
        stats.dataStalls += now - std::max(lastIcacheAccounting, data_start);
        const bool active = data_start < now;
        if (active && !lastIcacheDataStall[tid])
            ++stats.dataPeriods;
        if (!active && lastIcacheDataStall[tid])
            ++fetchStats.modelIcacheDataStallEnds;
        lastIcacheDataStall[tid] = active;
    }
    lastIcacheAccounting = now;
}

bool
Fetch::emitFrontendRecord(InstructionDeliveryQueue::Sent delivery)
{
    // A physical unit can consume output width before the last unit
    // releases its functional members onto the zero-delay Rename link.
    wroteFeedback = true;
    if (!delivery.record)
        return true;
    auto inst = std::move(*delivery.record).materialize(cpu);
    fatal_if(toRename->size >= MaxWidth, "IDQ output exceeds compiled width");
    toRename->insts[toRename->size++] = inst;
    ppFetch->notify(inst);
    inst->decodeTick = curTick() - inst->fetchTick;

    if (inst->isDirectCtrl() && (inst->isUncondCtrl() || inst->readPredTaken())) {
        auto target = inst->branchTarget();
        if (*target != inst->readPredTarg()) {
            inst->setBranchPredMispredicted();
            const auto cause = inst->untrackedFrontendBranch ?
                RecoveryCause::UnknownBranch : RecoveryCause::FrontendBranch;
            cpu->recoveryStats.accept(inst->threadNumber, inst->seqNum, cause);
            auto &info = toBAC->decodeInfo[inst->threadNumber];
            info.branchMispredict = true;
            info.controlMispredict = false;
            info.mispredictInst = inst;
            info.squash = true;
            info.doneSeqNum = inst->seqNum;
            set(info.nextPC, *target);
            info.branchTaken = inst->readPredTaken() || inst->isUncondCtrl();
            info.squashInst = inst;
            inst->setPredTarg(*target);
            inst->setPredTaken(info.branchTaken);
            // The native backward signal redirects the path next cycle.
            return false;
        }
    }
    return true;
}

template<class PendingWrite>
bool
Fetch::decodeChunks(ThreadID tid, Addr &offset, uint64_t cycle,
                    const PendingWrite &pending)
{
    using Result = InstructionBytes::ChunkResult;
    auto *dec = static_cast<X86ISA::Decoder *>(decoder[tid]);
    auto &at = *pc[tid];
    std::array<uint8_t, 15> bytes;
    while (!dec->instReady()) {
        const auto span = frontend->instructionBytes->availableSpan(
            at.instAddr(), offset, dec->remainingBytes());
        Addr physical = 0;
        bool reusable = false;
        const auto result = frontend->instructionBytes->copyChunk(
            span.address, span.count, cycle, pending, bytes.data(),
            physical, reusable);
        switch (result) {
          case Result::Missing:
            fetchCacheLine(span.address, tid, at.instAddr());
            return dec->instReady();
          case Result::Invalidated:
            dec->reset();
            offset = 0;
            clearCodeDecode(tid);
            expansionTemplate.reset();
            return false;
          case Result::NotReady:
            return false;
          case Result::Served:
            break;
        }

        // Only served bytes may reach XED. Track every physical block
        // before decoding, including a partially supplied instruction.
        const Addr block = physical & ~(cacheBlkSize - 1);
        auto begin = decodedCodeBlocks[tid].begin();
        auto end = begin + decodedCodeBlockCount[tid];
        if (std::find(begin, end, block) == end) {
            panic_if(decodedCodeBlockCount[tid] == decodedCodeBlocks[tid].size(),
                     "Instruction decode spans too many code blocks");
            decodedCodeBlocks[tid][decodedCodeBlockCount[tid]++] = block;
        }
        codeDecodeInProgress[tid] = true;
        decodeCanReuse &= reusable;
        if (cpu->instructionTranslationObservation) {
            dec->observeInstructionChunk(
                frontend->instructionBytes->instructionTranslation(
                    span.address, span.count),
                cpu->tcBase(tid)->readMiscRegNoEffect(
                    X86ISA::misc_reg::Cr3) & ~uint64_t(0xfff));
        }
        dec->supplyBytes(at, bytes.data(), span.count, span.endsService);
        // An exhausted service advances the offset even on the last byte.
        if (dec->needMoreBytes())
            offset += span.count;
    }
    return true;
}

bool
Fetch::canUseTemplate(ThreadID tid, Addr address) const
{
    return frontend && !knownMite[tid] &&
        frontend->dsb->candidate(frontend->identity(address),
                                 uint64_t(cpu->curCycle()));
}

// Recheck a DSB hit after validating either of its possible code lines.
// A synchronous ITLB hit need not insert a separate fetch bubble.
const FrontendTemplate *
Fetch::lookupTemplate(ThreadID tid, uint64_t cycle)
{
    // Sequential decode following an overfull line stays on MITE, even
    // if the next line is resident. A taken redirect opens a new lookup.
    if (knownMite[tid])
        return nullptr;
    const auto &at = *pc[tid];
    auto result = frontend->lookup(at.instAddr(), cycle);
    for (unsigned line = 0;
         line < 2 && result.state == DsbLookupResult::State::NeedsValidation;
         ++line) {
        fetchCacheLine(result.missingBlock, tid, at.instAddr());
        if (fetchStatus[tid] != Running || memReq[tid]) {
            return nullptr;
        }
        result = frontend->lookup(at.instAddr(), cycle);
    }
    if (result.state == DsbLookupResult::State::Bypass)
        knownMite[tid] = true;
    if (result.state == DsbLookupResult::State::Miss &&
        !knownMite[tid] && !dsbMissExposed[tid]) {
        dsbMissExposed[tid] = std::make_shared<bool>(false);
        frontend->decodingDsbMiss(dsbMissExposed[tid]);
    }
    return result.value;
}

StaticInstPtr
Fetch::restoreTemplate(ThreadID tid, const FrontendTemplate &entry)
{
    auto &at = *pc[tid];
    decodedCodeBlockCount[tid] = entry.blockCount;
    decodedCodeBlocks[tid] = entry.physical;
    codeDecodeInProgress[tid] = false;
    auto &xpc = at.as<X86ISA::PCState>();
    xpc.size(entry.bytes);
    xpc.functionalBytes(entry.encoding, entry.bytes,
                        entry.identity.decoderContext);
    if (cpu->instructionTranslationObservation) {
        xpc.instructionTranslation(
            frontend->instructionTranslation(at.instAddr(), entry.bytes));
    }
    xpc.npc(xpc.pc() + entry.bytes);
    decoder[tid]->reset();
    return entry.root;
}

StaticInstPtr
Fetch::decodeBoundary(ThreadID tid)
{
    auto &at = *pc[tid];
    auto *dec = static_cast<X86ISA::Decoder *>(decoder[tid]);
    const auto root = dec->decode(at);
    ++fetchStats.decodedBoundaries;
    codeDecodeInProgress[tid] = false;
    if (decodeCanReuse) {
        std::array<Addr, 2> blocks{};
        unsigned count;
        const auto &decoded = at.as<X86ISA::PCState>();
        const unsigned bytes = decoded.size();
        if (!frontend->physicalBlocks(at.instAddr(), bytes, blocks, count)) {
            ++fetchStats.decodedWithoutLease;
        } else {
            panic_if(decoded.functionalByteCount() != bytes,
                     "DSB template length differs from decoder witness");
            expansionTemplate = FrontendTemplate{
                .identity = frontend->identity(at.instAddr()),
                .root = root,
                .physical = blocks,
                .bytes = bytes,
                .blockCount = static_cast<uint8_t>(count),
                .encoding = decoded.functionalBytes()};
            expansionFirstSequence = 0;
        }
    }
    decodeCanReuse = true;
    return root;
}

void
Fetch::holdBoundary(ThreadID tid, StaticInstPtr root, FrontendSource source,
                    uint64_t ready)
{
    decodedBoundary[tid] = std::move(root);
    boundarySource[tid] = source;
    boundaryReadyCycle[tid] = ready;
}

static unsigned
sourceSlots(const StaticInst &op, FrontendSource source, OrderingForm form,
            MicroPC upc, const StaticMemberGroup &delivery)
{
    if (delivery.count > 1)
        return upc == delivery.first;
    return initialDemand(op, source, form, upc).frontendUnits;
}

static StaticInst::DecodeCost
decoderCost(const StaticInst *parent, OrderingForm form)
{
    if (!parent) {
        return {};
    }
    auto cost = parent->decodeCost;
    // Ordering sequences can replace the decoder budget at this boundary.
    if (form != OrderingForm::None) {
        const unsigned prefix = parent->usesMicrocodeService()
                                    ? cost.prefixOps
                                    : parent->functionalMicroops();
        unsigned units = 0;
        for (unsigned i = 0; i < prefix; ++i) {
            units += orderingDemand(form, false, i).frontendUnits;
        }
        cost.miteUnits = std::max(1u, units);
        cost.firstDecoder = units > 1;
    }
    return cost;
}

void
Fetch::describeFrontendRecord(FrontendRecord &record,
                              const StaticMemberGroup &allocation,
                              const StaticMemberGroup &delivery)
{
    const ThreadID tid = record.thread;
    const auto &at = *pc[tid];
    auto &memory_group = memoryExpansionGroup;
    auto &delivery_group = deliveryExpansionGroup;
    if (record.macroop) {
        if (!macroInstances[tid]) {
            macroInstances[tid] = record.sequence;
        }
        record.macroInstance = macroInstances[tid];
    }
    if (expansionTemplate && !expansionFirstSequence) {
        expansionFirstSequence = record.sequence;
    }
    record.dsbMiss = knownMite[tid] || dsbMissExposed[tid] != nullptr;
    record.dsbMissExposed = dsbMissExposed[tid];
    const unsigned code_bytes = at.as<X86ISA::PCState>().size();
    bool have_code_blocks = decodedCodeBlockCount[tid] != 0;
    if (have_code_blocks) {
        panic_if(decodedCodeBlockCount[tid] > record.codeBlocks.size(),
                 "Instruction spans too many physical code blocks");
        record.codeBlockCount = decodedCodeBlockCount[tid];
        std::copy_n(decodedCodeBlocks[tid].begin(), record.codeBlockCount,
                    record.codeBlocks.begin());
    } else {
        have_code_blocks =
            frontend->physicalBlocks(at.instAddr(), code_bytes,
                                     record.codeBlocks, record.codeBlockCount);
    }
    if (!have_code_blocks && code_bytes &&
        frontend->instructionBytes->contains(at.instAddr()) &&
        frontend->instructionBytes->contains(at.instAddr() + code_bytes - 1)) {
        // A same-line D-cache replacement can invalidate the lease after
        // translation but before the I-fetch response. The returned byte
        // buffer still identifies the physical bytes actually decoded.
        const Addr first =
            frontend->instructionBytes->physical(at.instAddr()) &
            ~(cacheBlkSize - 1);
        const Addr last = frontend->instructionBytes->physical(
                              at.instAddr() + code_bytes - 1) &
                          ~(cacheBlkSize - 1);
        record.codeBlocks[0] = first;
        record.codeBlockCount = 1;
        if (last != first) {
            record.codeBlocks[record.codeBlockCount++] = last;
        }
        have_code_blocks = true;
    }
    if (have_code_blocks) {
        record.staleCode = expansionCodeStale[tid];
        if (cpu->collectFetchMisses && !record.staleCode)
            record.fetchMisses = frontend->takeFetchMisses(record);
    } else {
        DPRINTF(Fetch,
                "[tid:%i] No physical code identity for [sn:%llu] PC %s\n",
                tid, record.sequence, at);
    }
    if (allocation.count > 1) {
        if (!memory_group) {
            panic_if(at.microPC() != allocation.first,
                     "Allocation group began mid-expansion");
            memory_group = std::make_shared<AllocationGroup>(
                record.sequence,
                record.sequence +
                    cpu->instSeqStride() * (allocation.count - 1),
                0, 0, cpu->instSeqStride());
            memory_group->independentBackendEntries =
                allocation.independentBackendEntries;
        }
        record.allocationGroup = memory_group;
    }
    if (delivery.count > 1) {
        if (!delivery_group) {
            panic_if(at.microPC() != delivery.first,
                     "Delivery group began mid-expansion");
            delivery_group = std::make_shared<DeliveryGroup>(
                record.sequence,
                record.sequence + cpu->instSeqStride() * (delivery.count - 1),
                cpu->instSeqStride());
        }
        record.deliveryGroup = delivery_group;
    }
}

bool
Fetch::advanceFrontendPC(FrontendRecord &record, FetchTargetPtr &target,
                         unsigned &consumed_targets, uint64_t cycle,
                         bool &finished)
{
    const ThreadID tid = record.thread;
    const auto &op = record.instruction;
    const auto &at = *record.pc;
    auto &cursor = *pc[tid];
    // The record already owns the original PC. Advance the thread's
    // cursor in place on a sequential path. Retain full control targets.
    if (op->isControl() || op->isMicrocodeControl())
        record.predictedPC.reset(at.clone());
    auto &next = record.predictedPC ? *record.predictedPC : cursor;
    const bool in_rom = isRomMicroPC(at.microPC());
    const Cycles target_delay = op->isControl()
                                    ? bac->btbLookupLatency(tid, at.instAddr())
                                    : Cycles(0);
    const bool supplied_target =
        target && target->isExitBranch(at.instAddr()) && target->ready(cycle);
    const bool static_microcode_jump =
        op->isMicrocodeControl() && !op->isCondCtrl();
    if (op->isMicrocodeControl()) {
        if (static_microcode_jump) {
            // This internal jump has no operand-dependent decision.
            // Keep its functional record and commit order, but do not
            // wait for a backend round trip to learn the constant UPC.
            const auto branch_target = op->branchTarget(at);
            set(next, *branch_target);
        } else {
            op->advancePC(next);
        }
    } else {
        record.prediction =
            decoupledFrontEnd
                ? bac->predictFrontendInstruction(op, record.sequence, tid,
                                                  next, target)
                : bac->predictInstruction(op, record.sequence, tid, next);
    }
    const bool target_exit = target && target->isExitInst(at.instAddr()) &&
                             (!op->isMicroop() || op->isLastMicroop());
    if (target_exit && target->isExitBranch(at.instAddr()) &&
        !op->isControl()) {
        bac->discardNonBranchTarget(tid, at.instAddr());
    }
    bool stop = at.branching() || record.prediction.taken;
    // Internal predictions stay out of architectural branch history.
    // Wrong-path records use normal ROB/LSQ squash before retirement.
    if (record.prediction.taken && target_delay > Cycles(0) &&
        !supplied_target) {
        btbReadyCycle[tid] = cycle + uint64_t(target_delay) + 1;
    }
    if (op->isControl()) {
        ++cpu->fetchStats[tid]->numBranches;
        if (record.prediction.taken && record.prediction.targetValid)
            takenTargetBlock[tid] = fetchBufferAlignPC(next.instAddr());
    }
    if (stop) {
        ++fetchStats.predictedBranches;
    }
    delayedCommit[tid] = op->isDelayedCommit();
    finished = op->isLastMicroop() || at.instAddr() != next.instAddr();
    if (finished && target) {
        const unsigned bytes = record.pc->as<X86ISA::PCState>().size();
        target->consumed(record.pc->instAddr() + std::max(bytes, 1u) - 1);
    }
    if (finished && expansionTemplate) {
        expansionTemplate->endsEntry =
            record.prediction.taken || op->isUncondCtrl();
    }
    if (expansionTemplate && !in_rom &&
        (record.source == FrontendSource::Mite ||
         sequenced(record.ordering))) {
        expansionTemplate->observe(*op);
    }
    if (in_rom) {
        expansionTemplate.reset();
    }
    if (record.prediction.noTargetTaken) {
        noTargetBranch[tid] = record.sequence;
        if (target) {
            bac->waitForTarget(tid, target, at, next);
        }
        stop = true;
    }
    if (record.predictedPC)
        set(cursor, next);
    else
        record.sequentialAddress = cursor.instAddr();
    if (target && !record.prediction.noTargetTaken &&
        (target_exit || !target->inRange(cursor.instAddr()) ||
         !ftq->isReady(tid))) {
        ++consumed_targets;
        if (!ftq->popHead(tid)) {
            bacResteer(cursor, tid);
            stop = true;
        }
        target = nullptr;
    }
    if (record.prediction.requiresResteer &&
        !record.prediction.noTargetTaken) {
        bacResteer(cursor, tid);
        if (op->isRasReturn() && record.prediction.taken &&
            record.prediction.targetValid &&
            bac->returnNeedsRedirect(tid, record.prediction)) {
            toBAC->fetchInfo[tid].discoveredReturn = record.sequence;
        }
        target = nullptr;
        stop = true;
    }
    return stop;
}

static bool
singleOperation(const StaticInstPtr &inst)
{
    return !inst->isMicroop() ||
           (inst->isFirstMicroop() && inst->isLastMicroop());
}

static bool
fuseBranch(FrontendRecord &previous, FrontendRecord &record, InstSeqNum stride)
{
    // A memory source split at RAT can still be the final producer at
    // decode. Its load remains a separate allocation.
    const auto &op = record.instruction;
    const auto &producer = previous.instruction;
    if (!singleOperation(op) || !producer->canStartMacroFusion() ||
        !producer->canMacroFuseWith(*op) ||
        previous.pc->instAddr() + producer->size() != record.pc->instAddr() ||
        !FrontendCoordinator::fusionEligibleBranchAddress(
            record.pc->instAddr())) {
        return false;
    }
    auto group = previous.allocationGroup;
    auto delivery = previous.deliveryGroup;
    if (group && group->branch) {
        return false;
    }
    if (!singleOperation(producer) &&
        !(group && group->end == previous.sequence) &&
        !(!group && delivery && delivery->end == previous.sequence &&
          producer->isLastMicroop())) {
        return false;
    }

    if (!group) {
        group = std::make_shared<AllocationGroup>(
            previous.sequence, record.sequence, previous.sequence,
            record.sequence, stride);
    } else {
        group->branchProducer = previous.sequence;
        group->branch = group->end = record.sequence;
    }
    previous.allocationGroup = record.allocationGroup = std::move(group);
    if (!delivery) {
        delivery = std::make_shared<DeliveryGroup>(previous.sequence,
                                                   record.sequence, stride);
    } else {
        delivery->end = record.sequence;
    }
    previous.deliveryGroup = record.deliveryGroup = std::move(delivery);
    return true;
}

// One call to fetchFrontend owns these budgets. No decoded work is
// visible to another stage before submit() at the end of this call.
struct Fetch::DecodeBatch
{
    FrontendSource source;
    bool accepting;
    unsigned limit;
    unsigned instructionLimit;
    unsigned accepted;
    unsigned decoderUnits;
    unsigned complexUnits = 0;
    unsigned activeDecoders = 0;
    unsigned slots = 0;
    unsigned consumedTargets = 0;
    bool fusionOnly = false;
    std::vector<FrontendRecordPtr> records;
    std::vector<FrontendFillCandidate> fills;

    DecodeBatch(FrontendSource initial, bool open, const MiteService &service,
                std::vector<FrontendRecordPtr> &&pending)
        : source(initial),
          accepting(open),
          limit(open ? service.freeBatchSlots() : 0),
          instructionLimit(service.maxInstructions()),
          accepted(pending.empty() ? 0 : 1),
          decoderUnits(accepted),
          records(std::move(pending))
    {}
};

bool
Fetch::admitBoundary(DecodeBatch &batch, ThreadID tid,
                     const StaticInstPtr &root, uint64_t cycle)
{
    auto &at = *pc[tid];
    batch.fusionOnly = !batch.accepting && frontend->canAcceptFusionFollower(
                                               batch.source, root, at, tid,
                                               cpu->nextInstSeq());
    if (!batch.accepting && !batch.fusionOnly) {
        holdBoundary(tid, root, batch.source, cycle);
        if (batch.source == FrontendSource::Mite) {
            ++fetchStats.boundariesWaitingForMite;
        }
        cpu->activityThisCycle();
        return false;
    }
    auto &xpc = at.as<X86ISA::PCState>();
    if (auto *observer = cpu->archObservers[tid];
        observer && !xpc.functionalMacroOrigin().valid()) {
        xpc.functionalMacroOrigin(observer->newMacroOrigin());
    }
    const auto form = orderingForm(*cpu, *root);
    const bool sequencer =
        root->usesMicrocodeService() || form == OrderingForm::Flush ||
        (sequenced(form) && batch.source != FrontendSource::Dsb);
    if (sequencer && !root->decodeCost.prefixOps &&
        batch.source != FrontendSource::Microcode) {
        if (!batch.records.empty() ||
            !frontend->canAccept(FrontendSource::Microcode)) {
            holdBoundary(tid, root, FrontendSource::Microcode, cycle);
            return false;
        }
        batch.source = FrontendSource::Microcode;
        batch.limit = std::min(frontend->ms->freeBatchSlots(),
                               frontend->ms->extractionWidth());
        batch.instructionLimit = frontend->ms->maxInstructions();
    }

    const StaticInst *parent = root->isMacroop() ? root.get() : nullptr;
    const auto allocation =
        instructionMemberGroup(parent, at.microPC(), false);
    auto delivery = instructionMemberGroup(parent, at.microPC(), true);
    const MicroPC upc =
        ((allocation.count > 1 && at.microPC() != allocation.first) ||
         (delivery.count > 1 && at.microPC() != delivery.first))
            ? 0
            : at.microPC();
    if (upc != at.microPC())
        delivery = instructionMemberGroup(parent, upc, true);
    const auto first = parent ? parent->fetchMicroop(upc) : root;
    const unsigned first_slots = batch.fusionOnly ? 0 :
        sourceSlots(*first, batch.source, form, upc, delivery);
    const auto root_cost =
        batch.source == FrontendSource::Mite && !batch.fusionOnly
            ? decoderCost(parent, form)
            : StaticInst::DecodeCost{};
    const bool too_many_slots = batch.slots + first_slots > batch.limit &&
                                (!batch.limit || batch.slots);
    const bool decoder_full =
        batch.source == FrontendSource::Mite && batch.accepted &&
        (root_cost.firstDecoder ||
         batch.decoderUnits + root_cost.miteUnits > batch.instructionLimit);
    if (too_many_slots || decoder_full) {
        holdBoundary(tid, root, batch.source, cycle);
        if (batch.source == FrontendSource::Mite) {
            ++fetchStats.boundariesWaitingForMite;
        }
        return false;
    }
    if (batch.source == FrontendSource::Mite && !batch.fusionOnly) {
        // On SPR the two decoder counters respond to groups opened by
        // a multi-uop decode. A six-wide simple group can still deliver
        // all six MITE units while neither counter advances.
        if (!batch.decoderUnits && root_cost.firstDecoder)
            batch.complexUnits = root_cost.miteUnits;
        if (batch.complexUnits)
            ++batch.activeDecoders;
    }
    batch.decoderUnits += root_cost.miteUnits;
    ++batch.accepted;
    ++cpu->fetchStats[tid]->numInsts;
    expansionSource = batch.source;
    return true;
}

void
Fetch::fetchFrontend()
{
    if (frontend->instructionBytes->requestDepth > 1 &&
        !activeThreads->empty()) {
        const ThreadID waiting_tid = activeThreads->front();
        const auto status = fetchStatus[waiting_tid];
        if (!noTargetBranch[waiting_tid] &&
            (status == ItlbWait || status == IcacheWaitResponse ||
             status == IcacheWaitRetry)) {
            auto head = ftq->readHead(waiting_tid);
            if (head && !canUseTemplate(waiting_tid, pc[waiting_tid]->instAddr())) {
                fetchPredictedBytes(waiting_tid, head);
            }
        }
    }
    const ThreadID tid = getFetchingThread();
    if (tid == InvalidThreadID) {
        threadFetched = numFetchingThreads;
        profileStall(0);
        return;
    }
    const uint64_t cycle = uint64_t(cpu->curCycle());
    auto *dec = dynamic_cast<X86ISA::Decoder *>(decoder[tid]);
    assert(dec);
    if (noTargetBranch[tid] || cycle < btbReadyCycle[tid]) {
        return;
    }
    if (microcodeControl[tid]) {
        ++fetchStats.microcodeControlWaitCycles;
        if (repStringKind(macroop[tid].get()) != RepStringKind::None) {
            ++fetchStats.repControlWaitCycles;
        }
        return;
    }
    if (checkStall(tid)) {
        return;
    }
    if (fetchStatus[tid] == IcacheAccessComplete) {
        fetchStatus[tid] = Running;
    }
    const bool fetching_successor =
        byteLookahead[tid] && (fetchStatus[tid] == ItlbWait ||
                               fetchStatus[tid] == IcacheWaitResponse ||
                               fetchStatus[tid] == IcacheWaitRetry);
    if (fetchStatus[tid] != Running && !fetching_successor) {
        return;
    }
    if (decoupledFrontEnd && !ftq->isHeadReady(tid)) {
        if (!fetching_successor) {
            ftqReady(tid);
        }
        ++fetchStats.status[FtqWait];
        return;
    }

    FetchTargetPtr curFT;
    if (frontend->context(
            cpu->tcBase(tid)->readMiscRegNoEffect(X86ISA::misc_reg::Cr3),
            dec->frontendContext())) {
        discardByteRequests(tid);
        if (!macroop[tid] &&
            (decodedBoundary[tid] || codeDecodeInProgress[tid])) {
            discardDecodedBoundary(tid);
        }
        if (fetchStatus[tid] == ItlbWait ||
            fetchStatus[tid] == IcacheWaitResponse ||
            fetchStatus[tid] == IcacheWaitRetry) {
            fetchStatus[tid] = Running;
        }
        bac->invalidateAllCodeSnapshots();
    }
    if (decoupledFrontEnd) {
        curFT = ftq->readHead(tid);
    }
    if (curFT && !curFT->inRange(pc[tid]->instAddr())) {
        bacResteer(*pc[tid], tid);
        return;
    }
    if (checkInterrupt(pc[tid]->instAddr()) && !delayedCommit[tid]) {
        return;
    }
    if (decodedBoundary[tid] && cycle < boundaryReadyCycle[tid]) {
        ++cpu->decodeStats.LCP;
        return;
    }

    PCStateBase &at = *pc[tid];
    Addr offset = fetchOffset[tid];
    StaticInstPtr current_macro = macroop[tid];
    bool in_rom = isRomMicroPC(at.microPC());
    // No LSQ event can interleave these synchronous byte and DSB lookups.
    // Forget the last clean line when this fetch call returns. A hit may
    // invalidate both the bytes and the template being inspected.
    std::optional<Addr> cleanLine;
    auto pending = [&](Addr address) {
        const Addr block = address & ~(cacheBlkSize - 1);
        if (cleanLine == block) {
            return false;
        }
        if (pendingCodeWrite(tid, block)) {
            return true;
        }
        cleanLine = block;
        return false;
    };
    auto pendingTemplateWrite = [&](const FrontendTemplate *value) {
        if (!value) {
            return false;
        }
        for (Addr block : value->blocks()) {
            // Invalidation can destroy value, so return immediately on a hit.
            if (pending(block)) {
                return true;
            }
        }
        return false;
    };

    // Continue the owner of an existing expansion before probing the DSB.
    const FrontendTemplate *cached = nullptr;
    FrontendSource source = FrontendSource::Mite;
    if (in_rom ||
        (current_macro && current_macro->inMicrocodeBody(at.microPC()))) {
        source = FrontendSource::Microcode;
    } else if (current_macro) {
        source = expansionSource;
    } else if (decodedBoundary[tid]) {
        source = boundarySource[tid];
    } else {
        cached = lookupTemplate(tid, cycle);
        if ((fetchStatus[tid] != Running && !fetching_successor) ||
            pendingTemplateWrite(cached)) {
            return;
        }
        if (cached) {
            source = FrontendSource::Dsb;
        }
    }
    if (frontend->instructionBytes->requestDepth > 1 &&
        source == FrontendSource::Mite && curFT) {
        fetchPredictedBytes(tid, curFT);
    }
    // A split instruction already owns the demand for its trailing bytes.
    // Reissuing a predicted successor in the sole slot can starve that
    // demand indefinitely, e.g. when the successor needs only a DSB lease.
    if (frontend->instructionBytes->requestDepth == 1 &&
        !codeDecodeInProgress[tid] &&
        source == FrontendSource::Mite && curFT && !memReq[tid] &&
        frontend->instructionBytes->contains(at.instAddr())) {
        const Addr successor = curFT->readPredTarg().instAddr();
        if (fetchBufferAlignPC(successor) !=
                fetchBufferAlignPC(at.instAddr()) &&
            !frontend->instructionBytes->contains(successor)) {
            fetchCacheLine(successor, tid, successor, true);
        }
    }
    const bool source_accepts = frontend->canAccept(source);
    if (!source_accepts) {
        // Decode a fresh MITE boundary even when admission is blocked.
        // A known boundary can still fuse with the retained producer.
        const bool new_root =
            !current_macro && !in_rom && pendingMemoryExpansion.empty();
        const bool decode_only = new_root && source == FrontendSource::Mite &&
                                 !decodedBoundary[tid];
        if (!decode_only) {
            const auto root = decodedBoundary[tid] ? decodedBoundary[tid]
                              : cached             ? cached->root
                                                   : StaticInstPtr{};
            if (!new_root || !root ||
                !frontend->canAcceptFusionFollower(
                    source, root, at, tid, cpu->nextInstSeq())) {
                heldTemplateHit = cached != nullptr;
                // A retained expansion already owns its instruction bytes.
                if (source == FrontendSource::Mite && !current_macro &&
                    !memReq[tid] &&
                    !frontend->instructionBytes->contains(at.instAddr())) {
                    fetchCacheLine(at.instAddr(), tid, at.instAddr());
                }
                return;
            }
        }
    }

    DecodeBatch batch(source, source_accepts, *frontend->sourceService(source),
                      std::move(pendingMemoryExpansion));
    for (const auto &record : batch.records) {
        const MicroPC upc = record->pc->microPC();
        const auto delivery = instructionMemberGroup(record->macroop.get(),
                                                       upc, true);
        batch.slots += sourceSlots(*record->instruction, source,
                                   record->ordering, upc, delivery);
    }

    bool stop = false;
    while (batch.records.size() < 4 * MaxWidth && !stop) {
        StaticInstPtr op;
        const bool was_in_rom = in_rom;
        if (decoupledFrontEnd && !curFT) {
            if (batch.consumedTargets >= maxFTPerCycle ||
                !ftq->isHeadReady(tid)) {
                break;
            }
            curFT = ftq->readHead(tid);
            if (curFT && !curFT->inRange(at.instAddr())) {
                bacResteer(at, tid);
                break;
            }
        }
        if (curFT && curFT->isExitBranch(at.instAddr()) &&
            !curFT->exitReady(cycle)) {
            break;
        }

        if (!current_macro && !in_rom) {
            if (batch.accepted >= batch.instructionLimit) {
                break;
            }
            // Stop at a source change. Do not decode over a DSB successor.
            if (batch.source == FrontendSource::Mite && batch.accepted &&
                !decodedBoundary[tid] && !codeDecodeInProgress[tid]) {
                cached = lookupTemplate(tid, cycle);
                if (cached ||
                    (fetchStatus[tid] != Running && !fetching_successor)) {
                    break;
                }
            }
            StaticInstPtr root;
            if (decodedBoundary[tid]) {
                root = std::move(decodedBoundary[tid]);
            } else if (batch.source == FrontendSource::Dsb) {
                if (!cached) {
                    cached = lookupTemplate(tid, cycle);
                }
                if (!cached || pendingTemplateWrite(cached)) {
                    break;
                }
                root = restoreTemplate(tid, *cached);
                offset = 0;
                cached = nullptr;
            } else {
                if (!decodeChunks(tid, offset, cycle, pending)) {
                    break;
                }
                root = decodeBoundary(tid);
                const auto delay = uint64_t(frontend->mite->lcpCycles);
                if (root->hasLengthChangingPrefix() && delay) {
                    // A held boundary pays for its length prefix only once.
                    holdBoundary(tid, std::move(root), batch.source,
                                 cycle + delay);
                    ++cpu->decodeStats.LCP;
                    break;
                }
            }

            if (!admitBoundary(batch, tid, root, cycle)) {
                break;
            }
            if (root->isMacroop()) {
                current_macro = std::move(root);
            } else {
                op = std::move(root);
                offset = 0;
            }
        }
        // Finish a prefix on its original source. A microcode tail starts
        // its own batch, even if some extraction slots remain.
        if (current_macro && current_macro->inMicrocodeBody(at.microPC()) &&
            batch.source != FrontendSource::Microcode) {
            break;
        }

        auto allocation =
            instructionMemberGroup(current_macro.get(), at.microPC(), false);
        auto delivery =
            instructionMemberGroup(current_macro.get(), at.microPC(), true);
        if ((!memoryExpansionGroup && allocation.count > 1 &&
             at.microPC() != allocation.first) ||
            (!deliveryExpansionGroup && delivery.count > 1 &&
             at.microPC() != delivery.first)) {
            // A precise replay may arrive at a lowered internal operation.
            // Shared units are assembled again from the architectural start.
            const auto decoded = at.as<X86ISA::PCState>();
            at.set(at.instAddr());
            auto &replay = at.as<X86ISA::PCState>();
            replay.size(decoded.size());
            replay.npc(at.instAddr() + decoded.size());
            replay.functionalBytes(decoded.functionalBytes(),
                                   decoded.functionalByteCount(),
                                   decoded.functionalDecoderContext());
            replay.instructionTranslation(decoded.instructionTranslation());
            replay.functionalMacroOrigin(decoded.functionalMacroOrigin());
            replay.functionalBoundary(decoded.functionalBoundary());
            allocation = instructionMemberGroup(current_macro.get(), 0, false);
            delivery = instructionMemberGroup(current_macro.get(), 0, true);
        }
        if (in_rom) {
            op = dec->fetchRomMicroop(at.microPC(), current_macro);
        } else if (current_macro) {
            op = current_macro->fetchMicroop(at.microPC());
        }
        if (!op) {
            break;
        }
        const auto form = orderingForm(*cpu, *(current_macro ? current_macro : op));
        unsigned record_slots = batch.fusionOnly ? 0 :
            sourceSlots(*op, batch.source, form, at.microPC(), delivery);
        if (batch.slots + record_slots > batch.limit &&
            !(batch.limit &&
              (deliveryExpansionGroup || batch.records.empty()))) {
            break;
        }

        auto record = std::make_unique<FrontendRecord>(
            cpu, tid, op, current_macro, at,
            in_rom ? FrontendSource::Microcode : batch.source, form, true);
        describeFrontendRecord(*record, allocation, delivery);
        bool finished = false;
        stop = advanceFrontendPC(*record, curFT, batch.consumedTargets, cycle,
                                 finished);
        if (batch.source != FrontendSource::Microcode &&
            !batch.records.empty() &&
            fuseBranch(*batch.records.back(), *record, cpu->instSeqStride())) {
            record_slots = 0;
            if (batch.complexUnits)
                --batch.activeDecoders;
        }
        batch.slots += record_slots;
        batch.records.push_back(std::move(record));
        if (batch.fusionOnly) {
            stop = true;
        }
        if (memoryExpansionGroup &&
            batch.records.back()->sequence == memoryExpansionGroup->end) {
            memoryExpansionGroup.reset();
        }
        if (deliveryExpansionGroup &&
            batch.records.back()->sequence == deliveryExpansionGroup->end) {
            deliveryExpansionGroup.reset();
        }
        // One expansion may describe more items than the source buffer can
        // hold. Keep its remaining items as unadmitted metadata, and do not
        // admit a younger expansion until that stream has entered the source.
        if (batch.slots > batch.limit && !deliveryExpansionGroup) {
            stop = true;
        }
        frontendBatchPending = true;
        if (!finished && expansionTemplate && current_macro &&
            current_macro->usesMicrocodeService() &&
            current_macro->decodeCost.prefixOps &&
            at.microPC() == current_macro->decodeCost.prefixOps) {
            batch.fills.push_back(
                {std::move(*expansionTemplate), expansionFirstSequence,
                 batch.records.back()->sequence, batch.records.back().get()});
            expansionTemplate.reset();
            expansionFirstSequence = 0;
        }
        if (finished) {
            current_macro = nullptr;
            macroInstances[tid] = 0;
            memoryExpansionGroup.reset();
            deliveryExpansionGroup.reset();
            offset = 0;
            clearCodeDecode(tid);
            frontend->decodedDsbMiss(dsbMissExposed[tid]);
            dsbMissExposed[tid].reset();
            if (batch.records.back()->prediction.taken || op->isUncondCtrl())
                knownMite[tid] = false;
            if (expansionTemplate) {
                batch.fills.push_back({std::move(*expansionTemplate),
                                       expansionFirstSequence,
                                       batch.records.back()->sequence,
                                       batch.records.back().get()});
                expansionTemplate.reset();
                expansionFirstSequence = 0;
            }
            if (batch.source == FrontendSource::Microcode) {
                stop = true;
            }
        }
        in_rom = isRomMicroPC(at.microPC());
        if (in_rom != was_in_rom) {
            stop = true;
        }
        if (op->isQuiesce()) {
            fetchStatus[tid] = QuiescePending;
            stop = true;
        }
    }
    if (deliveryExpansionGroup) {
        // A single delivery item needs all of its functional references.
        // An incomplete allocation group does not hold an earlier item here;
        // Rename assembles that group after receiving its separate items.
        size_t first = batch.records.size();
        while (first && batch.records[first - 1]->deliveryGroup ==
                            deliveryExpansionGroup) {
            --first;
        }
        for (size_t i = first; i < batch.records.size(); ++i) {
            pendingMemoryExpansion.push_back(std::move(batch.records[i]));
        }
        batch.records.resize(first);
        if (batch.accepted) {
            --batch.accepted;
        }
        cpu->activityThisCycle();
    }
    macroop[tid] = current_macro;
    fetchOffset[tid] = offset;
    if (batch.complexUnits) {
        cpu->decodeStats.DECODERS += batch.activeDecoders;
        cpu->decodeStats.DEC0_UOPS += batch.complexUnits;
    }
    numInst += batch.records.size();
    if (!batch.records.empty()) {
        frontend->submit(batch.source, std::move(batch.records),
                         batch.accepted, std::move(batch.fills), cycle,
                         batch.fusionOnly);
        wroteFeedback = true;
    }
    frontendBatchPending = false;
    fetchStats.status[Running]++;
}

bool
Fetch::byteRequestPending(Addr address, ThreadID tid) const
{
    const Addr block = fetchBufferAlignPC(address);
    for (const auto &[request, state] : byteRequests)
        if (!state.progress.detached() &&
            cpu->contextToThread(request->contextId()) == tid &&
            request->getVaddr() == block)
            return true;
    return false;
}

void
Fetch::discardByteRequests(ThreadID tid)
{
    byteBufferBlocked[tid].reset();
    memReq[tid] = nullptr;
    if (retryPkt && retryTid == tid) {
        TaoTraceFrontendRegistry::noteTerminal(retryPkt->req,
            TaoTraceFrontendRegistry::Terminal::RetryDiscard,
            uint64_t(curTick()));
        delete retryPkt;
        retryPkt = nullptr;
        retryTid = InvalidThreadID;
    }
    for (auto it = byteRequests.begin(); it != byteRequests.end();) {
        if (cpu->contextToThread(it->first->contextId()) != tid) {
            ++it;
        } else if (it->second.progress.detached()) {
            ++it;
        } else if (it->second.progress.issued()) {
            // An accepted packet must remain owned until its response arrives.
            it->second.progress.detach();
            ++it;
        } else {
            it->second.progress.detach();
            it = byteRequests.erase(it);
        }
    }
    byteSelectionNeeded = std::any_of(byteRequests.begin(), byteRequests.end(),
        [](const auto &entry) { return entry.second.progress.maySend(); });
}

bool
Fetch::startByteLookahead(Addr address, ThreadID tid)
{
    const uint64_t cycle = uint64_t(cpu->curCycle());
    const Addr block = fetchBufferAlignPC(address);
    const unsigned limit = frontend->instructionBytes->requestDepth -
        (memReq[tid] ? 0 : 1);
    if (checkInterrupt(address) || checkStall(tid) ||
        lastByteIssue == cycle ||
        frontend->instructionBytes->contains(address) ||
        byteRequestPending(address, tid) ||
        canUseTemplate(tid, address))
        return false;
    // Only a real predicted line, absent from every live supplier, can be
    // denied a slot. Do not count a full but unneeded lookahead window.
    if (byteRequests.size() >= limit) {
        if (!byteBufferBlocked[tid])
            byteBufferBlocked[tid] = cycle;
        return false;
    }
    byteBufferBlocked[tid].reset();
    auto request = std::make_shared<Request>(
        block, fetchBufferSize, Request::INST_FETCH, cpu->instRequestorId(),
        address, cpu->thread[tid]->contextId());
    request->taskId(cpu->taskId());
    lastByteIssue = cycle;
    TaoTraceFrontendRegistry::noteRequestStart(
        request, cpu->inUserMode(tid), false, false, uint64_t(curTick()));
    startInstructionTranslation(request, tid, true);
    return true;
}

void
Fetch::fetchPredictedBytes(ThreadID tid, FetchTargetPtr target)
{
    // A page miss ties up the predicted-path translation port. Leave the
    // demand path available and overlap completed translations with L1I
    // service. A detached walk cannot hold up its replacement path.
    for (const auto &[request, state] : byteRequests) {
        if (state.progress.translating() && !state.progress.detached() &&
            state.epoch == frontend->translationEpoch() &&
            cpu->contextToThread(request->contextId()) == tid)
            return;
    }

    // Issue at most one request per cycle from the already predicted FTQ path.
    // Never walk past a locked target or manufacture an unpredicted address.
    const Addr block = fetchBufferAlignPC(pc[tid]->instAddr());
    if (takenTargetBlock[tid] != block)
        takenTargetBlock[tid].reset();
    const Addr next_line = block + fetchBufferSize;
    if (next_line <= target->endAddress() &&
        startByteLookahead(next_line, tid))
        return;
    if (ftq->isLocked(tid)) return;
    if (startByteLookahead(target->readPredTarg().instAddr(), tid))
        return;
    // A linear run can advance from the byte stream alone. A predicted
    // taken edge supplies an independent target and opens the wider path.
    const auto linear = frontend->instructionBytes->sequentialDepth;
    // The incoming edge can be discovered by decode after the FTQ has
    // run past it. Retain its credit only while consuming its target.
    bool taken = takenTargetBlock[tid].has_value() || target->predTaken();
    for (unsigned i = 1; i <= frontend->instructionBytes->requestDepth; ++i) {
        if (linear && !taken && i >= linear)
            break;
        auto next = ftq->readAhead(tid, i);
        if (!next) break;
        if (startByteLookahead(next->startAddress(), tid))
            return;
        taken |= next->predTaken();
    }
}

bool
Fetch::validByteRequest(const RequestPtr &request, uint64_t epoch)
{
    if (frontend && epoch != frontend->translationEpoch()) return false;
    const auto validity = request->getExtension<InstructionCodeValidity>();
    return !(validity && validity->stale) &&
        !pendingCodeWrite(cpu->contextToThread(request->contextId()),
                          request->getPaddr());
}

auto
Fetch::selectByteRequest() -> decltype(byteRequests)::iterator
{
    if (retryPkt) {
        const auto retry = byteRequests.find(retryPkt->req);
        panic_if(retry == byteRequests.end() ||
                     !retry->second.progress.retrying(),
                 "Retry packet without an instruction request");
        return retry;
    }

    auto selected = byteRequests.end();
    bool found_demand = false;
    for (auto it = byteRequests.begin(); it != byteRequests.end(); ++it) {
        const auto &entry = it->second;
        if (!entry.progress.maySend()) {
            continue;
        }
        const auto owner = cpu->contextToThread(it->first->contextId());
        const bool needed = it->first == memReq[owner];
        if (selected == byteRequests.end() || (needed && !found_demand) ||
            (needed == found_demand && entry.order < selected->second.order)) {
            selected = it;
            found_demand = needed;
        }
    }
    return selected;
}

void
Fetch::sendReadyByteRequests()
{
    // A callback opens the port. Only this observation can send. The
    // rejected packet has priority, then demand, then older predictions.
    if (!byteSelectionNeeded || cacheBlocked) {
        return;
    }
    ++fetchStats.byteSelectionPasses;
    byteSelectionNeeded = false;
    using Terminal = TaoTraceFrontendRegistry::Terminal;
    while (true) {
        auto selected = selectByteRequest();
        if (selected == byteRequests.end()) {
            return;
        }
        const auto request = selected->first;
        const auto tid = cpu->contextToThread(request->contextId());
        const bool demand = memReq[tid] == request;
        if (fetchStatus[tid] == TrapPending ||
            !validByteRequest(request, selected->second.epoch)) {
            TaoTraceFrontendRegistry::noteTerminal(
                request,
                retryPkt ? Terminal::RetryDiscard
                         : Terminal::TranslationSquash,
                uint64_t(curTick()));
            selected->second.progress.detach();
            byteRequests.erase(selected);
            byteBufferBlocked[tid].reset();
            if (demand) {
                memReq[tid] = nullptr;
                if (fetchStatus[tid] != TrapPending) {
                    fetchStatus[tid] = Running;
                }
            }
            delete retryPkt;
            retryPkt = nullptr;
            retryTid = InvalidThreadID;
            continue;
        }

        PacketPtr packet = retryPkt;
        if (!packet) {
            packet = new Packet(request, MemCmd::ReadReq);
            packet->dataDynamic(new uint8_t[fetchBufferSize]);
            ++fetchStats.cacheLines;
        }
        auto &progress = selected->second.progress;
        progress.beginOffer();
        const bool accepted = icachePort.sendTimingReq(packet);
        progress.finishOffer(accepted);
        TaoTraceFrontendRegistry::noteSendAttempt(request, accepted);
        if (!accepted) {
            retryPkt = packet;
            retryTid = tid;
            cacheBlocked = true;
            byteSelectionNeeded = true;
            if (demand) {
                fetchStatus[tid] = IcacheWaitRetry;
            }
            return;
        }

        retryPkt = nullptr;
        retryTid = InvalidThreadID;
        if (demand) {
            fetchStatus[tid] = IcacheWaitResponse;
            lastIcacheStall[tid] = curTick();
        }
        ppFetchRequestSent->notify(request);
    }
}

void
Fetch::invalidateCode(Addr physical_block)
{
    if (!frontend) return;
    physical_block &= ~(cacheBlkSize - 1);
    // Ruby reports data evictions on the snooping instruction port too.
    // Revoke only same-line bytes, including replies already in transit.
    const auto revoke = [&](const RequestPtr &request) {
        if (!request || !request->hasPaddr() ||
            (request->getPaddr() & ~(cacheBlkSize - 1)) != physical_block)
            return;
        auto validity = request->getExtension<InstructionCodeValidity>();
        if (!validity) {
            validity = std::make_shared<InstructionCodeValidity>();
            request->setExtension(validity);
        }
        validity->stale = true;
    };
    for (const auto &[request, state] : byteRequests)
        revoke(request);
    for (Addr virtual_block : frontend->virtualCodeBlocks(physical_block))
        for (ThreadID tid = 0; tid < numThreads; ++tid)
            bac->invalidateCodeSnapshots(tid, virtual_block, cacheBlkSize);
    if (frontend->instructionBytes->matchesPhysicalBlock(
            physical_block, cacheBlkSize)) {
        for (ThreadID tid = 0; tid < numThreads; ++tid)
            fetchBufferValid[tid] = false;
    }
    frontend->invalidateCode(physical_block);
    bool decoded_overlap = expansionTemplate &&
        expansionTemplate->covers(physical_block);
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        const auto begin = decodedCodeBlocks[tid].begin();
        decoded_overlap |= std::find(begin,
            begin + decodedCodeBlockCount[tid], physical_block) !=
            begin + decodedCodeBlockCount[tid];
    }
    if (decoded_overlap) {
        expansionTemplate.reset();
        decodeCanReuse = false;
    }
}

void
Fetch::discardDecodedBoundary(ThreadID tid)
{
    decodedBoundary[tid] = nullptr;
    boundaryReadyCycle[tid] = 0;
    frontend->decodedDsbMiss(dsbMissExposed[tid]);
    dsbMissExposed[tid].reset();
    knownMite[tid] = false;
    decoder[tid]->reset();
    fetchOffset[tid] = 0;
    pc[tid]->as<X86ISA::PCState>().size(0);
    clearCodeDecode(tid);
    expansionTemplate.reset();
}

bool
Fetch::markCodeWrite(ThreadID tid, InstSeqNum after, Addr physical_block)
{
    bool matched = false;
    for (auto &record : pendingMemoryExpansion)
        matched |= record->markCodeWrite(tid, after, physical_block);
    if (frontend)
        matched |= frontend->markCodeWrite(tid, after, physical_block);
    auto begin = decodedCodeBlocks[tid].begin();
    auto end = begin + decodedCodeBlockCount[tid];
    if (std::find(begin, end, physical_block) != end) {
        if ((codeDecodeInProgress[tid] || decodedBoundary[tid]) && !macroop[tid]) {
            // A retained boundary is still frontend work. An older code
            // write discards it before the source can materialize the group.
            discardDecodedBoundary(tid);
        } else if (macroop[tid]) {
            expansionCodeStale[tid] = true;
        }
        matched = true;
    }
    return matched;
}

bool
Fetch::pendingCodeWrite(ThreadID tid, Addr physical_block)
{
    physical_block &= ~(cacheBlkSize - 1);
    if (!cpu->hasPendingCodeWrite(tid, physical_block)) return false;
    invalidateCode(physical_block);
    fetchBufferValid[tid] = false;
    DPRINTF(Fetch, "[tid:%i] Waiting for an older write to code line %#x\n",
            tid, physical_block);
    return true;
}

void
Fetch::invalidateTranslations()
{
    if (!frontend) return;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        discardByteRequests(tid);
        if (fetchStatus[tid] == ItlbWait || fetchStatus[tid] == IcacheWaitResponse ||
            fetchStatus[tid] == IcacheWaitRetry)
            fetchStatus[tid] = Running;
    }
    if (bac) bac->invalidateAllCodeSnapshots();
    frontend->invalidateTranslations();
    expansionTemplate.reset();
    decodeCanReuse = false;
    cpu->wakePipeline();
}

void
Fetch::IcachePort::recvTimingSnoopReq(PacketPtr pkt)
{
    if (pkt->isInvalidate()) fetch->invalidateCode(pkt->getAddr());
}
}
