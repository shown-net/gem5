// SPDX-License-Identifier: BSD-3-Clause
// Native request and x86 functional-decode adapter for the component frontend.
#include "cpu/o3/fetch.hh"
#include <algorithm>
#include <cstring>
#include <set>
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
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        // Count a cycle once even when multiple demand or lookahead fetches
        // translate concurrently. Old epochs and cancelled requests no
        // longer represent work belonging to the current fetch stream.
        bool pending_translation = false;
        if (cpu->unhaltedClockStats.running[tid]) {
            if (frontend) {
                for (const auto &[request, state] : byteRequests) {
                    if (!state.cancelled && !state.translated &&
                        state.epoch == frontend->translationEpoch() &&
                        cpu->contextToThread(request->contextId()) == tid) {
                        pending_translation = true;
                        break;
                    }
                }
                // The legacy demand request can also be in translation
                // without an entry in the lookahead request map.
                if (!pending_translation && fetchStatus[tid] == ItlbWait &&
                    memReq[tid] && byteRequests.find(memReq[tid]) ==
                        byteRequests.end())
                    pending_translation = true;
            } else {
                pending_translation = fetchStatus[tid] == ItlbWait;
            }
        }
        if (pending_translation && now > lastIcacheAccounting)
            cpu->icacheTagStats.STALLS += now - lastIcacheAccounting;
        const auto note_data_stall = [&](bool active) {
            // Several callbacks can account at the same edge. Record only
            // the state of an elapsed sampled interval, retaining it across
            // Marker snapshots and ordinary stats resets.
            if (now <= lastIcacheAccounting) return;
            if (active && !lastIcacheDataStall[tid])
                ++fetchStats.modelIcacheDataStallStarts;
            if (!active && lastIcacheDataStall[tid])
                ++fetchStats.modelIcacheDataStallEnds;
            lastIcacheDataStall[tid] = active;
        };
        if (!cpu->unhaltedClockStats.running[tid] || stalls[tid].decode) {
            note_data_stall(false);
            continue;
        }
        RequestPtr waiting;
        bool translation_wait = false;
        if (frontend) {
            const Addr address = pc[tid]->instAddr() + fetchOffset[tid];
            if (frontend->instructionBytes->contains(address)) {
                note_data_stall(false);
                continue;
            }
            if (memReq[tid] &&
                memReq[tid]->getVaddr() == fetchBufferAlignPC(address)) {
                const auto pending = byteRequests.find(memReq[tid]);
                translation_wait = fetchStatus[tid] == ItlbWait &&
                    (pending == byteRequests.end() || !pending->second.translated);
                if (fetchStatus[tid] == IcacheWaitResponse)
                    waiting = memReq[tid];
            }
            if (!waiting) {
                for (const auto &[request, state] : byteRequests)
                    if (!state.cancelled &&
                        cpu->contextToThread(request->contextId()) == tid &&
                        request->getVaddr() == fetchBufferAlignPC(address)) {
                        if (!state.translated)
                            translation_wait = true;
                        else if (state.response)
                            waiting = request;
                        break;
                    }
            }
        } else if (fetchStatus[tid] == IcacheWaitResponse) {
            waiting = memReq[tid];
        } else if (fetchStatus[tid] == ItlbWait) {
            translation_wait = true;
        }
        if (translation_wait && now > lastIcacheAccounting) {
            fetchStats.demandTranslationWaitCycles += now - lastIcacheAccounting;
        }
        if (!waiting) {
            note_data_stall(false);
            continue;
        }
        const auto facts = waiting->getExtension<TaoTraceRubyResponseExtension>();
        if (!facts || !facts->hasL1MissTick) {
            note_data_stall(false);
            continue;
        }
        const uint64_t began = uint64_t(cpu->ticksToCycles(facts->firstL1MissTick));
        const uint64_t start = std::max(lastIcacheAccounting, began);
        if (now > start)
            cpu->icacheDataStats.STALLS += now - start;
        note_data_stall(now > start);
    }
    lastIcacheAccounting = now;
}

