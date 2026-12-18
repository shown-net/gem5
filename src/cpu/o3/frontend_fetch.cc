// SPDX-License-Identifier: BSD-3-Clause
// Native request and x86 functional-decode adapter for the component frontend.
#include "cpu/o3/fetch.hh"
#include <algorithm>
#include <cstring>
#include <optional>
#include "arch/x86/decoder.hh"
#include "arch/x86/insts/static_inst.hh"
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
        cpu->icacheTagStats.STALLS +=
            demand_translation && frontend ? elapsed : tags;
        if (translating)
            fetchStats.translationWithoutTagMiss += elapsed - tags;
        cpu->icacheDataStats.STALLS += now - std::max(lastIcacheAccounting, data_start);
        const bool active = data_start < now;
        if (active && !lastIcacheDataStall[tid])
            ++fetchStats.modelIcacheDataStallStarts;
        if (!active && lastIcacheDataStall[tid])
            ++fetchStats.modelIcacheDataStallEnds;
        lastIcacheDataStall[tid] = active;
    }
    lastIcacheAccounting = now;
}

bool
Fetch::emitFrontendRecord(InstructionDeliveryQueue::Sent delivery)
{
    // Rename already accepted the delivery description. A multi-slot
    // record can consume output width before its DynInst is available.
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
    Addr address = 0, physical = 0;
    std::array<uint8_t, 15> bytes;
    InstructionByteSpan span{};
    bool reusable = false;
    Result result = Result::NotReady;
    auto ready = [&] { return dec->instReady(); };
    auto read = [&] {
        span = frontend->instructionBytes->availableSpan(
            at.instAddr(), offset, dec->remainingBytes());
        address = span.address;
        result = frontend->instructionBytes->copyChunk(
            address, span.count, cycle, pending, bytes.data(), physical,
            reusable);
    };
    auto missing = [&] { return result == Result::Missing; };
    auto invalid = [&] { return result == Result::Invalidated; };
    auto served = [&] { return result == Result::Served; };
    auto request = [&] { fetchCacheLine(address, tid, at.instAddr()); };
    auto revoke = [&] {
        dec->reset();
        offset = 0;
        clearCodeDecode(tid);
        expansionTemplate.reset();
    };
    auto consume = [&] {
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
        if (cpu->instructionTranslationObservation)
            dec->observeInstructionChunk(
                frontend->instructionBytes->instructionTranslation(address, span.count),
                cpu->tcBase(tid)->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) & ~uint64_t(0xfff));
        dec->supplyBytes(at, bytes.data(), span.count, span.endsService);
        // The next demand moves past an exhausted service even when
        // its last byte completed a held instruction. Do not issue it here.
        if (dec->needMoreBytes())
            offset += span.count;
    };
    while (!ready()) {
        read();
        if (missing()) {
            request();
            break;
        }
        if (invalid()) {
            revoke();
            break;
        }
        if (!served())
            break;
        consume();
    }
    return ready();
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
            if (head && !frontend->dsb->candidate(
                    frontend->identity(pc[waiting_tid]->instAddr()),
                    uint64_t(cpu->curCycle())))
                fetchPredictedBytes(waiting_tid, head);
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
    bool fetching_successor = false;
    FetchTargetPtr curFT;
    auto targetDelay = [&] { return noTargetBranch[tid] || cycle < btbReadyCycle[tid]; };
    auto microWait = [&] { return bool(microcodeControl[tid]); };
    auto chargeWait = [&] {
        ++fetchStats.microcodeControlWaitCycles;
        if (repStringKind(macroop[tid].get()) != RepStringKind::None)
            ++fetchStats.repControlWaitCycles;
    };
    auto stalled = [&] { return checkStall(tid); };
    auto observe = [&] {
        if (fetchStatus[tid] == IcacheAccessComplete)
            fetchStatus[tid] = Running;
        fetching_successor = byteLookahead[tid] &&
            (fetchStatus[tid] == ItlbWait || fetchStatus[tid] == IcacheWaitResponse ||
             fetchStatus[tid] == IcacheWaitRetry);
    };
    auto waiting = [&] { return fetchStatus[tid] != Running && !fetching_successor; };
    auto noTarget = [&] { return decoupledFrontEnd && !ftq->isHeadReady(tid); };
    auto waitTarget = [&] {
        if (!fetching_successor)
            ftqReady(tid);
        ++fetchStats.status[FtqWait];
    };
    auto bind = [&] {
        if (frontend->context(cpu->tcBase(tid)->readMiscRegNoEffect(X86ISA::misc_reg::Cr3),
                              dec->frontendContext())) {
            discardByteRequests(tid);
            if (!macroop[tid] && (decodedBoundary[tid] || codeDecodeInProgress[tid]))
                discardDecodedBoundary(tid);
            if (fetchStatus[tid] == ItlbWait || fetchStatus[tid] == IcacheWaitResponse ||
                fetchStatus[tid] == IcacheWaitRetry)
                fetchStatus[tid] = Running;
            bac->invalidateAllCodeSnapshots();
        }
        if (decoupledFrontEnd)
            curFT = ftq->readHead(tid);
    };
    auto redirected = [&] { return curFT && !curFT->inRange(pc[tid]->instAddr()); };
    auto resteer = [&] { bacResteer(*pc[tid], tid); };
    auto interrupted = [&] { return checkInterrupt(pc[tid]->instAddr()) && !delayedCommit[tid]; };
    auto lengthWait = [&] { return decodedBoundary[tid] && cycle < boundaryReadyCycle[tid]; };
    auto accountLength = [&] { ++cpu->decodeStats.LCP; };
    if (targetDelay())
        return;
    if (microWait()) {
        chargeWait();
        return;
    }
    if (stalled())
        return;
    observe();
    if (waiting())
        return;
    if (noTarget()) {
        waitTarget();
        return;
    }
    bind();
    if (redirected()) {
        resteer();
        return;
    }
    if (interrupted())
        return;
    if (lengthWait()) {
        accountLength();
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
        if (cleanLine == block)
            return false;
        if (pendingCodeWrite(tid, block))
            return true;
        cleanLine = block;
        return false;
    };
    auto pendingTemplateWrite = [&](const FrontendTemplate *value) {
        if (!value) return false;
        const auto count = value->physicalBlocks.size();
        for (size_t i = 0; i < count; ++i) {
            // Invalidation can destroy value, so return immediately on a hit.
            if (pending(value->physicalBlocks[i])) return true;
        }
        return false;
    };
    auto lookupValidated = [&]() -> const FrontendTemplate * {
        // A synchronous native ITLB hit completes now. Do not insert a
        // Fetch bubble solely because the code lease needed refreshing.
        // A maximum-length x86 instruction can require two adjacent lines.
        for (unsigned check = 0; check < 2; ++check) {
            auto result = frontend->lookup(at.instAddr(), cycle);
            if (result.state != DsbLookupResult::State::NeedsValidation) {
                if (result.state == DsbLookupResult::State::Miss &&
                    !dsbMissExposed[tid]) {
                    dsbMissExposed[tid] = std::make_shared<bool>(false);
                    frontend->decodingDsbMiss(dsbMissExposed[tid]);
                }
                return result.value;
            }
            fetchCacheLine(result.missingBlock, tid, at.instAddr());
            if (fetchStatus[tid] != Running || memReq[tid]) return nullptr;
        }
        const auto result = frontend->lookup(at.instAddr(), cycle);
        if (result.state == DsbLookupResult::State::Miss &&
            !dsbMissExposed[tid]) {
            dsbMissExposed[tid] = std::make_shared<bool>(false);
            frontend->decodingDsbMiss(dsbMissExposed[tid]);
        }
        return result.value;
    };
    const FrontendTemplate *cached = nullptr;
    FrontendSource source = FrontendSource::Mite;
    bool staleTemplate = false;
    auto microcode = [&] {
        return in_rom || (current_macro && current_macro->usesMicrocodeService() &&
                           at.microPC() >= current_macro->microcodePrefixOps());
    };
    auto expanding = [&] { return bool(current_macro); };
    auto retained = [&] { return bool(decodedBoundary[tid]); };
    auto fromMS = [&] { source = FrontendSource::Microcode; };
    auto fromExpansion = [&] { source = expansionSource; };
    auto fromBoundary = [&] { source = boundarySource[tid]; };
    auto probe = [&] {
        cached = lookupValidated();
        staleTemplate = !waiting() && pendingTemplateWrite(cached);
    };
    auto stale = [&] { return staleTemplate; };
    auto hit = [&] { return cached != nullptr; };
    auto fromDSB = [&] { source = FrontendSource::Dsb; };
    auto lookahead = [&] {
        if (frontend->instructionBytes->requestDepth > 1 &&
            source == FrontendSource::Mite && curFT)
            fetchPredictedBytes(tid, curFT);
        if (frontend->instructionBytes->requestDepth == 1 &&
            source == FrontendSource::Mite && curFT && !memReq[tid] &&
            frontend->instructionBytes->contains(at.instAddr())) {
            const Addr successor = curFT->readPredTarg().instAddr();
            if (fetchBufferAlignPC(successor) !=
                    fetchBufferAlignPC(at.instAddr()) &&
                !frontend->instructionBytes->contains(successor))
                fetchCacheLine(successor, tid, successor, true);
        }
    };
    auto accepts = [&] { return frontend->canAccept(source); };
    auto decodeOnly = [&] {
        return source == FrontendSource::Mite && !current_macro && !in_rom &&
               !decodedBoundary[tid] && pendingMemoryExpansion.empty();
    };
    auto fusionProbe = [&] {
        const auto root = decodedBoundary[tid] ? decodedBoundary[tid] :
            cached ? cached->macroop : StaticInstPtr{};
        return !current_macro && !in_rom && pendingMemoryExpansion.empty() && root &&
               frontend->canAcceptFusionFollower(source, root, at, tid,
                                                 cpu->nextInstSeq(), cycle);
    };
    auto refill = [&] {
        // A retained expansion already owns its instruction bytes.
        if (source == FrontendSource::Mite && !current_macro && !memReq[tid] &&
            !frontend->instructionBytes->contains(at.instAddr()))
            fetchCacheLine(at.instAddr(), tid, at.instAddr());
    };
    if (microcode()) {
        fromMS();
    } else if (expanding()) {
        fromExpansion();
    } else if (retained()) {
        fromBoundary();
    } else {
        probe();
        if (waiting() || stale())
            return;
        if (hit())
            fromDSB();
    }
    lookahead();
    bool source_accepts = accepts();
    if (!source_accepts && !decodeOnly() && !fusionProbe()) {
        refill();
        return;
    }
    unsigned limit = source_accepts ? frontend->sourceService(source)->freeBatchSlots() : 0;
    bool fusion_only = false;
    unsigned instruction_limit = frontend->sourceService(source)->maxInstructions();
    unsigned accepted_instructions = pendingMemoryExpansion.empty() ? 0 : 1;
    unsigned decoder_units = accepted_instructions;
    StaticInst::DecodeCost root_cost;
    unsigned consumed_targets = 0;
    bool stop = false;
    std::vector<FrontendRecordPtr> records = std::move(pendingMemoryExpansion);
    unsigned slots = 0;
    std::vector<FrontendFillCandidate> fills;
    AllocationGroupPtr &memoryGroup = memoryExpansionGroup;
    DeliveryGroupPtr &deliveryGroup = deliveryExpansionGroup;
    const auto sourceSlots = [&](const StaticInstPtr &op,
                                 const StaticInstPtr &parent, MicroPC upc) {
        const auto group = instructionMemberGroup(parent.get(), upc, true);
        return group.count > 1 ? unsigned(upc == group.first) :
            initialDemand(*op, source,
                          orderingForm(*cpu, *(parent ? parent : op)),
                          upc).frontendUnits;
    };
    for (const auto &record : records)
        slots += sourceSlots(record->instruction, record->macroop,
                             record->pc->microPC());
    const auto holdBoundary = [&](StaticInstPtr root, FrontendSource next,
                                  uint64_t ready) {
        decodedBoundary[tid] = std::move(root);
        boundarySource[tid] = next;
        boundaryReadyCycle[tid] = ready;
    };

    StaticInstPtr op, root;
    FrontendRecordPtr record;
    auto allocation = instructionMemberGroup(
        current_macro.get(), at.microPC(), false);
    auto delivery = instructionMemberGroup(
        current_macro.get(), at.microPC(), true);
    bool was_in_rom = false, target_exit = false, finished = false;
    unsigned first_slots = 0, record_slots = 0;
    auto more = [&] { return records.size() < 4 * MaxWidth && !stop; };
    auto begin = [&] {
        op = nullptr;
        root = nullptr;
        was_in_rom = in_rom;
    };
    auto needTarget = [&] { return decoupledFrontEnd && !curFT; };
    auto available = [&] { return consumed_targets < maxFTPerCycle && ftq->isHeadReady(tid); };
    auto takeTarget = [&] { curFT = ftq->readHead(tid); };
    auto exitDelay = [&] {
        return curFT && curFT->isExitBranch(at.instAddr()) && !curFT->exitReady(cycle);
    };
    auto hasMacro = [&] { return current_macro || in_rom; };
    auto full = [&] { return accepted_instructions >= instruction_limit; };
    auto checkSuccessor = [&] {
        return source == FrontendSource::Mite && accepted_instructions &&
               !decodedBoundary[tid] && !codeDecodeInProgress[tid];
    };
    auto successor = [&] { cached = lookupValidated(); };
    auto takeBoundary = [&] { root = std::move(decodedBoundary[tid]); };
    auto dsb = [&] { return source == FrontendSource::Dsb; };
    auto validate = [&] {
        if (!cached)
            cached = lookupValidated();
        staleTemplate = !cached || pendingTemplateWrite(cached);
    };
    auto useTemplate = [&] {
        panic_if(cached->physicalBlocks.size() > decodedCodeBlocks[tid].size(),
                 "Template spans too many physical code blocks");
        decodedCodeBlockCount[tid] = cached->physicalBlocks.size();
        std::copy(cached->physicalBlocks.begin(), cached->physicalBlocks.end(),
                  decodedCodeBlocks[tid].begin());
        codeDecodeInProgress[tid] = false;
        root = cached->macroop;
        auto &xpc = at.as<X86ISA::PCState>();
        xpc.size(cached->bytes);
        xpc.functionalBytes(cached->encoding, cached->bytes,
                            cached->identity.decoderContext);
        if (cpu->instructionTranslationObservation)
            xpc.instructionTranslation(frontend->instructionTranslation(at.instAddr(),cached->bytes));
        xpc.npc(xpc.pc() + cached->bytes);
        offset = 0;
        dec->reset();
        cached = nullptr;
    };
    bool byteReady = false;
    auto fetchChunks = [&] {
        byteReady = decodeChunks(tid, offset, cycle, pending);
    };
    auto decoded = [&] { return byteReady; };
    auto decode = [&] {
        root = dec->decode(at);
        ++fetchStats.decodedBoundaries;
        codeDecodeInProgress[tid] = false;
        if (decodeCanReuse) {
            std::array<Addr, 2> blocks;
            unsigned count;
            const auto &decoded = at.as<X86ISA::PCState>();
            const unsigned bytes = decoded.size();
            if (frontend->physicalBlocks(at.instAddr(), bytes,
                                         blocks, count)) {
                panic_if(decoded.functionalByteCount() != bytes,
                         "DSB template length differs from decoder witness");
                expansionTemplate = FrontendTemplate{
                    frontend->identity(at.instAddr()), root, {},
                    bytes, {blocks.begin(), blocks.begin() + count}, 0};
                expansionTemplate->encoding = decoded.functionalBytes();
                expansionFirstSequence = 0;
            }
        }
        decodeCanReuse = true;
    };
    auto lengthChanging = [&] {
        return root->hasLengthChangingPrefix() &&
            uint64_t(frontend->mite->lcpCycles);
    };
    auto delayLength = [&] {
        // Retain the decoded root so retries cannot charge this prefix twice.
        holdBoundary(std::move(root), source,
                     cycle + uint64_t(frontend->mite->lcpCycles));
        ++cpu->decodeStats.LCP;
    };
    auto matchFusion = [&] {
        fusion_only = !source_accepts &&
            frontend->canAcceptFusionFollower(source, root, at, tid,
                                               cpu->nextInstSeq(), cycle);
    };
    auto denied = [&] { return !source_accepts && !fusion_only; };
    auto hold = [&] {
        holdBoundary(std::move(root), source, cycle);
        if (source == FrontendSource::Mite)
            ++fetchStats.boundariesWaitingForMite;
    };
    auto backpressure = [&] {
        hold();
        cpu->activityThisCycle();
    };
    auto identify = [&] {
        auto &xpc = at.as<X86ISA::PCState>();
        if (auto *observer = cpu->archObservers[tid];
            observer && !xpc.functionalMacroOrigin().valid())
            xpc.functionalMacroOrigin(observer->newMacroOrigin());
    };
    auto switchSource = [&] {
        const auto form = orderingForm(*cpu, *root);
        const bool sequencer = root->usesMicrocodeService() ||
            memorySequence(form) ||
            (sequenced(form) && source != FrontendSource::Dsb);
        return sequencer && !root->microcodePrefixOps() &&
               source != FrontendSource::Microcode;
    };
    auto msOpen = [&] {
        return records.empty() && frontend->canAccept(FrontendSource::Microcode);
    };
    auto holdMS = [&] { holdBoundary(std::move(root), FrontendSource::Microcode, cycle); };
    auto switchMS = [&] {
        source = FrontendSource::Microcode;
        limit = std::min(frontend->ms->freeBatchSlots(), frontend->ms->extractionWidth());
        instruction_limit = frontend->ms->maxInstructions();
    };
    auto measureRoot = [&] {
        const StaticInstPtr parent = root->isMacroop() ? root : nullptr;
        const auto allocation = instructionMemberGroup(
            parent.get(), at.microPC(), false);
        const auto delivery = instructionMemberGroup(
            parent.get(), at.microPC(), true);
        const MicroPC upc =
            ((allocation.count > 1 && at.microPC() != allocation.first) ||
             (delivery.count > 1 && at.microPC() != delivery.first)) ?
                0 : at.microPC();
        const auto first = parent ? parent->fetchMicroop(upc) : root;
        first_slots = fusion_only ? 0 : sourceSlots(first, parent, upc);
        root_cost = {};
        if (source == FrontendSource::Mite && parent && !fusion_only) {
            root_cost = parent->decodeCost;
            // Ordering sequences depend on the active CPU service. They
            // can replace the ordinary decoder budget at this boundary.
            const auto form = orderingForm(*cpu, *parent);
            if (form != OrderingForm::None) {
                const unsigned prefix = parent->usesMicrocodeService() ?
                    parent->microcodePrefixOps() : parent->functionalMicroops();
                unsigned units = 0;
                for (unsigned i = 0; i < prefix; ++i)
                    units += orderingDemand(form, false, i).frontendUnits;
                root_cost.miteUnits = std::max(1u, units);
                root_cost.firstDecoder = units > 1;
            }
        }
    };
    auto exceeds = [&] {
        if (slots + first_slots > limit && (!limit || slots)) return true;
        if (source != FrontendSource::Mite || !accepted_instructions)
            return false;
        return root_cost.firstDecoder ||
            decoder_units + root_cost.miteUnits > instruction_limit;
    };
    auto acceptRoot = [&] {
        decoder_units += root_cost.miteUnits;
        ++accepted_instructions;
        ++cpu->fetchStats[tid]->numInsts;
        expansionSource = source;
        if (root->isMacroop()) {
            current_macro = root;
        } else {
            op = root;
            offset = 0;
        }
    };
    auto changeBatch = [&] {
        return current_macro && current_macro->usesMicrocodeService() &&
               at.microPC() >= current_macro->microcodePrefixOps() &&
               source != FrontendSource::Microcode;
    };
    auto expand = [&] {
        allocation = instructionMemberGroup(
            current_macro.get(), at.microPC(), false);
        delivery = instructionMemberGroup(
            current_macro.get(), at.microPC(), true);
        if ((!memoryGroup && allocation.count > 1 &&
             at.microPC() != allocation.first) ||
            (!deliveryGroup && delivery.count > 1 &&
             at.microPC() != delivery.first)) {
            // A precise replay may arrive at a lowered internal operation.
            // Shared units are assembled again from the architectural start.
            const auto decoded = at.as<X86ISA::PCState>();
            at.set(at.instAddr());
            auto& replay = at.as<X86ISA::PCState>();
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
        if (in_rom) op = dec->fetchRomMicroop(at.microPC(), current_macro);
        else if (current_macro) op = current_macro->fetchMicroop(at.microPC());
        if (op)
            record_slots = fusion_only ? 0 : sourceSlots(op, current_macro, at.microPC());
    };
    auto fits = [&] {
        return op && (slots + record_slots <= limit ||
                      (limit && (deliveryGroup || records.empty())));
    };
    auto describe = [&] {
        record = std::make_unique<FrontendRecord>(cpu, tid, op, current_macro,
            at, in_rom ? FrontendSource::Microcode : source, true);
        if (current_macro) {
            if (!macroInstances[tid]) macroInstances[tid] = record->sequence;
            record->macroInstance = macroInstances[tid];
        }
        if (expansionTemplate && !expansionFirstSequence)
            expansionFirstSequence = record->sequence;
        record->dsbMiss = dsbMissExposed[tid] != nullptr;
        record->dsbMissExposed = dsbMissExposed[tid];
        const unsigned code_bytes = at.as<X86ISA::PCState>().size();
        bool have_code_blocks = decodedCodeBlockCount[tid] != 0;
        if (have_code_blocks) {
            panic_if(decodedCodeBlockCount[tid] > record->codeBlocks.size(),
                     "Instruction spans too many physical code blocks");
            record->codeBlockCount = decodedCodeBlockCount[tid];
            std::copy_n(decodedCodeBlocks[tid].begin(), record->codeBlockCount,
                        record->codeBlocks.begin());
        } else {
            have_code_blocks = frontend->physicalBlocks(
                at.instAddr(), code_bytes, record->codeBlocks,
                record->codeBlockCount);
        }
        if (!have_code_blocks && code_bytes &&
            frontend->instructionBytes->contains(at.instAddr()) &&
            frontend->instructionBytes->contains(at.instAddr() + code_bytes - 1)) {
            // A same-line D-cache replacement can invalidate the lease after
            // translation but before the I-fetch response. The returned byte
            // buffer still identifies the physical bytes actually decoded.
            const Addr first = frontend->instructionBytes->physical(at.instAddr()) &
                               ~(cacheBlkSize - 1);
            const Addr last = frontend->instructionBytes->physical(
                at.instAddr() + code_bytes - 1) & ~(cacheBlkSize - 1);
            record->codeBlocks[0] = first;
            record->codeBlockCount = 1;
            if (last != first) record->codeBlocks[record->codeBlockCount++] = last;
            have_code_blocks = true;
        }
        if (have_code_blocks) {
            record->staleCode = expansionCodeStale[tid];
        } else {
            DPRINTF(Fetch, "[tid:%i] No physical code identity for [sn:%llu] PC %s\n",
                    tid, record->sequence, at);
        }
        if (allocation.count > 1) {
            if (!memoryGroup) {
                panic_if(at.microPC() != allocation.first,
                         "Allocation group began mid-expansion");
                memoryGroup = std::make_shared<AllocationGroup>(record->sequence,
                    record->sequence + cpu->instSeqStride() *
                        (allocation.count - 1), 0, 0, cpu->instSeqStride());
                memoryGroup->independentBackendEntries =
                    allocation.independentBackendEntries;
            }
            record->allocationGroup = memoryGroup;
        }
        if (delivery.count > 1) {
            if (!deliveryGroup) {
                panic_if(at.microPC() != delivery.first,
                         "Delivery group began mid-expansion");
                deliveryGroup = std::make_shared<DeliveryGroup>(record->sequence,
                    record->sequence + cpu->instSeqStride() *
                        (delivery.count - 1), cpu->instSeqStride());
            }
            record->deliveryGroup = deliveryGroup;
        }
    };
    auto predict = [&] {
        const Cycles target_delay = op->isControl() ?
            bac->btbLookupLatency(tid, at.instAddr()) : Cycles(0);
        const bool supplied_target = curFT &&
            curFT->isExitBranch(at.instAddr()) && curFT->ready(cycle);
        const bool static_microcode_jump =
            op->isMicrocodeControl() && !op->isCondCtrl();
        if (op->isMicrocodeControl()) {
            if (static_microcode_jump) {
                // This internal jump has no operand-dependent decision.
                // Keep its functional record and commit order, but do not
                // wait for a backend round trip to learn the constant UPC.
                auto target = op->branchTarget(at);
                set(record->predictedPC, *target);
            } else {
                op->advancePC(*record->predictedPC);
            }
        } else record->prediction = decoupledFrontEnd ?
            bac->predictFrontendInstruction(op, record->sequence, tid,
                                             *record->predictedPC, curFT) :
            bac->predictInstruction(op, record->sequence, tid,
                                    *record->predictedPC);
        target_exit = curFT && curFT->isExitInst(at.instAddr()) &&
            (!op->isMicroop() || op->isLastMicroop());
        if (target_exit && curFT->isExitBranch(at.instAddr()) && !op->isControl())
            bac->discardNonBranchTarget(tid, at.instAddr());
        stop = at.branching() || record->prediction.taken;
        // Internal predictions stay out of architectural branch history.
        // Wrong-path records use normal ROB/LSQ squash before retirement.
        if (record->prediction.taken && target_delay > Cycles(0) && !supplied_target)
            btbReadyCycle[tid] = cycle + uint64_t(target_delay) + 1;
        if (op->isControl()) ++cpu->fetchStats[tid]->numBranches;
        if (stop) ++fetchStats.predictedBranches;
        delayedCommit[tid] = op->isDelayedCommit();
        finished = op->isLastMicroop() ||
            at.instAddr() != record->predictedPC->instAddr();
        if (finished && curFT) {
            const unsigned bytes = record->pc->as<X86ISA::PCState>().size();
            curFT->consumed(record->pc->instAddr() + std::max(bytes, 1u) - 1);
        }
        if (finished && expansionTemplate)
            expansionTemplate->endsEntry = record->prediction.taken || op->isUncondCtrl();
        if (expansionTemplate && !in_rom &&
            (source == FrontendSource::Mite ||
             sequenced(record->ordering)))
            expansionTemplate->operations.push_back(op);
        if (in_rom) expansionTemplate.reset();
    };
    auto follow = [&] {
        if (record->prediction.noTargetTaken) {
            noTargetBranch[tid] = record->sequence;
            if (curFT)
                bac->waitForTarget(tid, curFT, *record->pc, *record->predictedPC);
            stop = true;
        }
        set(at, *record->predictedPC);
        if (curFT && !record->prediction.noTargetTaken &&
            (target_exit || !curFT->inRange(at.instAddr()) ||
                      !ftq->isReady(tid))) {
            ++consumed_targets;
            if (!ftq->popHead(tid)) {
                bacResteer(at, tid);
                stop = true;
            }
            curFT = nullptr;
        }
        if (record->prediction.requiresResteer &&
            !record->prediction.noTargetTaken) {
            bacResteer(at, tid);
            if (op->isRasReturn() && record->prediction.taken &&
                record->prediction.targetValid &&
                bac->returnNeedsRedirect(tid, record->prediction)) {
                toBAC->fetchInfo[tid].discoveredReturn = record->sequence;
            }
            curFT = nullptr;
            stop = true;
        }
    };
    auto append = [&] {
        const auto single = [](const StaticInstPtr &inst) {
            return !inst->isMicroop() || (inst->isFirstMicroop() && inst->isLastMicroop());
        };
        if (source != FrontendSource::Microcode &&
            single(op) && !records.empty()) {
            auto &previous = records.back();
            // A memory source split at RAT can still be the complete last
            // producer at decode. Its load remains a separate allocation.
            const bool producer_ready = single(previous->instruction) ||
                (previous->allocationGroup &&
                 previous->allocationGroup->end == previous->sequence) ||
                (!previous->allocationGroup &&
                 previous->deliveryGroup &&
                 previous->deliveryGroup->end == previous->sequence &&
                 previous->instruction->isLastMicroop());
            if (producer_ready &&
                (!previous->allocationGroup || !previous->allocationGroup->branch) &&
                previous->instruction->canStartMacroFusion() &&
                previous->instruction->canMacroFuseWith(*op) &&
                previous->pc->instAddr() + previous->instruction->size() == record->pc->instAddr() &&
                FrontendCoordinator::fusionEligibleBranchAddress(
                    record->pc->instAddr())) {
                auto group = previous->allocationGroup;
                if (!group) {
                    group = std::make_shared<AllocationGroup>(previous->sequence,
                        record->sequence, previous->sequence, record->sequence,
                        cpu->instSeqStride());
                } else {
                    group->branchProducer = previous->sequence;
                    group->branch = group->end = record->sequence;
                }
                previous->allocationGroup = group;
                record->allocationGroup = std::move(group);
                auto delivery = previous->deliveryGroup;
                if (!delivery)
                    delivery = std::make_shared<DeliveryGroup>(
                        previous->sequence, record->sequence, cpu->instSeqStride());
                else
                    delivery->end = record->sequence;
                previous->deliveryGroup = record->deliveryGroup = delivery;
                record_slots = 0;
            }
        }
        slots += record_slots;
        records.push_back(std::move(record));
        if (fusion_only) stop = true;
        if (memoryGroup && records.back()->sequence == memoryGroup->end)
            memoryGroup.reset();
        if (deliveryGroup && records.back()->sequence == deliveryGroup->end)
            deliveryGroup.reset();
        // One expansion may describe more items than the source buffer can
        // hold. Keep its remaining items as unadmitted metadata, and do not
        // admit a younger expansion until that stream has entered the source.
        if (slots > limit && !deliveryGroup)
            stop = true;
        frontendBatchPending = true;
        if (!finished && expansionTemplate && current_macro &&
            current_macro->usesMicrocodeService() &&
            current_macro->microcodePrefixOps() &&
            at.microPC() == current_macro->microcodePrefixOps()) {
            fills.push_back({std::move(*expansionTemplate),
                expansionFirstSequence, records.back()->sequence,
                records.back().get()});
            expansionTemplate.reset();
            expansionFirstSequence = 0;
        }
        if (finished) {
            current_macro = nullptr;
            macroInstances[tid] = 0;
            memoryGroup.reset();
            deliveryGroup.reset();
            offset = 0;
            clearCodeDecode(tid);
            frontend->decodedDsbMiss(dsbMissExposed[tid]);
            dsbMissExposed[tid].reset();
            if (expansionTemplate) {
                fills.push_back({std::move(*expansionTemplate),
                    expansionFirstSequence, records.back()->sequence,
                    records.back().get()});
                expansionTemplate.reset();
                expansionFirstSequence = 0;
            }
            if (source == FrontendSource::Microcode) stop = true;
        }
        in_rom = isRomMicroPC(at.microPC());
        if (in_rom != was_in_rom) stop = true;
        if (op->isQuiesce()) {
            fetchStatus[tid] = QuiescePending;
            stop = true;
        }
    };
    while (more()) {
        begin();
        if (needTarget()) {
            if (!available())
                break;
            takeTarget();
            if (redirected()) {
                resteer();
                break;
            }
        }
        if (exitDelay())
            break;
        if (!hasMacro()) {
            if (full())
                break;
            if (checkSuccessor()) {
                successor();
                if (hit() || waiting())
                    break;
            }
            if (retained()) {
                takeBoundary();
            } else if (dsb()) {
                validate();
                if (stale())
                    break;
                useTemplate();
            } else {
                fetchChunks();
                if (!decoded())
                    break;
                decode();
                if (lengthChanging()) {
                    delayLength();
                    break;
                }
            }
            matchFusion();
            if (denied()) {
                backpressure();
                break;
            }
            identify();
            if (switchSource()) {
                if (!msOpen()) {
                    holdMS();
                    break;
                }
                switchMS();
            }
            measureRoot();
            if (exceeds()) {
                hold();
                break;
            }
            acceptRoot();
        }
        if (changeBatch())
            break;
        expand();
        if (!fits())
            break;
        describe();
        predict();
        follow();
        append();
    }
    if (deliveryGroup) {
        // A single delivery item needs all of its functional references.
        // An incomplete allocation group does not hold an earlier item here;
        // Rename assembles that group after receiving its separate items.
        size_t first = records.size();
        while (first && records[first - 1]->deliveryGroup == deliveryGroup)
            --first;
        for (size_t i = first; i < records.size(); ++i)
            pendingMemoryExpansion.push_back(std::move(records[i]));
        records.resize(first);
        if (accepted_instructions) --accepted_instructions;
        cpu->activityThisCycle();
    }
    macroop[tid] = current_macro;
    fetchOffset[tid] = offset;
    numInst += records.size();
    if (!records.empty()) {
        frontend->submit(source, std::move(records), accepted_instructions,
                         std::move(fills), cycle, fusion_only);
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
        byteRequests.size() >= limit ||
        frontend->instructionBytes->contains(address) ||
        byteRequestPending(address, tid) ||
        frontend->dsb->candidate(frontend->identity(address), cycle))
        return false;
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
    const Addr next_line = fetchBufferAlignPC(pc[tid]->instAddr()) +
                           fetchBufferSize;
    if (next_line <= target->endAddress() &&
        startByteLookahead(next_line, tid))
        return;
    if (ftq->isLocked(tid)) return;
    if (startByteLookahead(target->readPredTarg().instAddr(), tid))
        return;
    for (unsigned i = 1; i <= frontend->instructionBytes->requestDepth; ++i) {
        auto next = ftq->readAhead(tid, i);
        if (!next) break;
        if (startByteLookahead(next->startAddress(), tid))
            return;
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

void
Fetch::sendReadyByteRequests()
{
    // A callback opens the port. Only this observation can send. The
    // rejected packet has priority, then demand, then older predictions.
    if (!byteSelectionNeeded || cacheBlocked)
        return;
    ++fetchStats.byteSelectionPasses;
    byteSelectionNeeded = false;
    using Terminal = TaoTraceFrontendRegistry::Terminal;
    auto selected = byteRequests.end();
    RequestPtr request;
    PacketPtr packet = nullptr;
    ThreadID tid = InvalidThreadID;
    bool demand = false, valid = false, accepted = false;
    auto choose = [&] {
        if (retryPkt) {
            selected = byteRequests.find(retryPkt->req);
            panic_if(selected == byteRequests.end() ||
                     !selected->second.progress.retrying(),
                     "Retry packet without an instruction request");
            return;
        }
        selected = byteRequests.end();
        bool found_demand = false;
        for (auto it = byteRequests.begin(); it != byteRequests.end(); ++it) {
            const auto &entry = it->second;
            if (!entry.progress.maySend())
                continue;
            const auto owner = cpu->contextToThread(it->first->contextId());
            const bool needed = it->first == memReq[owner];
            if (selected == byteRequests.end() || (needed && !found_demand) ||
                (needed == found_demand && entry.order < selected->second.order)) {
                selected = it;
                found_demand = needed;
            }
        }
    };
    auto empty = [&] { return selected == byteRequests.end(); };
    auto validate = [&] {
        request = selected->first;
        tid = cpu->contextToThread(request->contextId());
        demand = memReq[tid] == request;
        valid = fetchStatus[tid] != TrapPending &&
            validByteRequest(request, selected->second.epoch);
    };
    auto stale = [&] { return !valid; };
    auto discard = [&] {
        TaoTraceFrontendRegistry::noteTerminal(request, retryPkt ? Terminal::RetryDiscard :
            Terminal::TranslationSquash, uint64_t(curTick()));
        selected->second.progress.detach();
        byteRequests.erase(selected);
        if (demand) {
            memReq[tid] = nullptr;
            if (fetchStatus[tid] != TrapPending)
                fetchStatus[tid] = Running;
        }
        delete retryPkt;
        retryPkt = nullptr;
        retryTid = InvalidThreadID;
    };
    auto send = [&] {
        packet = retryPkt;
        if (!packet) {
            packet = new Packet(request, MemCmd::ReadReq);
            packet->dataDynamic(new uint8_t[fetchBufferSize]);
            ++fetchStats.cacheLines;
        }
        accepted = selected->second.progress.submit(
            [&] { return icachePort.sendTimingReq(packet); });
        TaoTraceFrontendRegistry::noteSendAttempt(request, accepted);
    };
    auto refused = [&] { return !accepted; };
    auto retain = [&] {
        retryPkt = packet;
        retryTid = tid;
        cacheBlocked = true;
        byteSelectionNeeded = true;
        if (demand)
            fetchStatus[tid] = IcacheWaitRetry;
    };
    auto issue = [&] {
        retryPkt = nullptr;
        retryTid = InvalidThreadID;
        if (demand) {
            fetchStatus[tid] = IcacheWaitResponse;
            lastIcacheStall[tid] = curTick();
        }
        ppFetchRequestSent->notify(request);
    };
    while (true) {
        choose();
        if (empty())
            break;
        validate();
        if (stale()) {
            discard();
            continue;
        }
        send();
        if (refused()) {
            retain();
            break;
        }
        issue();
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
        std::find(expansionTemplate->physicalBlocks.begin(),
            expansionTemplate->physicalBlocks.end(), physical_block) !=
            expansionTemplate->physicalBlocks.end();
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