bool
Fetch::emitFrontendRecord(InstructionDeliveryQueue::Sent delivery)
{
    if (delivery.item) {
        toRename->deliveries.push_back(std::move(*delivery.item));
        wroteToTimeBuffer = true;
    }
    if (!delivery.record)
        return true;
    auto inst = std::move(*delivery.record).materialize(cpu);
    fatal_if(toRename->size >= MaxWidth, "IDQ output exceeds compiled width");
    toRename->insts[toRename->size++] = inst;
    ppFetch->notify(inst);
    inst->decodeTick = curTick() - inst->fetchTick;
    wroteToTimeBuffer = true;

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

void
Fetch::fetchFrontend(bool &status_change)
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
    if (noTargetBranch[tid]) return;
    if (uint64_t(cpu->curCycle()) < btbReadyCycle[tid]) return;
    if (microcodeControl[tid]) {
        ++fetchStats.microcodeControlWaitCycles;
        if (repStringKind(macroop[tid].get()) != RepStringKind::None)
            ++fetchStats.repControlWaitCycles;
        return;
    }
    if (checkStall(tid)) return;
    if (fetchStatus[tid] == IcacheAccessComplete) {
        fetchStatus[tid] = Running;
        status_change = true;
    }
    const bool fetching_successor = byteLookahead[tid] &&
        (fetchStatus[tid] == ItlbWait ||
         fetchStatus[tid] == IcacheWaitResponse ||
         fetchStatus[tid] == IcacheWaitRetry);
    if (fetchStatus[tid] != Running && !fetching_successor) return;

    if (decoupledFrontEnd && !ftq->isHeadReady(tid)) {
        if (!fetching_successor)
            ftqReady(tid, status_change);
        fetchStats.status[FtqWait]++;
        return;
    }

    auto *dec = dynamic_cast<X86ISA::Decoder *>(decoder[tid]);
    assert(dec);
    if (frontend->context(cpu->tcBase(tid)->readMiscRegNoEffect(X86ISA::misc_reg::Cr3),
                          dec->frontendContext())) {
        revokeDemandRequest(tid);
        discardByteLookahead(tid);
        if (!macroop[tid] && (decodedBoundary[tid] || codeDecodeInProgress[tid]))
            discardDecodedBoundary(tid);
        if (fetchStatus[tid] == ItlbWait || fetchStatus[tid] == IcacheWaitResponse ||
            fetchStatus[tid] == IcacheWaitRetry)
            fetchStatus[tid] = Running;
        bac->invalidateAllCodeSnapshots();
    }
    PCStateBase &at = *pc[tid];
    FetchTargetPtr curFT = decoupledFrontEnd ? ftq->readHead(tid) : nullptr;
    auto reportTargetBoundary = [&](const char *reason) {
        static unsigned remaining = 24;
        if (remaining && cpu->tmaStats.slots.value() > 0 && cpu->inUserMode(tid)) {
            --remaining;
            inform("Frontend target boundary %s: PC=%s target=%s history=%i",
                   reason, at, curFT ? curFT->toString() : "none",
                   curFT && curFT->bpuHistory != nullptr);
        }
    };
    if (curFT && !curFT->inRange(at.instAddr())) {
        reportTargetBoundary("entry");
        bacResteer(at, tid);
        return;
    }
    Addr offset = fetchOffset[tid];
    StaticInstPtr current_macro = macroop[tid];
    bool in_rom = isRomMicroPC(at.microPC());
    if (checkInterrupt(at.instAddr()) && !delayedCommit[tid]) return;

    const uint64_t cycle = uint64_t(cpu->curCycle());
    if (decodedBoundary[tid] && cycle < boundaryReadyCycle[tid]) {
        ++cpu->decodeStats.LCP;
        return;
    }
    auto pendingTemplateWrite = [&](const FrontendTemplate *value) {
        if (!value) return false;
        const auto count = value->physicalBlocks.size();
        for (size_t i = 0; i < count; ++i) {
            // Invalidation can destroy value, so return immediately on a hit.
            const Addr block = value->physicalBlocks[i];
            if (pendingCodeWrite(tid, block)) return true;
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
    if (!current_macro && !in_rom && !decodedBoundary[tid]) {
        cached = lookupValidated();
        if (fetchStatus[tid] != Running && !fetching_successor) return;
        if (pendingTemplateWrite(cached)) return;
    }
    const bool ms_body = current_macro && current_macro->usesMicrocodeService() &&
        at.microPC() >= current_macro->microcodePrefixOps();
    FrontendSource source = in_rom || ms_body ? FrontendSource::Microcode :
        current_macro ? expansionSource :
        decodedBoundary[tid] ? boundarySource[tid] :
        (cached ? FrontendSource::Dsb : FrontendSource::Mite);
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
    const bool source_accepts = frontend->canAccept(source);
    const bool decode_only = !source_accepts && source == FrontendSource::Mite &&
        !current_macro && !in_rom && !decodedBoundary[tid] &&
        pendingMemoryExpansion.empty();
    const auto fusion_root = decodedBoundary[tid] ? decodedBoundary[tid] :
        cached ? cached->macroop : StaticInstPtr{};
    const bool fusion_probe = !source_accepts && !current_macro && !in_rom &&
        pendingMemoryExpansion.empty() && fusion_root &&
        frontend->canAcceptFusionFollower(source, fusion_root, at, tid,
                                           cpu->nextInstSeq(), cycle);
    if (!source_accepts && !decode_only && !fusion_probe) {
        // A retained macroop already owns its instruction bytes. In
        // particular, a squash-after may resume it after changing privilege;
        // refetching its old instruction address can inject a spurious
        // Execute fault into the middle of the macroop.
        if (source == FrontendSource::Mite && !current_macro && !memReq[tid] &&
            !frontend->instructionBytes->contains(at.instAddr()))
            fetchCacheLine(at.instAddr(), tid, at.instAddr());
        return;
    }
    unsigned limit = source_accepts ? frontend->sourceService(source)->freeBatchSlots() : 0;
    bool fusion_only = false;
    unsigned instruction_limit = frontend->sourceService(source)->maxInstructions();
    unsigned accepted_instructions = pendingMemoryExpansion.empty() ? 0 : 1;
    unsigned consumed_targets = 0;
    unsigned consumed_taken = 0;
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
            initialDemand(*op).frontendUnits;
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

    // Bound host work even if one instruction contains portless microcode.
    // Physical batch credits use the source's slots.
    while (records.size() < 4 * MaxWidth && !stop) {
        const bool was_in_rom = in_rom;
        if (decoupledFrontEnd && !curFT) {
            if (consumed_targets >= maxFTPerCycle ||
                consumed_taken >= (source == FrontendSource::Dsb ?
                    maxDsbTakenPerCycle : maxTakenPredPerCycle) ||
                !ftq->isHeadReady(tid))
                break;
            curFT = ftq->readHead(tid);
            if (!curFT->inRange(at.instAddr())) {
                reportTargetBoundary("next");
                bacResteer(at, tid);
                break;
            }
        }
        if (curFT && curFT->isExitBranch(at.instAddr()) &&
            !curFT->exitReady(cycle))
            break;
        StaticInstPtr op;
        if (!current_macro && !in_rom) {
            if (accepted_instructions >= instruction_limit) break;
            if (source == FrontendSource::Mite && accepted_instructions &&
                !decodedBoundary[tid] && !codeDecodeInProgress[tid]) {
                // A preparation batch is not a decoded-cache miss region.
                // Hand a resident successor back to DSB rather than decode
                // and refill it, which would evict its packed neighbours.
                cached = lookupValidated();
                if (cached || (fetchStatus[tid] != Running &&
                               !fetching_successor))
                    break;
            }
            StaticInstPtr root;
            if (decodedBoundary[tid]) {
                root = std::move(decodedBoundary[tid]);
            } else if (source == FrontendSource::Dsb) {
                if (!cached) cached = lookupValidated();
                if (!cached) break;
                if (pendingTemplateWrite(cached)) break;
                panic_if(cached->physicalBlocks.size() > decodedCodeBlocks[tid].size(),
                         "Template spans too many physical code blocks");
                decodedCodeBlockCount[tid] = cached->physicalBlocks.size();
                std::copy(cached->physicalBlocks.begin(), cached->physicalBlocks.end(),
                          decodedCodeBlocks[tid].begin());
                codeDecodeInProgress[tid] = false;
                root = cached->macroop;
                auto &xpc = at.as<X86ISA::PCState>();
                xpc.size(cached->bytes);
                const auto *x86 = dynamic_cast<const X86ISA::X86StaticInst *>(root.get());
                panic_if(!x86 || !x86->machInst.decoded ||
                         x86->machInst.decoded->length != cached->bytes,
                         "DSB template has no matching decoded byte witness");
                xpc.functionalBytes(x86->machInst.decoded->bytes,
                                    x86->machInst.decoded->length,
                                    cached->identity.decoderContext);
                if (cpu->instructionTranslationObservation)
                    xpc.instructionTranslation(frontend->instructionTranslation(at.instAddr(),cached->bytes));
                xpc.npc(xpc.pc() + cached->bytes);
                offset = 0;
                dec->reset();
                cached = nullptr;
            } else {
                std::set<Addr> checkedCodeWrites;
                while (!dec->instReady()) {
                    const Addr address = (at.instAddr() + offset) & dec->pcMask();
                    const Addr chunk = address & ~Addr(instSize - 1);
                    Addr physical = 0;
                    bool reusable = false;
                    const auto result = frontend->instructionBytes->copyChunk(
                        chunk, instSize, cycle,
                        [this, tid, &checkedCodeWrites](Addr address) {
                            const Addr block = address & ~(cacheBlkSize - 1);
                            if (checkedCodeWrites.count(block)) return false;
                            if (pendingCodeWrite(tid, block)) return true;
                            checkedCodeWrites.insert(block);
                            return false;
                        },
                        dec->moreBytesPtr(), physical, reusable);
                    if (result == InstructionBytes::ChunkResult::Missing) {
                        fetchCacheLine(address, tid, at.instAddr());
                        break;
                    }
                    if (result == InstructionBytes::ChunkResult::Invalidated) {
                        dec->reset();
                        offset = 0;
                        clearCodeDecode(tid);
                        expansionTemplate.reset();
                        break;
                    }
                    if (result != InstructionBytes::ChunkResult::Served)
                        break;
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
                        dec->observeInstructionChunk(frontend->instructionBytes->instructionTranslation(chunk,instSize),
                            cpu->tcBase(tid)->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) & ~uint64_t(0xfff));
                    dec->moreBytes(at, address);
                    if (dec->needMoreBytes()) offset += instSize;
                }
                if (!dec->instReady()) break;
                root = dec->decode(at);
                ++fetchStats.decodedBoundaries;
                codeDecodeInProgress[tid] = false;
                if (decodeCanReuse) {
                    std::vector<Addr> blocks;
                    const unsigned bytes = at.as<X86ISA::PCState>().size();
                    if (frontend->physicalBlocks(at.instAddr(), bytes, blocks)) {
                        expansionTemplate = FrontendTemplate{
                            frontend->identity(at.instAddr()), root, {},
                            bytes, std::move(blocks), 0};
                        expansionFirstSequence = 0;
                    }
                }
                decodeCanReuse = true;
                if (root->hasLengthChangingPrefix()) {
                    // Every qualified encoding in a traversed 16-byte block
                    // consumes its own ILD service. The retained decoded root
                    // prevents retries from charging this occurrence again.
                    holdBoundary(std::move(root), source, cycle + 3);
                    ++cpu->decodeStats.LCP;
                    break;
                }
            }
            const bool fusion_candidate = !source_accepts &&
                frontend->canAcceptFusionFollower(source, root, at, tid,
                                                   cpu->nextInstSeq(), cycle);
            if (!source_accepts && !fusion_candidate) {
                // Bytes can establish a boundary under MITE backpressure.
                // Acceptance still owns expansion, prediction and delivery.
                holdBoundary(std::move(root), source, cycle);
                ++fetchStats.boundariesWaitingForMite;
                cpu->activityThisCycle();
                break;
            }
            fusion_only = fusion_candidate;
            if(auto* observer=cpu->archObservers[tid])
                if(!at.as<X86ISA::PCState>().functionalMacroOrigin().valid())
                at.as<X86ISA::PCState>().functionalMacroOrigin(observer->newMacroOrigin());
            const bool microcoded = root->usesMicrocodeService();
            if (microcoded && !root->microcodePrefixOps() &&
                source != FrontendSource::Microcode) {
                if (!records.empty() ||
                    !frontend->canAccept(FrontendSource::Microcode)) {
                    holdBoundary(std::move(root), FrontendSource::Microcode, cycle);
                    break;
                }
                source = FrontendSource::Microcode;
                limit = std::min(frontend->ms->freeBatchSlots(),
                                 frontend->ms->extractionWidth());
                instruction_limit = frontend->ms->maxInstructions();
            }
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
            if (slots + (fusion_only ? 0 : sourceSlots(first, parent, upc)) > limit &&
                (!limit || slots)) {
                holdBoundary(std::move(root), source, cycle);
                if (source == FrontendSource::Mite)
                    ++fetchStats.boundariesWaitingForMite;
                break;
            }
            ++accepted_instructions;
            ++cpu->fetchStats[tid]->numInsts;
            expansionSource = source;
            if (root->isMacroop()) current_macro = root;
            else { op = root; offset = 0; }
        }

        if (current_macro && current_macro->usesMicrocodeService() &&
            at.microPC() >= current_macro->microcodePrefixOps() &&
            source != FrontendSource::Microcode)
            break;

        auto allocation = instructionMemberGroup(
            current_macro.get(), at.microPC(), false);
        auto delivery = instructionMemberGroup(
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
        if (!op) break;
        unsigned record_slots = fusion_only ? 0 :
            sourceSlots(op, current_macro, at.microPC());
        if (slots + record_slots > limit &&
            (!limit || (!deliveryGroup && !records.empty())))
            break;

        auto record = std::make_unique<FrontendRecord>(cpu, tid, op, current_macro,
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
        if (cpu->markerBranchObservation && op->isCondCtrl()) {
            record->originalBranchPredPC.reset(record->predictedPC->clone());
            record->originalBranchPredTaken = record->prediction.taken;
        }
        const bool target_exit = curFT && curFT->isExitInst(at.instAddr()) &&
            (!op->isMicroop() || op->isLastMicroop());
        const bool chain_dsb_target = decoupledFrontEnd &&
            source == FrontendSource::Dsb && maxDsbTakenPerCycle > 1 &&
            target_exit && supplied_target && record->prediction.taken &&
            !op->isMicrocodeControl();
        if (target_exit && curFT->isExitBranch(at.instAddr()) && !op->isControl())
            bac->discardNonBranchTarget(tid, at.instAddr());
        stop = at.branching() || record->prediction.taken;
        // Conditional internal branches use static fall-through prediction.
        // Wrong-path records use normal ROB/LSQ squash before any retirement.
        if (record->prediction.taken && target_delay > Cycles(0) && !supplied_target)
            btbReadyCycle[tid] = cycle + uint64_t(target_delay) + 1;
        if (op->isControl()) ++cpu->fetchStats[tid]->numBranches;
        if (stop) ++fetchStats.predictedBranches;
        delayedCommit[tid] = op->isDelayedCommit();
        const bool finished = op->isLastMicroop() ||
            at.instAddr() != record->predictedPC->instAddr();
        if (finished && curFT) {
            const unsigned bytes = record->pc->as<X86ISA::PCState>().size();
            curFT->consumed(record->pc->instAddr() + std::max(bytes, 1u) - 1);
        }
        if (finished && expansionTemplate)
            expansionTemplate->endsEntry = record->prediction.taken || op->isUncondCtrl();
        if (source == FrontendSource::Mite && expansionTemplate && !in_rom)
            expansionTemplate->operations.push_back(op);
        if (in_rom) expansionTemplate.reset();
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
            if (record->prediction.taken) ++consumed_taken;
            if (!ftq->popHead(tid)) {
                reportTargetBoundary("history");
                bacResteer(at, tid);
                stop = true;
            } else if (chain_dsb_target) {
                // Continue only through a validated DSB template and an
                // already supplied target. The next loop iteration checks
                // FTQ readiness, target budget, identity, and source capacity.
                stop = false;
            }
            curFT = nullptr;
        }
        if (record->prediction.requiresResteer && !record->prediction.noTargetTaken) {
            bacResteer(at, tid);
            curFT = nullptr;
            stop = true;
        }
        const auto single = [](const StaticInstPtr &inst) {
            return !inst->isMicroop() || (inst->isFirstMicroop() && inst->isLastMicroop());
        };
        if (source != FrontendSource::Microcode && single(op) && !records.empty()) {
            auto &previous = records.back();
            const bool producer_ready = single(previous->instruction) ||
                (previous->allocationGroup && previous->allocationGroup->end == previous->sequence);
            if (producer_ready &&
                (!previous->allocationGroup || !previous->allocationGroup->branch) &&
                FrontendCoordinator::fusionEligibleProducer(*previous->instruction) &&
                previous->addressSpace == record->addressSpace &&
                previous->fromUser == record->fromUser &&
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
            status_change = true;
            stop = true;
        }
    }
    if (consumed_taken > 1) ++fetchStats.multiTakenBatches;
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
        wroteToTimeBuffer = true;
    }
    frontendBatchPending = false;
    fetchStats.status[Running]++;
}

bool
Fetch::byteRequestPending(Addr address, ThreadID tid) const
{
    const Addr block = fetchBufferAlignPC(address);
    for (const auto &[request, state] : byteRequests)
        if (!state.cancelled &&
            cpu->contextToThread(request->contextId()) == tid &&
            request->getVaddr() == block)
            return true;
    return false;
}

void
Fetch::discardByteLookahead(ThreadID tid)
{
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
        } else if (it->second.response) {
            // An accepted packet must remain owned until its response arrives.
            it->second.cancelled = true;
            ++it;
        } else {
            it = byteRequests.erase(it);
        }
    }
}

void
Fetch::revokeDemandRequest(ThreadID tid)
{
    if (!memReq[tid]) return;
    if (frontend && demandAccepted[tid]) {
        ByteRequest state{requestEpoch[tid], nextByteRequestOrder++};
        state.response = true;
        state.cancelled = true;
        byteRequests.emplace(memReq[tid], state);
    }
    memReq[tid] = nullptr;
    demandAccepted[tid] = false;
}

bool
Fetch::startByteLookahead(Addr address, ThreadID tid)
{
    const uint64_t cycle = uint64_t(cpu->curCycle());
    const Addr block = fetchBufferAlignPC(address);
    const unsigned demand_outside = memReq[tid] &&
        !byteRequests.count(memReq[tid]) ? 1 : 0;
    const unsigned used = byteRequests.size() + demand_outside;
    const unsigned limit = frontend->instructionBytes->requestDepth -
        (memReq[tid] ? 0 : 1);
    if (checkInterrupt(address) || checkStall(tid) ||
        lastByteIssue == cycle ||
        used >= limit ||
        frontend->instructionBytes->contains(address) ||
        byteRequestPending(address, tid) ||
        (memReq[tid] && memReq[tid]->getVaddr() == block) ||
        frontend->dsb->candidate(frontend->identity(address), cycle))
        return false;
    auto request = std::make_shared<Request>(
        block, fetchBufferSize, Request::INST_FETCH, cpu->instRequestorId(),
        address, cpu->thread[tid]->contextId());
    request->taskId(cpu->taskId());
    byteRequests.emplace(request, ByteRequest{frontend->translationEpoch(),
                                               nextByteRequestOrder++});
    lastByteIssue = cycle;
    TaoTraceFrontendRegistry::noteRequestStart(
        request, cpu->inUserMode(tid), false, false, uint64_t(curTick()));
    startInstructionTranslation(request, tid, true);
    return true;
}

void
Fetch::fetchPredictedBytes(ThreadID tid, FetchTargetPtr target)
{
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

void
Fetch::finishByteTranslation(const Fault &fault, const RequestPtr &request)
{
    const ThreadID tid = cpu->contextToThread(request->contextId());
    const auto state = byteRequests.at(request);
    if (state.demand && fault != NoFault) {
        byteRequests.erase(request);
        finishTranslation(fault, request);
        return;
    }
    TaoTraceFrontendRegistry::noteTranslationComplete(request);
    const bool bad_address = fault == NoFault &&
        !cpu->system->isMemAddr(request->getPaddr());
    if (fault != NoFault || state.epoch != frontend->translationEpoch() ||
        bad_address ||
        pendingCodeWrite(tid, request->getPaddr())) {
        // Speculative translation faults are reproduced by the demand path.
        TaoTraceFrontendRegistry::noteTerminal(request,
            fault != NoFault ? TaoTraceFrontendRegistry::Terminal::TranslationFault :
            state.demand && bad_address ? TaoTraceFrontendRegistry::Terminal::NoGoodAddress :
                               TaoTraceFrontendRegistry::Terminal::TranslationSquash,
            uint64_t(curTick()));
        byteRequests.erase(request);
        if (state.demand) {
            memReq[tid] = nullptr;
            fetchStatus[tid] = bad_address ? NoGoodAddr : Running;
            cpu->wakeCPU();
            switchToActive();
        }
        return;
    }
    std::optional<fastsim::fst::TranslationFragment> translation;
    if (cpu->instructionTranslationObservation) {
        const auto extension = request->getExtension<FunctionalTranslationExtension>();
        if (extension) translation = extension->fragment;
    }
    frontend->translated(request->getVaddr(), request->getPaddr(),
                         std::move(translation));
    byteRequests.at(request).translated = true;
    cpu->wakeCPU();
    switchToActive();
}

void
Fetch::sendReadyByteRequests()
{
    while (!cacheBlocked) {
        auto selected = byteRequests.end();
        for (auto it = byteRequests.begin(); it != byteRequests.end(); ++it) {
            const auto &state = it->second;
            if (!state.translated || state.response || state.cancelled) continue;
            if (selected == byteRequests.end() ||
                (state.demand && !selected->second.demand) ||
                (state.demand == selected->second.demand &&
                 state.order < selected->second.order))
                selected = it;
        }
        if (selected == byteRequests.end()) return;
        const auto request = selected->first;
        const auto state = selected->second;
        const ThreadID tid = cpu->contextToThread(request->contextId());
        const auto validity = request->getExtension<InstructionCodeValidity>();
        if (state.epoch != frontend->translationEpoch() ||
            (validity && validity->stale) || pendingCodeWrite(tid, request->getPaddr())) {
            TaoTraceFrontendRegistry::noteTerminal(request,
                TaoTraceFrontendRegistry::Terminal::TranslationSquash,
                uint64_t(curTick()));
            byteRequests.erase(selected);
            if (state.demand) {
                memReq[tid] = nullptr;
                fetchStatus[tid] = Running;
            }
            continue;
        }
        auto *packet = new Packet(request, MemCmd::ReadReq);
        packet->dataDynamic(new uint8_t[fetchBufferSize]);
        ++fetchStats.cacheLines;
        const bool accepted = icachePort.sendTimingReq(packet);
        TaoTraceFrontendRegistry::noteSendAttempt(request, accepted);
        if (accepted) {
            if (state.demand) {
                byteRequests.erase(selected);
                fetchStatus[tid] = IcacheWaitResponse;
                demandAccepted[tid] = true;
                lastIcacheStall[tid] = curTick();
            } else {
                selected->second.response = true;
            }
            ppFetchRequestSent->notify(request);
        } else {
            assert(!retryPkt);
            retryPkt = packet;
            retryTid = tid;
            cacheBlocked = true;
            if (state.demand) {
                byteRequests.erase(selected);
                fetchStatus[tid] = IcacheWaitRetry;
            }
        }
    }
}

bool
Fetch::completeByteLookahead(PacketPtr packet)
{
    const auto it = byteRequests.find(packet->req);
    if (it == byteRequests.end()) return false;
    const ThreadID tid = cpu->contextToThread(packet->req->contextId());
    const auto validity = packet->req->getExtension<InstructionCodeValidity>();
    const bool valid = !it->second.cancelled &&
        it->second.epoch == frontend->translationEpoch() &&
        !(validity && validity->stale) &&
        !pendingCodeWrite(tid, packet->req->getPaddr());
    if (valid) {
        std::optional<fastsim::fst::TranslationFragment> translation;
        if (cpu->instructionTranslationObservation) {
            const auto extension = packet->req->getExtension<FunctionalTranslationExtension>();
            if (extension) translation = extension->fragment;
        }
        frontend->instructionBytes->complete(packet->req->getVaddr(),
            packet->req->getPaddr(), packet->getConstPtr<uint8_t>(),
            fetchBufferSize, uint64_t(cpu->curCycle()),
            !packet->req->isUncacheable(), std::move(translation));
        packet->req->setAccessLatency();
        cpu->ppInstAccessComplete->notify(packet);
    }
    TaoTraceFrontendRegistry::noteTerminal(packet->req,
        valid ? TaoTraceFrontendRegistry::Terminal::Response :
                TaoTraceFrontendRegistry::Terminal::SquashedResponse,
        uint64_t(curTick()));
    byteRequests.erase(it);
    delete packet;
    cpu->wakeCPU();
    switchToActive();
    return true;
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
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        revoke(memReq[tid]);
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
        revokeDemandRequest(tid);
        discardByteLookahead(tid);
        if (fetchStatus[tid] == ItlbWait || fetchStatus[tid] == IcacheWaitResponse ||
            fetchStatus[tid] == IcacheWaitRetry)
            fetchStatus[tid] = Running;
    }
    if (bac) bac->invalidateAllCodeSnapshots();
    frontend->invalidateTranslations();
    expansionTemplate.reset();
    decodeCanReuse = false;
    cpu->wakeFrontend();
}

void
Fetch::IcachePort::recvTimingSnoopReq(PacketPtr pkt)
{
    if (pkt->isInvalidate()) fetch->invalidateCode(pkt->getAddr());
}
}
