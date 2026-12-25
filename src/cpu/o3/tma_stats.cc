// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/cpu.hh"

#include <algorithm>
#include <string_view>

#include "arch/generic/isa.hh"
#include "arch/x86/insts/static_inst.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "base/intmath.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/o3/frontend_record.hh"
#include "cpu/o3/lsq.hh"
#include "cpu/o3/rob.hh"
#include "cpu/o3/probe/perf_retirement.hh"
#include "mem/locked_prepare.hh"
#include "mem/taotrace_response.hh"
#include "mem/functional_translation.hh"

namespace gem5::o3
{

CPU::MachineClearStats::MachineClearStats(CPU *cpu)
    : statistics::Group(cpu, "MACHINE_CLEARS"),
      ADD_STAT(COUNT, statistics::units::Count::get(),
               "Accepted non-branch reexecution clears, not raw violations"),
      ADD_STAT(MEMORY_ORDERING, statistics::units::Count::get(),
               "Accepted ordinary store/load ordering clears"),
      ADD_STAT(snoop, statistics::units::Count::get(),
               "Accepted snoop/load-order reexecution clears"),
      ADD_STAT(code, statistics::units::Count::get(),
               "Accepted stale-code reexecution clears"),
      ADD_STAT(other, statistics::units::Count::get(),
               "Accepted remaining reexecution clears"),
      ADD_STAT(orderingCandidates, statistics::units::Count::get(),
               "Ordinary ordering and snoop candidates; hardware membership unverified")
{}

CPU::RecoveryStats::RecoveryStats(CPU *cpu)
    : statistics::Group(cpu, "INT_MISC"), owner(cpu),
      ADD_STAT(RECOVERY_CYCLES, statistics::units::Cycle::get(),
               "Allocator-squashing cycles within accepted clear episodes"),
      ADD_STAT(CLEAR_RESTEER_CYCLES, statistics::units::Cycle::get(),
               "Allocator recovery end to first eligible new-path IEW delivery"),
      ADD_STAT(CLEARS_COUNT, statistics::units::Count::get(),
               "Rising edges of the qualified allocator recovery signal"),
      ADD_STAT(UNKNOWN_BRANCH_CYCLES, statistics::units::Cycle::get(),
               "Pending accepted untracked-branch resteer cycles"),
      ADD_STAT(superseded, statistics::units::Count::get(),
               "Accepted clears superseding a still-pending episode"),
      ADD_STAT(accepted, statistics::units::Count::get(),
               "Accepted redirects including frontend and microcode"),
      ADD_STAT(acceptedBranch, statistics::units::Count::get(),
               "Accepted backend branch redirects"),
      ADD_STAT(acceptedUnknown, statistics::units::Count::get(),
               "Accepted unknown branch redirects"),
      ADD_STAT(resteerToAllocation, statistics::units::Cycle::get(),
               "Released allocator to first new-path allocation"),
      ADD_STAT(firstAllocations, statistics::units::Count::get(),
               "New-path allocation endpoints reached"),
      ADD_STAT(firstDeliveries, statistics::units::Count::get(),
               "New-path IEW delivery endpoints reached"),
      ADD_STAT(deliverySuperseded, statistics::units::Count::get(),
               "Redirects replacing an outstanding IEW endpoint"),
      ADD_STAT(resteerToIssue, statistics::units::Cycle::get(),
               "Released allocator to first new-path IQ grant"),
      ADD_STAT(firstIssues, statistics::units::Count::get(),
               "New-path IQ endpoints reached"),
      ADD_STAT(issueSuperseded, statistics::units::Count::get(),
               "Redirects replacing an outstanding IQ endpoint")
{}

void
CPU::RecoveryStats::account()
{
    const uint64_t now = uint64_t(owner->curCycle());
    const uint64_t elapsed = now - lastCycle;
    for (ThreadID tid = 0; tid < owner->numThreads; ++tid) {
        const auto &episode = episodes[tid];
        if (!elapsed) continue;
        const bool running = owner->unhaltedClockStats.running[tid];
        const bool eligible = episode.cause != RecoveryCause::Microcode &&
            episode.cause != RecoveryCause::UnknownBranch &&
            episode.cause != RecoveryCause::FrontendBranch;
        const bool clear = running && eligible &&
            episode.phase == Phase::Recovering && episode.allocatorStalled;
        if (clear && !lastClearSignal[tid]) ++CLEARS_COUNT;
        lastClearSignal[tid] = clear;
        if (!running) continue;
        if (clear) RECOVERY_CYCLES += elapsed;
        if (episode.phase == Phase::Resteering &&
            episode.cause != RecoveryCause::UnknownBranch &&
            episode.cause != RecoveryCause::Microcode)
            resteerToAllocation += elapsed;
        if (deliveryFloor[tid]) CLEAR_RESTEER_CYCLES += elapsed;
        if (issueFloor[tid]) resteerToIssue += elapsed;
        if (episode.phase != Phase::Idle &&
            episode.cause == RecoveryCause::UnknownBranch)
            UNKNOWN_BRANCH_CYCLES += elapsed;
    }
    lastCycle = now;
}

bool
CPU::RecoveryStats::pending(ThreadID tid) const
{
    return episodes.at(tid).phase != Phase::Idle;
}

bool
CPU::RecoveryStats::branchRecovery(ThreadID tid) const
{
    const auto cause = episodes.at(tid).cause;
    return pending(tid) && (cause == RecoveryCause::Branch ||
        cause == RecoveryCause::FrontendBranch ||
        cause == RecoveryCause::UnknownBranch);
}

bool
CPU::RecoveryStats::tmaBranchRecovery(ThreadID tid) const
{
    const auto &episode = episodes.at(tid);
    return pending(tid) && episode.cause == RecoveryCause::Branch &&
        episode.confirmedBranchMispredict;
}

bool
CPU::RecoveryStats::tmaSpeculationRecovery(ThreadID tid) const
{
    if (!pending(tid)) return false;
    const auto cause = episodes.at(tid).cause;
    if (cause == RecoveryCause::Branch) return tmaBranchRecovery(tid);
    return cause != RecoveryCause::FrontendBranch &&
        cause != RecoveryCause::UnknownBranch &&
        cause != RecoveryCause::Microcode;
}

void
CPU::RecoveryStats::accept(ThreadID tid, InstSeqNum sequence,
                           RecoveryCause cause, bool confirmed_branch_mispredict)
{
    if (cause == RecoveryCause::None) return;
    account();
    ++accepted;
    if (cause == RecoveryCause::Branch) ++acceptedBranch;
    if (cause == RecoveryCause::UnknownBranch) ++acceptedUnknown;
    if (deliveryFloor[tid]) ++deliverySuperseded;
    deliveryFloor[tid] = 0;
    if (issueFloor[tid]) ++issueSuperseded;
    issueFloor[tid] = 0;
    if (pending(tid)) ++superseded;
    episodes.at(tid) = Episode{};
    auto &episode = episodes.at(tid);
    episode.cause = cause;
    episode.confirmedBranchMispredict = confirmed_branch_mispredict;
    episode.sequence = sequence;
    episode.phase = (cause == RecoveryCause::FrontendBranch ||
                     cause == RecoveryCause::UnknownBranch) ?
                        Phase::Resteering : Phase::Recovering;
    if (cause == RecoveryCause::FrontendBranch)
        deliveryFloor[tid] = issueFloor[tid] = episode.restartSequence;
    if (cause == RecoveryCause::UnknownBranch) ++owner->baClearStats.ANY;
    if (cause == RecoveryCause::Microcode) return;
    if (branchRecovery(tid)) return;
    auto &stats = owner->machineClearStats;
    ++stats.COUNT;
    switch (cause) {
      case RecoveryCause::MemoryOrdering:
        ++stats.MEMORY_ORDERING;
        ++stats.orderingCandidates;
        break;
      case RecoveryCause::Snoop:
        ++stats.snoop;
        ++stats.orderingCandidates;
        break;
      case RecoveryCause::Code: ++stats.code; break;
      default: ++stats.other; break;
    }
}

void
CPU::RecoveryStats::allocatorState(ThreadID tid, bool squashing)
{
    account();
    auto &episode = episodes.at(tid);
    episode.allocatorStalled = squashing;
    if (!pending(tid)) return;
    if (squashing) episode.sawAllocatorSquash = true;
    else if (episode.sawAllocatorSquash && episode.phase == Phase::Recovering) {
        episode.phase = Phase::Resteering;
        if (episode.cause != RecoveryCause::Microcode)
            deliveryFloor[tid] = issueFloor[tid] = episode.restartSequence;
    }
}

void
CPU::RecoveryStats::restarted(ThreadID tid)
{
    account();
    if (pending(tid)) {
        episodes.at(tid).restartSequence = owner->globalSeqNum;
        if (deliveryFloor[tid]) deliveryFloor[tid] = owner->globalSeqNum;
        if (issueFloor[tid]) issueFloor[tid] = owner->globalSeqNum;
    }
}

void
CPU::RecoveryStats::allocated(const DynInstPtr &inst)
{
    if (!inst->allocationSlots() || inst->isSquashed()) return;
    account();
    auto &episode = episodes.at(inst->threadNumber);
    if (pending(inst->threadNumber) &&
        inst->seqNum >= episode.restartSequence) {
        // An allocation can be granted on the very edge of release,
        // before Rename reports that edge to allocatorState().
        if (episode.cause != RecoveryCause::UnknownBranch &&
            episode.cause != RecoveryCause::Microcode) {
            ++firstAllocations;
            deliveryFloor[inst->threadNumber] = episode.restartSequence;
            issueFloor[inst->threadNumber] = episode.restartSequence;
        }
        episode = Episode{};
    }
}

void
CPU::RecoveryStats::delivered(const DynInstPtr &inst)
{
    auto &floor = deliveryFloor.at(inst->threadNumber);
    if (!floor || inst->seqNum < floor || inst->isSquashed()) return;
    account();
    ++firstDeliveries;
    floor = 0;
}

void
CPU::RecoveryStats::issued(const DynInstPtr &inst)
{
    auto &floor = issueFloor.at(inst->threadNumber);
    if (!floor || inst->seqNum < floor || inst->isSquashed()) return;
    account();
    ++firstIssues;
    floor = 0;
}

void
CPU::RecoveryStats::preDumpStats()
{
    account();
    statistics::Group::preDumpStats();
}

void
CPU::RecoveryStats::resetStats()
{
    account();
    statistics::Group::resetStats();
}

CPU::MoveEliminationStats::MoveEliminationStats(CPU *cpu)
    : statistics::Group(cpu, "moveElimination"),
      ADD_STAT(accepted, statistics::units::Count::get(), "Full-width GPR and XMM moves renamed as physical-register aliases"),
      ADD_STAT(retired, statistics::units::Count::get(), "Retired move aliases; allocation and ROB slots retained")
{}

CPU::MemoryInstRetiredStats::MemoryInstRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "MEM_INST_RETIRED"),
      ADD_STAT(ALL_LOADS, statistics::units::Count::get(), "Retired architectural instructions containing a memory load, including software prefetch; port IO excluded"),
      ADD_STAT(ALL_STORES, statistics::units::Count::get(), "Retired architectural instructions containing a memory store; port IO and prefetch excluded"),
      ADD_STAT(softwarePrefetch, statistics::units::Count::get(),
               "Retired architectural software prefetch instructions"),
      ADD_STAT(readModifyWrite, statistics::units::Count::get(),
               "Retired instructions containing both read and write"),
      ADD_STAT(ANY, statistics::units::Count::get(), "Candidate union of retired architectural load and store instructions"),
      ADD_STAT(SPLIT_LOADS, statistics::units::Count::get(), "Retired load instructions with an effective access spanning cache lines"),
      ADD_STAT(SPLIT_STORES, statistics::units::Count::get(), "Retired store instructions with an effective access spanning cache lines"),
      ADD_STAT(LOCK_LOADS, statistics::units::Count::get(), "Retired locked load instructions including implicit memory XCHG"),
      ADD_STAT(modelMxcsrStores, statistics::units::Count::get(),
               "Retired architectural STMXCSR stores"),
      ADD_STAT(STLB_MISS_LOADS, statistics::units::Count::get(),
               "Retired load instructions starting a data page walk"),
      ADD_STAT(STLB_MISS_STORES, statistics::units::Count::get(),
               "Retired store instructions starting a data page walk"),
      ADD_STAT(stlbLookupMissLoads, statistics::units::Count::get(),
               "Retired load instructions missing STLB, including joins"),
      ADD_STAT(stlbLookupMissStores, statistics::units::Count::get(),
               "Retired store instructions missing STLB, including joins"),
      ADD_STAT(stlbWalkFollowerLoads, statistics::units::Count::get(), "Retired load instructions with at least one coalesced walker follower fragment; overlaps leader"),
      ADD_STAT(stlbWalkBothLoads, statistics::units::Count::get(), "Retired load instructions with both walker leader and follower observations"),
      ADD_STAT(stlbWalkFollowerStores, statistics::units::Count::get(), "Retired store instructions with at least one coalesced walker follower fragment; overlaps leader"),
      ADD_STAT(stlbWalkBothStores, statistics::units::Count::get(), "Retired store instructions with both walker leader and follower observations"),
      ADD_STAT(ALL_STORES_USER, statistics::units::Count::get(), "Model retired store instructions whose store members retired at CPL 3"),
      ADD_STAT(ALL_STORES_NONUSER, statistics::units::Count::get(), "Model retired store instructions whose store members retired outside CPL 3"),
      ADD_STAT(ALL_STORES_MIXED, statistics::units::Count::get(), "Model retired store instructions with store members spanning CPL classes")
{}

CPU::MemoryLoadL3HitRetiredStats::MemoryLoadL3HitRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "MEM_LOAD_L3_HIT_RETIRED"),
      ADD_STAT(XSNP_FWD, statistics::units::Count::get(),
               "8457C stepping 8: retired ordinary loads with direct clean or dirty peer data"),
      ADD_STAT(XSNP_NONE, statistics::units::Count::get(),
               "Proxy: retired loads with an LLC data hit and no clean owner reply"),
      ADD_STAT(XSNP_NO_FWD, statistics::units::Count::get(),
               "Proxy: retired loads supplied by home after a clean owner reply"),
      ADD_STAT(XSNP_FWD_GAP, statistics::units::Count::get(),
               "Retired ordinary loads with unresolved direct peer membership"),
      ADD_STAT(XSNP_NONE_GAP, statistics::units::Count::get(),
               "Retired ordinary loads with unresolved unsnooped LLC membership"),
      ADD_STAT(XSNP_NO_FWD_GAP, statistics::units::Count::get(),
               "Retired ordinary loads with unresolved checked home membership"),
      ADD_STAT(cleanPeer, statistics::units::Count::get(),
               "Retired ordinary loads with a clean peer data response")
{}

CPU::MemoryLoadL3MissRetiredStats::MemoryLoadL3MissRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "MEM_LOAD_L3_MISS_RETIRED"),
      ADD_STAT(LOCAL_DRAM, statistics::units::Count::get(),
               "Proxy: retired ordinary loads supplied from model local memory after an LLC data miss"),
      ADD_STAT(sourceUnclassified, statistics::units::Count::get(),
               "Retired ordinary loads with a missing, unknown or ambiguous service source"),
      ADD_STAT(LOCAL_DRAM_GAP, statistics::units::Count::get(),
               "Retired ordinary loads with unresolved local memory membership")
{}

CPU::MemoryLoadRetiredStats::MemoryLoadRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "MEM_LOAD_RETIRED"),
      ADD_STAT(L1_HIT, statistics::units::Count::get(), "Candidate retired L1 hits; all active fragments must hit, with full store forwards, software prefetches and locked operations retained"),
      ADD_STAT(L1_HIT_NO_FORWARD, statistics::units::Count::get(), "Retired observed L1 hits plus software prefetches and locked operations, without inferring hits from store forwarding"),
      ADD_STAT(L1_OBSERVED_HIT, statistics::units::Count::get(), "Retired load instructions with an observed L1 data hit"),
      ADD_STAT(L1_MISS, statistics::units::Count::get(), "Retired load instructions with an observed native L1 data miss"),
      ADD_STAT(L2_HIT, statistics::units::Count::get(), "Retired load instructions with an observed native L2 data hit"),
      ADD_STAT(L2_MISS, statistics::units::Count::get(), "Retired load instructions with an observed native L2 data miss"),
      ADD_STAT(L3_HIT, statistics::units::Count::get(), "Retired load instructions with an observed native LLC data hit"),
      ADD_STAT(L3_MISS, statistics::units::Count::get(), "Retired load instructions with an observed native LLC data miss"),
      ADD_STAT(FB_HIT, statistics::units::Count::get(), "Retired pending fill joins or selected locked-prepare credit observations"),
      ADD_STAT(L1_HIT_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved L1 hit membership"),
      ADD_STAT(L1_MISS_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved L1 miss membership"),
      ADD_STAT(FB_HIT_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved fill join membership"),
      ADD_STAT(L2_HIT_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved L2 hit membership"),
      ADD_STAT(L2_MISS_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved L2 miss membership"),
      ADD_STAT(L3_HIT_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved L3 hit membership"),
      ADD_STAT(L3_MISS_GAP, statistics::units::Count::get(),
               "Retired loads with unresolved L3 miss membership"),
      ADD_STAT(sourceL1I, statistics::units::Count::get(),
               "Retired loads served by a sibling instruction cache"),
      ADD_STAT(sourceL3Merged, statistics::units::Count::get(),
               "Retired loads joining a home miss transaction"),
      ADD_STAT(sourceL3Fallback, statistics::units::Count::get(),
               "Retired loads supplied from memory after a failed peer probe"),
      ADD_STAT(storeForward, statistics::units::Count::get(), "Retired load instructions supplied by a full-coverage LSQ store forward"),
      ADD_STAT(sourceIncompleteResponse, statistics::units::Count::get(), "Retired loads with unresolved or incomplete Ruby admission/response observations"),
      ADD_STAT(sharedFillServiceSource, statistics::units::Count::get(), "Retired loads consuming a shared fill, by modeled supplier; classes may overlap across fragments"),
      ADD_STAT(terminalReasons, statistics::units::Count::get(),
               "Retired loads by non-Ruby terminal reason, once per reason per macro-op"),
      ADD_STAT(sourceUnobservedL1, statistics::units::Count::get(), "Retired loads with at least one Ruby request lacking a local L1 observation, including Sequencer-shared service"),
      ADD_STAT(sourceMixedLocalEvents, statistics::units::Count::get(), "Retired loads whose observed local outcomes do not satisfy the source mapping"),
      ADD_STAT(sourceSequencerShared, statistics::units::Count::get(), "Retired loads served by a Sequencer follower without a request-local L1 observation"),
      ADD_STAT(sourceOtherTerminal, statistics::units::Count::get(), "Retired loads with a recorded non-forwarding terminal path"),
      ADD_STAT(sourcePermissionUpgrade, statistics::units::Count::get(), "Retired loads with an observed L1 permission upgrade"),
      ADD_STAT(sourceRemoteSupply, statistics::units::Count::get(), "Retired loads with an observed L1 remote supply"),
      ADD_STAT(sourcePrefetchInFlight, statistics::units::Count::get(), "Retired software prefetches with a request still in flight; no demand data is consumed"),
      ADD_STAT(sourceL2AssociationGap, statistics::units::Count::get(), "Retired loads without a complete association between L1 misses and L2 outcomes"),
      ADD_STAT(sourceL3AssociationGap, statistics::units::Count::get(), "Retired loads without a complete association between L2 misses and L3 outcomes")
{
    sharedFillServiceSource.init(8);
    sharedFillServiceSource.subname(0, "unknown");
    sharedFillServiceSource.subname(1, "l2");
    sharedFillServiceSource.subname(2, "llc");
    sharedFillServiceSource.subname(3, "memory_response");
    sharedFillServiceSource.subname(4, "remote_owner");
    sharedFillServiceSource.subname(5, "l1i");
    sharedFillServiceSource.subname(6, "clean_peer");
    sharedFillServiceSource.subname(7, "dirty_peer");
    constexpr const char *reasons[] = {
        "predicatedOff", "noRequest", "storeForward", "localAccess",
        "failedStoreConditional", "zeroSize", "prefetchSkipped",
        "storeOverwriteElided", "storeBufferCombined", "deviceBypassComplete"
    };
    static_assert(1u << (std::size(reasons) - 1) ==
                  uint32_t(TaoTraceNativeTerminalReason::DeviceBypassComplete));
    terminalReasons.init(std::size(reasons));
    for (unsigned i = 0; i < std::size(reasons); ++i)
        terminalReasons.subname(i, reasons[i]);
}

CPU::MemoryLoadCompletedStats::MemoryLoadCompletedStats(CPU *cpu)
    : statistics::Group(cpu, "MEM_LOAD_COMPLETED"),
      ADD_STAT(L1_MISS_ANY, statistics::units::Count::get(),
               "Completed demand load uops with an observed L1 miss or fill-buffer join")
{}

void
CPU::recordCompletedLoad(const DynInstPtr &inst)
{
    if (!collectLoadCompletions || !memoryObservationActive ||
        !inst || inst->isSquashed() ||
        !inst->isLoad() || inst->isDataPrefetch() || inst->isAtomic() ||
        !inst->savedRequest || inst->fault != NoFault)
        return;
    const auto req = inst->savedRequest->mainReq();
    if (!req || req->isUncacheable() || req->isStrictlyOrdered() ||
        req->isLocalAccess() || req->isLLSC() || req->isReadModifyWrite())
        return;
    const auto facts = req->getExtension<TaoTraceRubyResponseExtension>();
    if (facts && (facts->l1FinalMask & ((1u<<2) | (1u<<3))))
        ++memoryLoadCompletedStats.L1_MISS_ANY;
}

void CPU::beginMemoryObservation()
{
    memoryObservationActive = true;
    if (!collectRetiredLoadSources && !collectLoadCompletions)
        return;
    for (ThreadID tid = 0; tid < numThreads; ++tid) {
        const auto context = uint32_t(tcBase(tid)->contextId());
        TaoTraceNativeAccessRegistry::enableRetirementContext(context);
    }
}

void CPU::endMemoryObservation()
{
    memoryObservationActive = false;
    if (!collectRetiredLoadSources && !collectLoadCompletions)
        return;
    for (ThreadID tid = 0; tid < numThreads; ++tid)
        TaoTraceNativeAccessRegistry::disableRetirementContext(uint32_t(tcBase(tid)->contextId()));
}

void CPU::releaseMemoryRetirement(const DynInstPtr &inst, bool squashed)
{
    if (!memoryObservationActive ||
        (!collectRetiredLoadSources && !collectLoadCompletions))
        return;
    // A normally retired non-memory instruction with no request cannot own
    // a native memory lifecycle. Squash and exceptional/prefetch forms keep
    // the conservative registry path, as do any instructions with a request.
    if (!squashed && !inst->isMemRef() && !inst->isDataPrefetch() &&
        !inst->isInstPrefetch() && !inst->hasRequest() && !inst->memReqFlags)
        return;
    const auto context = uint32_t(tcBase(inst->threadNumber)->contextId());
    if (squashed)
        TaoTraceNativeAccessRegistry::noteSquashed(context, inst->seqNum);
    else
        TaoTraceNativeAccessRegistry::releaseRetired(context, inst->seqNum,
                                                    inst->isStore());
}

void CPU::recordMemoryRetirement(const DynInstPtr &inst)
{
    if (!memoryObservationActive ||
        (!collectRetiredMemoryInstructions && !collectRetiredLoadSources) ||
        inst->notAnInst())
        return;
    const ThreadID tid = inst->threadNumber;
    auto &pending = pendingMemoryRetirement[tid];
    const bool port_io = inst->staticInst->isArchitecturalPortIO() ||
        (inst->macroop && inst->macroop->isArchitecturalPortIO());
    const bool prefetch = inst->isDataPrefetch();
    const bool locked = inst->staticInst->isArchitecturalLockedMemory() ||
        (inst->macroop && inst->macroop->isArchitecturalLockedMemory());
    const bool cache_maintenance =
        inst->memReqFlags & (Request::CLEAN | Request::INVALIDATE);
    const bool load = !port_io && (inst->isLoad() || inst->isAtomic() || prefetch);
    const bool store = !port_io && !prefetch && !cache_maintenance &&
        (inst->isStore() || inst->isAtomic());
    pending.load |= load;
    pending.store |= store;
    pending.prefetch |= prefetch;
    if (collectRetiredMemoryInstructions)
        pending.lockedLoad |= load && locked;
    if (collectRetiredMemoryInstructions && (load || store) &&
        inst->savedRequest) {
        if (collectRetiredTranslationDetails) {
            bool stlb_miss = false, walk_leader = false, walk_follower = false;
            for (const auto &fragment : inst->savedRequest->fragments()) {
                const auto facts =
                    fragment->getExtension<TranslationMissExtension>();
                stlb_miss |= facts && facts->stlbMiss;
                walk_leader |= facts && facts->stlbMiss && facts->stlbWalkLeader;
                walk_follower |= facts && facts->stlbMiss && facts->stlbWalkFollower;
            }
            pending.stlbMissLoad |= load && stlb_miss;
            pending.stlbMissStore |= store && stlb_miss;
            pending.stlbWalkLeaderLoad |= load && walk_leader;
            pending.stlbWalkFollowerLoad |= load && walk_follower;
            pending.stlbWalkLeaderStore |= store && walk_leader;
            pending.stlbWalkFollowerStore |= store && walk_follower;
        }
        if (inst->effAddrValid() && inst->effSize &&
            inst->readMemAccPredicate()) {
            const auto line = cacheLineSize();
            const bool split = inst->effAddr / line !=
                (inst->effAddr + inst->effSize - 1) / line;
            pending.splitLoad |= load && split;
            pending.splitStore |= store && split;
        }
    }
    if (collectRetiredMemoryInstructions && store) {
        // Commit invokes this before updating the retiring instruction's
        // architectural misc registers. Track each member independently so a
        // microcoded cross-privilege instruction is not counted in both.
        if (inUserMode(tid)) pending.storeUserSeen = true;
        else pending.storeNonuserSeen = true;
    }
    if (collectRetiredLoadSources && load) {
        const auto context = uint32_t(tcBase(tid)->contextId());
        const auto req = inst->savedRequest ? inst->savedRequest->mainReq() : nullptr;
        const auto terminal_reason =
            (!inst->readPredicate() || !inst->readMemAccPredicate()) ?
                TaoTraceNativeTerminalReason::PredicatedOff :
            !inst->hasRequest() ? TaoTraceNativeTerminalReason::NoRequest :
                TaoTraceNativeTerminalReason::None;
        if (terminal_reason != TaoTraceNativeTerminalReason::None) {
            if (req)
                TaoTraceNativeAccessRegistry::noteTerminal(req, terminal_reason);
            else
                TaoTraceNativeAccessRegistry::noteTerminal(
                    context, inst->seqNum, terminal_reason);
        }
        const auto extension = req ? req->getExtension<TaoTraceRubyResponseExtension>() : nullptr;
        const auto facts = extension ? TaoTraceNativeAccessRegistry::Snapshot{} :
            TaoTraceNativeAccessRegistry::snapshot(context, inst->seqNum);
        const auto &h = extension ? extension->hierarchy : facts.hierarchy;
        const uint32_t forward = taoTraceNativeReasonMask(
            TaoTraceNativeTerminalReason::StoreForward);
        retirement::NativeFacts native;
        native.resolved = extension ?
            (extension->responses == extension->admissions &&
             (extension->issuanceClosed || extension->terminalNoRuby)) :
            facts.resolved();
        const auto terminal = extension ? extension->terminalReasonMask : facts.terminalReasonMask;
        native.store_forward = terminal & forward;
        native.other_terminal = terminal & ~forward;
        native.admissions = extension ? extension->admissions : facts.admissions;
        native.responses = extension ? extension->responses : facts.responses;
        native.coalesced = extension ? extension->coalesced : facts.coalesced;
        native.sequencer_shared = extension ? extension->sequencerShared : facts.sequencerShared;
        native.hierarchy_requests = extension ? extension->hierarchyRequests : facts.hierarchyRequests;
        native.external_hits = extension ? extension->externalHits : facts.externalHits;
        native.external_misses = extension ? extension->externalMisses : facts.externalMisses;
        native.accesses = h.accesses[0];
        native.hits = h.hits[0];
        native.tag_misses = h.tagMisses[0];
        native.permission_upgrades = h.permissionUpgrades[0];
        native.merged_misses = h.mergedMisses[0];
        native.remote_supplies = h.remoteSupplies[0];
        native.l2_accesses = h.accesses[1];
        native.l2_hits = h.hits[1];
        native.l2_tag_misses = h.tagMisses[1];
        native.l2_other = h.permissionUpgrades[1] + h.mergedMisses[1] +
                          h.remoteSupplies[1];
        native.l3_accesses = h.accesses[2];
        native.l3_hits = h.hits[2];
        native.l3_tag_misses = h.tagMisses[2];
        native.l3_other = h.permissionUpgrades[2] + h.mergedMisses[2] +
                          h.remoteSupplies[2];
        native.l1_final_mask = extension ? extension->l1FinalMask : facts.l1FinalMask;
        native.service_expected = extension ? extension->serviceExpected : facts.serviceExpected;
        // The split Request already reduced each ambiguous fragment to
        // unknown before merging. The instruction registry cannot isolate
        // that fragment, so only its ambiguity invalidates all positives.
        const bool ambiguous_fragment =
            extension && extension->serviceFactIdentityAmbiguous;
        native.service_identity_ambiguous =
            !extension && facts.serviceFactIdentityAmbiguous;
        retirement::addServiceFacts(native,
            extension ? extension->serviceFacts : facts.serviceFacts);
        const auto &services = extension ? extension->serviceFacts : facts.serviceFacts;
        // Software prefetches retire without consuming returned data. The
        // eventual cache response can legitimately follow retirement.
        const bool prefetch_in_flight = prefetch && !native.resolved &&
            native.admissions > native.responses && !native.responses;
        pending.prefetchInFlight |= prefetch_in_flight;
        const unsigned upper = prefetch_in_flight ? retirement::OtherTerminal :
            retirement::classifyIndependent(native);
        unsigned lower = prefetch_in_flight ? 0 :
            retirement::classifyRetiredCache(native);
        uint8_t source = 0;
        // The public event definition includes locks in L1_HIT. The SPR
        // probe instead sees FB_HIT on a lock whose own prepare allocated
        // a fill or upgrade credit. Keep physical hit evidence separate.
        const auto prepare = locked && req ?
            req->getExtension<LockedPrepareObservation>() : nullptr;
        const bool prepared = prepare && prepare->allocated &&
            !(upper & retirement::Miss);
        // Reduce one read uop before merging its events into the macro.
        // fragments() excludes entirely masked lines. Every required fragment
        // must have a final observation at the same level for a hit.
        const auto *request = inst->savedRequest;
        const unsigned fragments = request ? request->fragments().size() :
            (inst->effAddrValid() && inst->effSize ?
                divCeil(inst->effAddr % cacheLineSize() + inst->effSize,
                        cacheLineSize()) : 0);
        const auto completed = extension ?
            extension->completedFragments : native.responses;
        const bool all_returned = fragments && native.resolved &&
            completed == fragments && !native.service_identity_ambiguous &&
            !ambiguous_fragment;
        const bool complete = all_returned &&
            !(extension ? extension->l1ObservationMissing :
                          facts.l1ObservationMissing);
        constexpr unsigned hit = 1u << 1;
        const bool physical_hit = complete && native.l1_final_mask == hit;
        const bool full_forward = native.resolved && native.store_forward &&
            !native.other_terminal;
        const bool hit_candidate = full_forward ||
            (physical_hit && (upper & retirement::L1));
        const bool missing_fragment = !prefetch && !full_forward &&
            fragments && native.admissions && completed != fragments;
        if (missing_fragment ||
            (ambiguous_fragment && !full_forward && !prefetch)) {
            pending.sourceGaps |= 1;
            lower |= retirement::L2Unknown | retirement::L3Unknown;
        }
        const bool services_complete = all_returned &&
            native.service_fact_count == fragments;
        if (!full_forward && !prefetch) {
            pending.sharedFillSources |= services.followerSources;
            pending.mergedL3 |= bool(native.own_l3_mask & LookupMerged);
            pending.fallbackL3 |= services.peerFallback;
            pending.l3Suppliers |= services.requestSuppliers & RetiredSiblingL1I;
        }
        // Only an ordinary demand leader contributes a supplier. A
        // retired macro can have multiple such fragments. An unresolved
        // fragment matters only if no member already proves this event.
        if (!prefetch && !locked && !inst->isAtomic() && !full_forward) {
            if (missing_fragment || ambiguous_fragment ||
                native.service_identity_ambiguous ||
                native.service_fact_count < native.service_expected ||
                (!native.resolved && native.admissions > native.responses) ||
                ((upper & retirement::Unknown) && !native.service_fact_count &&
                 !native.sequencer_shared)) {
                pending.l3Suppliers |= RetiredUnknownSupplier;
                pending.missingSuppliers |= RetiredDirtyPeer | RetiredLlc |
                    RetiredLocalMemory | RetiredCheckedLlc;
            }
            if (!native.service_identity_ambiguous) {
                pending.l3Suppliers |= services.requestSuppliers;
                pending.missingSuppliers |= services.missingSuppliers;
            }
        }
        if (!services_complete || native.own_l2_mask != hit)
            lower &= ~retirement::L2Hit;
        if (!services_complete || native.own_l3_mask != hit)
            lower &= ~retirement::L3Hit;
        bool fill_hit = prepared || (extension && extension->fillHitBeforeReady);
        if (fill_hit && request && request->isSplit()) {
            fill_hit = complete && std::ranges::all_of(request->fragments(),
                [](const RequestPtr &piece) {
                    const auto ext =
                        piece->getExtension<TaoTraceRubyResponseExtension>();
                    return ext && ext->fillHitBeforeReady;
                });
        }
        const bool lock_fill = locked && fill_hit;
        if (!lock_fill && (hit_candidate || prefetch)) source |= 1;
        pending.physicalL1Hit |= physical_hit;
        pending.l1HitWithoutForward |= !lock_fill && (physical_hit || prefetch);
        if (upper & retirement::Miss) source |= 2;
        if (lower & retirement::L2Hit) source |= 4;
        if (lower & retirement::L2Miss) source |= 8;
        if (lower & retirement::L3Hit) source |= 16;
        if (lower & retirement::L3Miss) source |= 32;
        if (fill_hit) source |= 64;
        if (full_forward) source |= 128;
        pending.sources |= source;
        // A single observed miss rules out an all-fragment hit on that
        // uop even if the other fragment was not observed. A positive
        // from a different uop is handled at macro completion below.
        if (!prefetch && !full_forward &&
            (missing_fragment || ambiguous_fragment ||
             ((upper & retirement::Unknown) && !native.sequencer_shared))) {
            if (!(native.l1_final_mask & ~3u)) pending.missingSources |= 1;
            pending.missingSources |= 2 | 64;
        }
        if (lower & retirement::L2Unknown) {
            if (!(native.own_l2_mask & ~3u)) pending.missingSources |= 4;
            pending.missingSources |= 8;
        }
        if (lower & retirement::L3Unknown) {
            if (!(native.own_l3_mask & ~3u)) pending.missingSources |= 16;
            pending.missingSources |= 32;
        }
        pending.sequencerShared |= native.sequencer_shared != 0;
        // Forwarding and software prefetch retirement need not produce a
        // demand-data L1 observation. For actual Ruby admissions, count a
        // missing local observation even when the Sequencer classified the
        // request as shared rather than Unknown.
        if (!prefetch && native.admissions &&
            !(native.resolved && native.store_forward && !native.other_terminal)) {
            // The main Request contains the per-fragment OR for split loads.
            // An instruction-scoped registry cannot prove attempt identity.
            pending.unobservedL1 |= extension ?
                (extension->l1ObservationMissing || extension->l1ObservationPending()) :
                (facts.l1ObservationMissing || facts.serviceFactIdentityAmbiguous ||
                 !facts.resolved());
        }
        pending.otherTerminal |= native.other_terminal;
        pending.terminalReasons |= terminal;
        pending.permissionUpgrade |= native.permission_upgrades != 0;
        pending.remoteSupply |= native.remote_supplies != 0;
        if (upper & retirement::Unknown) {
            uint8_t gaps = 0;
            if (!native.resolved || !native.responses ||
                native.responses != native.admissions)
                gaps |= 1;
            if (native.responses &&
                native.accesses + native.sequencer_shared < native.admissions)
                gaps |= 2;
            if (!gaps) gaps |= 4;
            pending.sourceGaps |= gaps;
        }
        if (lower & retirement::L2Unknown) pending.sourceGaps |= 8;
        if (lower & retirement::L3Unknown) pending.sourceGaps |= 16;
    }
    if (!inst->isMicroop() || inst->isLastMicroop()) {
        if (collectRetiredMemoryInstructions) {
            if (pending.load || pending.store) ++memoryInstRetiredStats.ANY;
            if (pending.prefetch) ++memoryInstRetiredStats.softwarePrefetch;
            if (pending.load && pending.store)
                ++memoryInstRetiredStats.readModifyWrite;
            if (pending.splitLoad) ++memoryInstRetiredStats.SPLIT_LOADS;
            if (pending.splitStore) ++memoryInstRetiredStats.SPLIT_STORES;
            if (pending.lockedLoad) ++memoryInstRetiredStats.LOCK_LOADS;
            if (pending.store && inst->isMxcsrStore())
                ++memoryInstRetiredStats.modelMxcsrStores;
            if (pending.stlbMissLoad)
                ++memoryInstRetiredStats.stlbLookupMissLoads;
            if (pending.stlbMissStore)
                ++memoryInstRetiredStats.stlbLookupMissStores;
            if (pending.stlbWalkLeaderLoad)
                ++memoryInstRetiredStats.STLB_MISS_LOADS;
            if (pending.stlbWalkFollowerLoad)
                ++memoryInstRetiredStats.stlbWalkFollowerLoads;
            if (pending.stlbWalkLeaderLoad && pending.stlbWalkFollowerLoad)
                ++memoryInstRetiredStats.stlbWalkBothLoads;
            if (pending.stlbWalkLeaderStore)
                ++memoryInstRetiredStats.STLB_MISS_STORES;
            if (pending.stlbWalkFollowerStore)
                ++memoryInstRetiredStats.stlbWalkFollowerStores;
            if (pending.stlbWalkLeaderStore && pending.stlbWalkFollowerStore)
                ++memoryInstRetiredStats.stlbWalkBothStores;
            if (pending.load) ++memoryInstRetiredStats.ALL_LOADS;
            if (pending.store) {
                ++memoryInstRetiredStats.ALL_STORES;
                if (pending.storeUserSeen && pending.storeNonuserSeen)
                    ++memoryInstRetiredStats.ALL_STORES_MIXED;
                else if (pending.storeUserSeen)
                    ++memoryInstRetiredStats.ALL_STORES_USER;
                else
                    ++memoryInstRetiredStats.ALL_STORES_NONUSER;
            }
        }
        if (collectRetiredLoadSources && pending.load) {
            // Paired OCR and retirement measurements on the 8457C count
            // both kinds of direct peer data. Deduplicate at macro scope,
            // including mixed fragments and unknown peer cleanliness.
            constexpr auto peerPaths = RetiredCleanPeer | RetiredDirtyPeer |
                RetiredUnspecificPeer;
            const bool peer = pending.l3Suppliers & peerPaths;
            if (peer) ++memoryLoadL3HitRetiredStats.XSNP_FWD;
            if (pending.l3Suppliers & RetiredCleanPeer) ++memoryLoadL3HitRetiredStats.cleanPeer;
            if (pending.l3Suppliers & RetiredSiblingL1I) ++memoryLoadRetiredStats.sourceL1I;
            if (pending.mergedL3) ++memoryLoadRetiredStats.sourceL3Merged;
            if (pending.fallbackL3) ++memoryLoadRetiredStats.sourceL3Fallback;
            if (pending.l3Suppliers & RetiredLlc) ++memoryLoadL3HitRetiredStats.XSNP_NONE;
            if (pending.l3Suppliers & RetiredCheckedLlc) ++memoryLoadL3HitRetiredStats.XSNP_NO_FWD;
            if (pending.l3Suppliers & RetiredLocalMemory) ++memoryLoadL3MissRetiredStats.LOCAL_DRAM;
            if (pending.l3Suppliers & RetiredUnknownSupplier) ++memoryLoadL3MissRetiredStats.sourceUnclassified;
            if (pending.sources & 1) ++memoryLoadRetiredStats.L1_HIT;
            if (pending.l1HitWithoutForward) ++memoryLoadRetiredStats.L1_HIT_NO_FORWARD;
            if (pending.physicalL1Hit) ++memoryLoadRetiredStats.L1_OBSERVED_HIT;
            if (pending.sources & 2) ++memoryLoadRetiredStats.L1_MISS;
            if (pending.sources & 4) ++memoryLoadRetiredStats.L2_HIT;
            if (pending.sources & 8) ++memoryLoadRetiredStats.L2_MISS;
            if (pending.sources & 16) ++memoryLoadRetiredStats.L3_HIT;
            if (pending.sources & 32) ++memoryLoadRetiredStats.L3_MISS;
            if (pending.sources & 64) ++memoryLoadRetiredStats.FB_HIT;
            if (pending.sources & 128) ++memoryLoadRetiredStats.storeForward;
            const auto missing = pending.missingSources & ~pending.sources;
            if (missing & 1) ++memoryLoadRetiredStats.L1_HIT_GAP;
            if (missing & 2) ++memoryLoadRetiredStats.L1_MISS_GAP;
            if (missing & 4) ++memoryLoadRetiredStats.L2_HIT_GAP;
            if (missing & 8) ++memoryLoadRetiredStats.L2_MISS_GAP;
            if (missing & 16) ++memoryLoadRetiredStats.L3_HIT_GAP;
            if (missing & 32) ++memoryLoadRetiredStats.L3_MISS_GAP;
            if (missing & 64) ++memoryLoadRetiredStats.FB_HIT_GAP;
            const auto suppliers = pending.missingSuppliers & ~pending.l3Suppliers;
            if (!peer && (suppliers & peerPaths))
                ++memoryLoadL3HitRetiredStats.XSNP_FWD_GAP;
            if (suppliers & RetiredLlc)
                ++memoryLoadL3HitRetiredStats.XSNP_NONE_GAP;
            if (suppliers & RetiredCheckedLlc)
                ++memoryLoadL3HitRetiredStats.XSNP_NO_FWD_GAP;
            if (suppliers & RetiredLocalMemory)
                ++memoryLoadL3MissRetiredStats.LOCAL_DRAM_GAP;
            for (unsigned source = 0; source < 8; ++source) {
                if (pending.sharedFillSources & (1u << source))
                    ++memoryLoadRetiredStats.sharedFillServiceSource[source];
            }
            if (pending.sourceGaps & 1) ++memoryLoadRetiredStats.sourceIncompleteResponse;
            if (pending.unobservedL1) ++memoryLoadRetiredStats.sourceUnobservedL1;
            if (pending.sourceGaps & 4) ++memoryLoadRetiredStats.sourceMixedLocalEvents;
            if (pending.sequencerShared) ++memoryLoadRetiredStats.sourceSequencerShared;
            if (pending.otherTerminal) ++memoryLoadRetiredStats.sourceOtherTerminal;
            for (auto mask = pending.terminalReasons; mask; mask &= mask - 1)
                ++memoryLoadRetiredStats.terminalReasons[__builtin_ctz(mask)];
            if (pending.permissionUpgrade) ++memoryLoadRetiredStats.sourcePermissionUpgrade;
            if (pending.remoteSupply) ++memoryLoadRetiredStats.sourceRemoteSupply;
            if (pending.prefetchInFlight) ++memoryLoadRetiredStats.sourcePrefetchInFlight;
            if (pending.sourceGaps & 8) ++memoryLoadRetiredStats.sourceL2AssociationGap;
            if (pending.sourceGaps & 16) ++memoryLoadRetiredStats.sourceL3AssociationGap;
        }
        pending = {};
    }
}

CPU::InstRetiredStats::InstRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "INST_RETIRED"),
      ADD_STAT(ANY, statistics::units::Count::get(),
               "Retired architectural instructions, including NOPs, across this O3 core"),
      ADD_STAT(NOP, statistics::units::Count::get(),
               "Retired architectural NOP and ENDBR encodings; excludes PAUSE and helpers"),
      ADD_STAT(MACRO_FUSED, statistics::units::Count::get(),
               "Retired flag-producer/branch allocation groups, counted at the architectural branch"),
      ADD_STAT(repProgressUpdates, statistics::units::Count::get(),
               "Committed explicit REP progress records, excluding ordinary loops"),
      ADD_STAT(repProgressElements, statistics::units::Count::get(),
               "Elements completed by explicit REP progress records"),
      ADD_STAT(repOrdinaryElements, statistics::units::Count::get(),
               "Elements committed by ordinary REP MOVS/STOS loops"),
      ADD_STAT(repAdditionalCopyLines, statistics::units::Count::get(),
               "Non-final 64-byte progress commits in unrolled REP MOVSB batches")
{}

CPU::Misc2RetiredStats::Misc2RetiredStats(CPU *cpu)
    : statistics::Group(cpu, "MISC2_RETIRED"),
      ADD_STAT(LFENCE, statistics::units::Count::get(),
               "Retired architectural LFENCE instructions")
{}

CPU::MemoryUopRetiredStats::MemoryUopRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "MEM_UOP_RETIRED"),
      ADD_STAT(ANY, statistics::units::Count::get(),
               "Retired memory units including one per architectural MFENCE, excluding port IO"),
      ADD_STAT(modelLoad, statistics::units::Count::get(), "Ordinary model load retirement units"),
      ADD_STAT(modelStore, statistics::units::Count::get(), "Ordinary model store retirement units"),
      ADD_STAT(modelAtomic, statistics::units::Count::get(), "Model atomic retirement units"),
      ADD_STAT(modelPrefetch, statistics::units::Count::get(), "Model software-prefetch retirement units")
{}

CPU::FrontendRetiredStats::FrontendRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "FRONTEND_RETIRED"),
      ADD_STAT(ANY_DSB_MISS, statistics::units::Count::get(),
               "Retired architectural instructions decoded after a DSB template miss"),
      ADD_STAT(DSB_MISS, statistics::units::Count::get(),
               "Retired DSB-miss instructions with observed receiver-accepting supply deficit"),
      ADD_STAT(MS_FLOWS, statistics::units::Count::get(),
               "Retired original instructions with known modeled microcode service"),
      ADD_STAT(LATENCY_GE_1, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 1 cycle"),
      ADD_STAT(LATENCY_GE_2, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 2 cycles"),
      ADD_STAT(LATENCY_GE_4, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 4 cycles"),
      ADD_STAT(LATENCY_GE_8, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 8 cycles"),
      ADD_STAT(LATENCY_GE_16, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 16 cycles"),
      ADD_STAT(LATENCY_GE_32, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 32 cycles"),
      ADD_STAT(LATENCY_GE_64, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 64 cycles"),
      ADD_STAT(LATENCY_GE_128, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 128 cycles"),
      ADD_STAT(LATENCY_GE_256, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 256 cycles"),
      ADD_STAT(LATENCY_GE_512, statistics::units::Count::get(), "Retired first delivery after an eligible empty gap of at least 512 cycles")
{}

CPU::DecodeStats::DecodeStats(CPU *cpu)
    : statistics::Group(cpu, "DECODE"),
      ADD_STAT(LCP, statistics::units::Cycle::get(),
               "MITE ILD stalls for each qualified operand-sized immediate prefix in a traversed 16-byte block")
{}

CPU::BaClearStats::BaClearStats(CPU *cpu)
    : statistics::Group(cpu, "BACLEARS"),
      ADD_STAT(ANY, statistics::units::Count::get(),
               "Accepted frontend redirects for architectural branches lacking a supplying predictor history")
{}

CPU::IcacheStallStats::IcacheStallStats(CPU *cpu, const char *group)
    : statistics::Group(cpu, group), owner(cpu),
      ADD_STAT(STALLS, statistics::units::Cycle::get(),
               std::string_view(group) == "ICACHE_TAG" ?
               "Union of L1I miss and demand tag-translation waits (proxy)" :
               "Demand fetch cycles awaiting a confirmed L1I miss; DATA predicate is a candidate")
{}

void
CPU::IcacheStallStats::preDumpStats()
{
    owner->fetch.accountIcacheStalls();
    statistics::Group::preDumpStats();
}

CPU::LoadBlockedStats::LoadBlockedStats(CPU *cpu)
    : statistics::Group(cpu, "LD_BLOCKS"), owner(cpu),
      ADD_STAT(STORE_FORWARD, statistics::units::Count::get(),
               "Forwarding checks blocked by a known older overlapping store; a later actual retry can count again"),
      ADD_STAT(sqForwardChecksBlocked, statistics::units::Count::get(),
               "Blocked forwarding checks against the store queue"),
      ADD_STAT(bufferForwardChecksBlocked, statistics::units::Count::get(),
               "Blocked forwarding checks against the committed store buffer"),
      ADD_STAT(distinctBlockedLoads, statistics::units::Count::get(),
               "Distinct dynamic loads failing an overlap check"),
      ADD_STAT(publicationWaits, statistics::units::Count::get(),
               "Load waits installed for store publication"),
      ADD_STAT(publicationWaitCycles, statistics::units::Cycle::get(),
               "Publication wait duration charged on live wakeup"),
      ADD_STAT(publicationReissues, statistics::units::Count::get(),
               "Actual address reissues after publication wait"),
      ADD_STAT(modelUnresolvedStoreWaits, statistics::units::Count::get(),
               "Actual load waits on an unresolved older store"),
      ADD_STAT(modelUnknownStoreAddress, statistics::units::Count::get(),
               "Unresolved older-store waits without a translation-pending virtual address"),
      ADD_STAT(modelDifferentPageOffset, statistics::units::Count::get(),
               "Translation-pending store waits with different 4 KiB offsets"),
      ADD_STAT(modelSameVirtualPage, statistics::units::Count::get(),
               "Translation-pending store waits with the same virtual page and offset"),
      ADD_STAT(modelPhysicalLow20Match, statistics::units::Count::get(),
               "Resolved blocked pairs with distinct physical starts and matching low 20 bits"),
      ADD_STAT(modelPhysicalDifferentLow20, statistics::units::Count::get(),
               "Resolved blocked pairs with different low 20 physical address bits"),
      ADD_STAT(modelPhysicalTrueAlias, statistics::units::Count::get(),
               "Resolved blocked pairs with the same physical start"),
      ADD_STAT(modelPhysicalUnknown, statistics::units::Count::get(),
               "Blocked pairs whose store physical start was unavailable at wake"),
      ADD_STAT(modelSplitCompletionDelayed, statistics::units::Count::get(),
               "Split demand-load cache responses assigned the candidate assembly latency"),
      ADD_STAT(modelSplitAssemblyQueued, statistics::units::Count::get(),
               "Split responses waiting for the candidate assembly service"),
      ADD_STAT(modelSplitAssemblyDispatched, statistics::units::Count::get(),
               "Live split responses accepted by the candidate assembly service"),
      ADD_STAT(modelSplitAssemblySquashed, statistics::units::Count::get(),
               "Split responses removed from the assembly queue after squash"),
      ADD_STAT(modelSplitResourceAcquired, statistics::units::Count::get(),
               "Candidate split-load resources acquired before sending fragments"),
      ADD_STAT(modelSplitResourceReleased, statistics::units::Count::get(),
               "Candidate split-load resources released at result delivery or cancellation"),
      ADD_STAT(modelSplitResourceRejected, statistics::units::Count::get(),
               "Split-load requests parked while candidate resources were full"),
      ADD_STAT(modelSplitResourceLive, statistics::units::Count::get(),
               "Candidate split-load resources still held at the snapshot"),
      ADD_STAT(modelSplitResourceCancelled, statistics::units::Count::get(),
               "Candidate split-load resources released when a request is discarded before delivery")
{}

void
CPU::LoadBlockedStats::preDumpStats()
{
    modelSplitResourceLive = owner->iew.ldstQueue.splitLoadResourcesInUse();
    statistics::Group::preDumpStats();
}

CPU::SoftwarePrefetchStats::SoftwarePrefetchStats(CPU *cpu)
    : statistics::Group(cpu, "SW_PREFETCH_ACCESS"),
      ADD_STAT(NTA, statistics::units::Count::get(), "Executed PREFETCHNTA hints, including speculation and replay"),
      ADD_STAT(T0, statistics::units::Count::get(), "Executed PREFETCHT0 hints, including speculation and replay"),
      ADD_STAT(T1_T2, statistics::units::Count::get(), "Executed PREFETCHT1/T2 hints; hierarchy level hints are not enforced"),
      ADD_STAT(PREFETCHW, statistics::units::Count::get(), "Executed PREFETCHW hints"),
      ADD_STAT(ANY, statistics::units::Count::get(), "All executed supported software-prefetch hints"),
      ADD_STAT(modelFirstActions, statistics::units::Count::get(),
               "First execution action per dynamic supported software-prefetch micro-op"),
      ADD_STAT(modelRepeatedActions, statistics::units::Count::get(),
               "Additional execution actions for an already observed dynamic software-prefetch micro-op"),
      ADD_STAT(modelRetiredHints, statistics::units::Count::get(),
               "Architecturally retired supported software-prefetch instructions")
{}

CPU::FpArithmeticStats::FpArithmeticStats(CPU *cpu)
    : statistics::Group(cpu, "FP_ARITH_INST_RETIRED"),
      ADD_STAT(SCALAR_DOUBLE, statistics::units::Count::get(), "Retired original scalar-double SSE arithmetic"),
      ADD_STAT(SCALAR_SINGLE, statistics::units::Count::get(), "Retired original scalar-single SSE arithmetic"),
      ADD_STAT(PACKED_128B_DOUBLE, statistics::units::Count::get(),
               "Retired original packed-double 128-bit SSE arithmetic"),
      ADD_STAT(PACKED_128B_SINGLE, statistics::units::Count::get(),
               "Retired original packed-single 128-bit SSE arithmetic"),
      ADD_STAT(SCALAR, statistics::units::Count::get(),
               "Retired original supported scalar SSE arithmetic"),
      ADD_STAT(VECTOR, statistics::units::Count::get(),
               "Retired original supported 128-bit packed SSE arithmetic"),
      ADD_STAT(FOUR_FLOPS, statistics::units::Count::get(),
               "Retired original supported 128-bit packed-single SSE arithmetic"),
      ADD_STAT(mxcsrDazFtz, statistics::units::Count::get(),
               "Retired SSE arithmetic with both MXCSR DAZ and FTZ set"),
      ADD_STAT(mxcsrOther, statistics::units::Count::get(),
               "Retired SSE arithmetic without both required MXCSR DAZ and FTZ bits")
{}

CPU::FpDispatchedStats::FpDispatchedStats(CPU *cpu)
    : statistics::Group(cpu, "FP_ARITH_DISPATCHED"),
      ADD_STAT(PORT_0, statistics::units::Count::get(),
               "Supported SSE arithmetic actions accepted on port 0"),
      ADD_STAT(PORT_1, statistics::units::Count::get(),
               "Supported SSE arithmetic actions accepted on port 1"),
      ADD_STAT(PORT_5, statistics::units::Count::get(),
               "Supported SSE arithmetic actions accepted on port 5"),
      ADD_STAT(unmappedActions, statistics::units::Count::get(),
               "Supported SSE arithmetic actions without an observed port")
{}

CPU::IntegerVectorRetiredStats::IntegerVectorRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "INT_VEC_RETIRED"),
      ADD_STAT(ADD_128, statistics::units::Count::get(),
               "Retired original supported 128-bit SSE packed integer add/sub"),
      ADD_STAT(BIT_128, statistics::units::Count::get(),
               "Retired original supported 128-bit SSE packed integer add/sub; no VNNI")
{}

CPU::BranchInstStats::BranchInstStats(CPU *cpu)
    : statistics::Group(cpu, "BR_INST_RETIRED"),
      ADD_STAT(ALL_BRANCHES, statistics::units::Count::get(), "Retired architectural branches"),
      ADD_STAT(COND, statistics::units::Count::get(), "Retired conditional branches"),
      ADD_STAT(INDIRECT, statistics::units::Count::get(), "Retired near indirect branches excluding TSX"),
      ADD_STAT(NEAR_RETURN, statistics::units::Count::get(), "Retired near returns"),
      ADD_STAT(COND_TAKEN, statistics::units::Count::get(), "Retired conditional branches resolved taken"),
      ADD_STAT(COND_NTAKEN, statistics::units::Count::get(), "Retired conditional branches resolved not taken"),
      ADD_STAT(NEAR_CALL, statistics::units::Count::get(), "Retired near calls excluding a direct call to the following instruction"),
      ADD_STAT(NEAR_TAKEN, statistics::units::Count::get(), "Retired near branches resolved taken, excluding a direct call to the following instruction"),
      ADD_STAT(FAR_BRANCH, statistics::units::Count::get(), "Retired far transfers and system branch encodings"),
      ADD_STAT(unresolvedDirection, statistics::units::Count::get(), "Retired architectural branches without an execution direction fact")
{}

CPU::UopsRetiredStats::UopsRetiredStats(CPU *cpu)
    : statistics::Group(cpu, "UOPS_RETIRED"), owner(cpu),
      ADD_STAT(SLOTS, statistics::units::Count::get(),
               "Retirement-domain slots, counted when the retirement group's final record commits"),
      ADD_STAT(CYCLES, statistics::units::Cycle::get(),
               "Cycles with a retirement-domain slot committed"),
      ADD_STAT(STALLS, statistics::units::Cycle::get(),
               "Active thread edges without a retired slot, including parked intervals"),
      ADD_STAT(HEAVY, statistics::units::Count::get(),
               "Retired units excluding the last unit of each instruction"),
      ADD_STAT(MS, statistics::units::Count::get(),
               "Retired MS units including cached ordering sequences"),
      ADD_STAT(completedGroups, statistics::units::Count::get(),
               "Retirement groups whose final functional member committed successfully"),
      ADD_STAT(interruptedGroups, statistics::units::Count::get(),
               "Started retirement groups interrupted before their final member; no partial slots inferred"),
      ADD_STAT(faultInterruptedGroups, statistics::units::Count::get(),
               "Started retirement groups interrupted by a fault before their final member"),
      ADD_STAT(interruptedInstructions, statistics::units::Count::get(),
               "Architectural instructions with committed model uops but no successful final member")
{}

void
CPU::UopsRetiredStats::sample(ThreadID tid, uint64_t now)
{
    // A snapshot or a halt can split a parked interval. Charge each
    // unsampled active edge only once, even across statistics resets.
    auto &last = sampledThrough[tid];
    const auto elapsed = now - last;
    last = now;
    if (!elapsed || !owner->unhaltedClockStats.running[tid])
        return;
    const auto &slots = activity[tid];
    const bool retired = slots.valid && slots.cycle == now && slots.units;
    STALLS += elapsed - unsigned(retired);
}

void
CPU::UopsRetiredStats::preDumpStats()
{
    owner->unhaltedClockStats.account();
    const auto cycles = owner->unhaltedClockStats.THREAD.value();
    panic_if(CYCLES.value() > cycles, "Retirement activity exceeds active thread cycles");
    statistics::Group::preDumpStats();
}

CPU::IdqStats::IdqStats(CPU *cpu)
    : statistics::Group(cpu, "IDQ"),
      ADD_STAT(MITE_UOPS, statistics::units::Count::get(), "MITE units actually delivered to IDQ, including speculative work"),
      ADD_STAT(DSB_UOPS, statistics::units::Count::get(), "DSB units actually delivered to IDQ, including speculative work"),
      ADD_STAT(MS_UOPS, statistics::units::Count::get(), "Microcode units actually delivered to IDQ; SPR121 hardware undercount is not emulated"),
      ADD_STAT(MITE_CYCLES_ANY, statistics::units::Cycle::get(), "Cycles with positive MITE delivery"),
      ADD_STAT(MITE_CYCLES_OK, statistics::units::Cycle::get(), "Cycles with at least six MITE delivery units"),
      ADD_STAT(DSB_CYCLES_ANY, statistics::units::Cycle::get(), "Cycles with positive DSB delivery"),
      ADD_STAT(DSB_CYCLES_OK, statistics::units::Cycle::get(), "Cycles with at least six DSB delivery units"),
      ADD_STAT(MS_CYCLES_ANY, statistics::units::Cycle::get(), "Candidate cycles with an active microcode body and positive IDQ input from any source"),
      ADD_STAT(MS_SOURCE_CYCLES_ANY, statistics::units::Cycle::get(), "Cycles with positive microcode-source IDQ delivery; model diagnostic"),
      ADD_STAT(MS_SOURCE_CYCLES_OK, statistics::units::Cycle::get(),
               "Cycles delivering at least six units from MS itself"),
      ADD_STAT(MS_SWITCHES, statistics::units::Count::get(), "Positive IDQ deliveries entering MS from MITE or DSB"),
      ADD_STAT(knownMicrocodeUnits, statistics::units::Count::get(), "Delivered units with evidence-backed instruction microcode identity"),
      ADD_STAT(inferredMicrocodeUnits, statistics::units::Count::get(), "Delivered units classified by internal functional control alone")
{}

CPU::UopsIssuedStats::UopsIssuedStats(CPU *cpu)
    : statistics::Group(cpu, "UOPS_ISSUED"),
      ADD_STAT(ANY, statistics::units::Count::get(),
               "Scheduler delivery units, including single-member direct results"),
      ADD_STAT(CYCLES, statistics::units::Cycle::get(),
               "Thread cycles with positive scheduler or direct delivery"),
      ADD_STAT(deliveryCyclesGE, statistics::units::Cycle::get(),
               "Thread cycles with at least 2 through 7 IEW delivery units"),
      ADD_STAT(ratSlots, statistics::units::Count::get(),
               "Rename allocation slots, including later squashes"),
      ADD_STAT(ratGroups, statistics::units::Count::get(),
               "Positive allocation charges at Rename"),
      ADD_STAT(ratBypassSlots, statistics::units::Count::get(),
               "Allocation slots on IQ bypass members"),
      ADD_STAT(iqReissues, statistics::units::Count::get(),
               "Repeat IQ issue grants, excluding retained resumes")
{
    deliveryCyclesGE.init(6);
}

CPU::UopsExecutedStats::UopsExecutedStats(CPU *cpu)
    : statistics::Group(cpu, "UOPS_EXECUTED"), owner(cpu),
      ADD_STAT(THREAD, statistics::units::Count::get(),
               "Execution actions that actually started"),
      ADD_STAT(CYCLES_GE_1, statistics::units::Cycle::get(),
               "Cycles with at least one started execution uop"),
      ADD_STAT(CYCLES_GE_2, statistics::units::Cycle::get(),
               "Cycles with at least two started execution uops"),
      ADD_STAT(CYCLES_GE_3, statistics::units::Cycle::get(),
               "Cycles with at least three started execution uops"),
      ADD_STAT(CYCLES_GE_4, statistics::units::Cycle::get(),
               "Cycles with at least four started execution uops"),
      ADD_STAT(STALLS, statistics::units::Cycle::get(),
               "Active-thread cycles without an execution start"),
      ADD_STAT(X87, statistics::units::Count::get(),
               "x87 arithmetic starts excluding stack and data movement helpers"),
      ADD_STAT(unmappedPortActions, statistics::units::Count::get(),
               "Accepted FU actions without a configured physical execution-port identity")
{}

void
CPU::UopsExecutedStats::preDumpStats()
{
    owner->unhaltedClockStats.account();
    const auto cycles = owner->unhaltedClockStats.THREAD.value();
    panic_if(CYCLES_GE_1.value() > cycles, "Execution activity exceeds active thread cycles");
    STALLS = cycles - CYCLES_GE_1.value();
    statistics::Group::preDumpStats();
}

CPU::CycleActivityStats::CycleActivityStats(CPU *cpu)
    : statistics::Group(cpu, "CYCLE_ACTIVITY"), owner(cpu),
      ADD_STAT(STALLS_L1D_MISS, statistics::units::Cycle::get(),
               "No-action cycles with a pending L1D demand read fill"),
      ADD_STAT(STALLS_L2_MISS, statistics::units::Cycle::get(),
               "No-action cycles with a confirmed demand private-L2 miss outstanding"),
      ADD_STAT(STALLS_L3_MISS, statistics::units::Cycle::get(),
               "No-action cycles with a requester-visible demand L3 miss"),
      ADD_STAT(CYCLES_L1D_MISS, statistics::units::Cycle::get(),
               "Cycles with a pending L1D demand read fill"),
      ADD_STAT(modelPacketL1MissCycles, statistics::units::Cycle::get(),
               "Cycles with a confirmed L1D miss before packet response"),
      ADD_STAT(modelLlcLookupStalls, statistics::units::Cycle::get(),
               "No-action cycles after an LLC lookup miss, including peer supply"),
      ADD_STAT(modelHomeReadCycles, statistics::units::Cycle::get(),
               "Cycles from home memory wait to demand-load packet return"),
      ADD_STAT(modelHomeReadStalls, statistics::units::Cycle::get(),
               "No-action cycles with a demand load waiting at home"),
      ADD_STAT(modelKnownReadCycles, statistics::units::Cycle::get(),
               "Cycles with a requester-visible demand L3 miss"),
      ADD_STAT(modelMissingL2Send, statistics::units::Count::get(),
               "Demand memory waits without a matching private L2 send"),
      ADD_STAT(CYCLES_L2_MISS, statistics::units::Cycle::get(),
               "Cycles with a confirmed demand private-L2 miss outstanding"),
      ADD_STAT(CYCLES_MEM_ANY, statistics::units::Cycle::get(),
               "Cycles with a live demand-load request or outstanding packet"),
      ADD_STAT(admittedLoadCycles, statistics::units::Cycle::get(),
               "Cycles with a demand-load packet awaiting response"),
      ADD_STAT(translationWithoutPacket, statistics::units::Cycle::get(),
               "Cycles translating a demand load without a packet in flight"),
      ADD_STAT(localLoadCycles, statistics::units::Cycle::get(),
               "Other live load cycles without a packet or translation"),
      ADD_STAT(unresolvedL1Cycles, statistics::units::Cycle::get(),
               "Cycles with an outstanding cacheable demand load whose L1 outcome is not yet observed"),
      ADD_STAT(noActionUnresolvedL1Cycles, statistics::units::Cycle::get(),
               "No-action cycles with an outstanding cacheable demand load whose L1 outcome is not yet observed"),
      ADD_STAT(acceptedDemandPackets, statistics::units::Count::get(),
               "Demand-load packets accepted by the timing memory port"),
      ADD_STAT(completedDemandPackets, statistics::units::Count::get(),
               "Observed accepted demand-load packets closed by their response"),
      ADD_STAT(squashedDemandResponses, statistics::units::Count::get(),
               "Observed demand-load packet responses received after their instruction was squashed"),
      ADD_STAT(outstandingLoads, statistics::units::Count::get(),
               "Admitted demand-load packets still outstanding at the snapshot"),
      ADD_STAT(outstandingL1Misses, statistics::units::Count::get(),
               "Demand-load packets with confirmed L1 miss still outstanding at the snapshot"),
      ADD_STAT(outstandingL2Misses, statistics::units::Count::get(),
               "Demand-load packets with confirmed L2 miss still outstanding at the snapshot"),
      ADD_STAT(outstandingL3Misses, statistics::units::Count::get(),
               "Demand L3 misses visible to the requester at the snapshot")
{}

void
CPU::CycleActivityStats::demandChange(ThreadID tid, unsigned kind, int change,
                                      Tick notice)
{
    assert(tid < owner->numThreads && kind < demandOutstanding[tid].size() &&
           (change == 1 || change == -1));
    owner->executionActivityStats.account();
    auto &count = demandOutstanding[tid][kind];
    panic_if(change < 0 && count == 0, "Unbalanced outstanding demand observation");
    if (kind == 5) {
        if (notice == MaxTick) {
            if (change > 0)
                ++modelMissingL2Send;
        } else if (change > 0) {
            knownMisses[tid].add(notice);
        } else {
            knownMisses[tid].remove(notice);
        }
    }
    if (change > 0) ++count;
    else --count;
}

void
CPU::CycleActivityStats::preDumpStats()
{
    owner->executionActivityStats.account();
    unsigned loads = 0, l1 = 0, l2 = 0, l3 = 0;
    for (ThreadID tid = 0; tid < owner->numThreads; ++tid) {
        const auto &demand = demandOutstanding[tid];
        l1 += demand[0]; l2 += demand[1]; loads += demand[3];
        l3 += knownMisses[tid].count(owner->clockEdge());
    }
    outstandingLoads = loads;
    outstandingL1Misses = l1;
    outstandingL2Misses = l2;
    outstandingL3Misses = l3;
    statistics::Group::preDumpStats();
}

void
CPU::CycleActivityStats::resetStats()
{
    owner->executionActivityStats.account();
    statistics::Group::resetStats();
}

CPU::FerrerCoherenceStats::FerrerCoherenceStats(CPU *cpu)
    : statistics::Group(cpu, "FERRER_COHERENCE"), owner(cpu),
      ADD_STAT(eligible, statistics::units::Cycle::get(),
               "No-port-action cycles with a demand L2 miss and no memory request pending"),
      ADD_STAT(FwdInv, statistics::units::Cycle::get(), "Eligible cycles attributed to pending invalidations"),
      ADD_STAT(FwdGetX, statistics::units::Cycle::get(), "Eligible cycles attributed to forwarded GetX"),
      ADD_STAT(FwdGetS, statistics::units::Cycle::get(), "Eligible cycles attributed to forwarded GetS"),
      ADD_STAT(Other, statistics::units::Cycle::get(), "Eligible cycles without a selected forwarding phase"),
      ADD_STAT(overlap, statistics::units::Cycle::get(), "Eligible cycles with multiple forwarding classes pending"),
      ADD_STAT(memoryPending, statistics::units::Count::get(), "Memory transactions pending at the snapshot"),
      ADD_STAT(invalidationPending, statistics::units::Count::get(), "Invalidation phases pending at the snapshot"),
      ADD_STAT(getXPending, statistics::units::Count::get(), "Forwarded GetX phases pending at the snapshot"),
      ADD_STAT(getSPending, statistics::units::Count::get(), "Forwarded GetS phases pending at the snapshot")
{}

void
CPU::FerrerCoherenceStats::change(ThreadID tid, unsigned kind, int delta)
{
    assert(tid < owner->numThreads && kind < 4 && (delta == 1 || delta == -1));
    owner->executionActivityStats.account();
    auto &count = outstanding[tid][kind];
    panic_if(delta < 0 && !count, "Unbalanced Ferrer coherence phase");
    if (delta > 0) ++count;
    else --count;
}

void
CPU::FerrerCoherenceStats::preDumpStats()
{
    owner->executionActivityStats.account();
    std::array<unsigned, 4> count{};
    for (const auto &thread : outstanding)
        for (unsigned i = 0; i < count.size(); ++i) count[i] += thread[i];
    memoryPending = count[0]; invalidationPending = count[1];
    getXPending = count[2]; getSPending = count[3];
    statistics::Group::preDumpStats();
}

void
CPU::FerrerCoherenceStats::resetStats()
{
    owner->executionActivityStats.account();
    statistics::Group::resetStats();
}

CPU::UopsDispatchedStats::UopsDispatchedStats(CPU *cpu)
    : statistics::Group(cpu, "UOPS_DISPATCHED"),
      ADD_STAT(PORT_0, statistics::units::Count::get(), "Actions accepted on port 0"),
      ADD_STAT(PORT_1, statistics::units::Count::get(), "Actions accepted on port 1"),
      ADD_STAT(PORT_2_3_10, statistics::units::Count::get(), "Actions accepted on ports 2, 3, 10"),
      ADD_STAT(PORT_4_9, statistics::units::Count::get(), "Actions accepted on ports 4, 9"),
      ADD_STAT(PORT_5_11, statistics::units::Count::get(), "Actions accepted on ports 5, 11"),
      ADD_STAT(PORT_6, statistics::units::Count::get(), "Actions accepted on port 6"),
      ADD_STAT(PORT_7_8, statistics::units::Count::get(), "Actions accepted on ports 7, 8")
{}

CPU::RsStats::RsStats(CPU *cpu)
    : statistics::Group(cpu, "RS"), owner(cpu),
      ADD_STAT(EMPTY, statistics::units::Cycle::get(),
               "Active-thread cycles with no resident IQ record, observed after dispatch and before scheduling"),
      ADD_STAT(EMPTY_COUNT, statistics::units::Count::get(),
               "Ends of sampled empty resident-IQ periods while the thread remains active"),
      ADD_STAT(modelEmptyStarts, statistics::units::Count::get(),
               "Starts of sampled empty resident-IQ periods while the thread remains active"),
      ADD_STAT(modelEmptyActive, statistics::units::Count::get(),
               "Active threads with a sampled empty resident IQ at the snapshot"),
      ADD_STAT(modelEmptyStoreFull, statistics::units::Cycle::get(),
               "Cycles with no resident IQ record while the modeled store resources are full")
{}

void
CPU::RsStats::preDumpStats()
{
    owner->executionActivityStats.account();
    unsigned active = 0;
    for (ThreadID tid = 0; tid < owner->numThreads; ++tid) {
        const auto &sample = owner->executionActivityStats.samples[tid];
        if (owner->unhaltedClockStats.running[tid] && sample.rsStateKnown &&
            !sample.lastAccountedRsNonempty)
            ++active;
    }
    modelEmptyActive = active;
    statistics::Group::preDumpStats();
}

CPU::ExecutionActivityStats::ExecutionActivityStats(CPU *cpu)
    : statistics::Group(cpu, "EXE_ACTIVITY"), owner(cpu),
      ADD_STAT(PORTS_UTIL_1, statistics::units::Cycle::get(),
               "Candidate cycles with exactly one port action and nonempty resident RS"),
      ADD_STAT(PORTS_UTIL_2, statistics::units::Cycle::get(),
               "Candidate cycles with exactly two port actions and nonempty resident RS"),
      ADD_STAT(PORTS_UTIL_3, statistics::units::Cycle::get(),
               "Candidate cycles with exactly three port actions and nonempty resident RS"),
      ADD_STAT(PORTS_UTIL_4, statistics::units::Cycle::get(),
               "Candidate cycles with exactly four port actions and nonempty resident RS"),
      ADD_STAT(rsEmptyNoActionCycles, statistics::units::Cycle::get(),
               "Active cycles with empty resident RS and no port action"),
      ADD_STAT(rsNonemptyNoActionCycles, statistics::units::Cycle::get(),
               "Active cycles with resident RS records but no port action"),
      ADD_STAT(BOUND_ON_LOADS, statistics::units::Cycle::get(),
               "No-port-action candidate cycles with a demand load in translation, admission, response or completion"),
      ADD_STAT(BOUND_ON_STORES, statistics::units::Cycle::get(),
               "No-port-action candidate cycles with full store resources and no demand load in flight"),
      ADD_STAT(EXE_BOUND_0_PORTS, statistics::units::Cycle::get(),
               "No-port-action cycles with resident RS records, no demand load stage and available store capacity"),
      ADD_STAT(noActionLoadCompletionOnlyCycles, statistics::units::Cycle::get(),
               "Stalled cycles with only completed demand data outstanding"),
      ADD_STAT(noActionFullStoreCycles, statistics::units::Cycle::get(),
               "Stalled cycles with a full store buffer including overlap"),
      ADD_STAT(fullStoreNoResponse, statistics::units::Cycle::get(),
               "Full store resource stalls without a load response wait"),
      ADD_STAT(loadTranslationCycles, statistics::units::Cycle::get(),
               "Observed cycles with a live demand-load timing translation"),
      ADD_STAT(loadAdmissionCycles, statistics::units::Cycle::get(),
               "Observed cycles with a translated demand load awaiting request admission"),
      ADD_STAT(loadResponseCycles, statistics::units::Cycle::get(),
               "Observed cycles with an accepted demand-load packet awaiting response"),
      ADD_STAT(loadCompletionCycles, statistics::units::Cycle::get(),
               "Observed cycles with returned load data awaiting functional completion"),
      ADD_STAT(noActionLoadTranslationCycles, statistics::units::Cycle::get(),
               "No-port-action cycles overlapping load translation; stages may overlap"),
      ADD_STAT(noActionLoadAdmissionCycles, statistics::units::Cycle::get(),
               "No-port-action cycles overlapping load admission wait; stages may overlap"),
      ADD_STAT(noActionLoadResponseCycles, statistics::units::Cycle::get(),
               "No-port-action cycles overlapping load response wait; stages may overlap"),
      ADD_STAT(noActionLoadCompletionCycles, statistics::units::Cycle::get(),
               "No-port-action cycles overlapping load completion wait; stages may overlap"),
      ADD_STAT(noActionLoadOperandWaitCycles, statistics::units::Cycle::get(),
               "No-port-action cycles with a resident demand load awaiting a source operand before request installation"),
      ADD_STAT(noActionLoadOperandOnlyCycles, statistics::units::Cycle::get(),
               "No-port-action load operand wait cycles with no installed demand request in progress"),
      ADD_STAT(noActionLoadStoreAddressWaitCycles, statistics::units::Cycle::get(),
               "No-port-action cycles with a retained load request waiting for an older store address")
{}

void
CPU::ExecutionActivityStats::account()
{
    const uint64_t now = uint64_t(owner->curCycle());
    if (valid && now == lastCycle)
        return;
    // The last real edge sampled the queues after dispatch. Its later
    // grants, accepts and retirements are first visible on the next edge.
    if (owner->parked && valid && lastCycle == owner->parkedAt &&
        now > lastCycle) {
        accountUntil(lastCycle + 1);
        samples[0].queues = parkedQueues;
    }
    accountUntil(now);
}

void
CPU::ExecutionActivityStats::accountUntil(uint64_t now)
{
    if (valid && now > lastCycle) {
        const uint64_t elapsed = now - lastCycle;
        for (ThreadID tid = 0; tid < owner->numThreads; ++tid) {
            auto &sample = samples[tid];
            const auto &queues = sample.queues;
            if (owner->unhaltedClockStats.running[tid]) {
                if (sample.rsStateKnown && !sample.lastAccountedRsNonempty &&
                    queues.nonempty)
                    ++owner->rsStats.EMPTY_COUNT;
                if (sample.rsStateKnown && sample.lastAccountedRsNonempty &&
                    !queues.nonempty)
                    ++owner->rsStats.modelEmptyStarts;
                sample.rsStateKnown = true;
                sample.lastAccountedRsNonempty = queues.nonempty;
                const uint64_t stalled = elapsed - (sample.actions ? 1 : 0);
                const auto &demand = owner->cycleActivityStats.demandOutstanding[tid];
                auto &ferrer = owner->ferrerCoherenceStats;
                const auto &phase = ferrer.outstanding[tid];
                if (ferrer.collect && demand[1] && !phase[0]) {
                    ferrer.eligible += stalled;
                    if (phase[1]) ferrer.FwdInv += stalled;
                    else if (phase[2]) ferrer.FwdGetX += stalled;
                    else if (phase[3]) ferrer.FwdGetS += stalled;
                    else ferrer.Other += stalled;
                    if (unsigned(bool(phase[1])) + unsigned(bool(phase[2])) +
                        unsigned(bool(phase[3])) > 1) ferrer.overlap += stalled;
                }
                auto &activity = owner->cycleActivityStats;
                if (demand[0])
                    activity.modelPacketL1MissCycles += elapsed;
                if (activity.observedL1Fill.value_or(demand[0] != 0)) {
                    activity.CYCLES_L1D_MISS += elapsed;
                    activity.STALLS_L1D_MISS += stalled;
                }
                if (demand[1]) {
                    owner->cycleActivityStats.CYCLES_L2_MISS += elapsed;
                    owner->cycleActivityStats.STALLS_L2_MISS += stalled;
                }
                if (demand[2])
                    activity.modelLlcLookupStalls += stalled;
                if (demand[5]) {
                    activity.modelHomeReadCycles += elapsed;
                    activity.modelHomeReadStalls += stalled;
                    // A skipped range can straddle the notice. Only its
                    // first edge can contain an action, so the visible and
                    // no-action suffixes overlap for the shorter length.
                    const auto visible = activity.knownMisses[tid].overlap(
                        lastCycle, now, owner->clockPeriod());
                    activity.modelKnownReadCycles += visible;
                    activity.STALLS_L3_MISS += std::min(stalled, visible);
                }
                // Track the union. A split or detached packet can overlap
                // another translation and can outlive its LQ entry.
                if (activity.collectDemandEvents &&
                    (demand[3] || queues.loadStages)) {
                    activity.CYCLES_MEM_ANY += elapsed;
                    if (demand[3])
                        activity.admittedLoadCycles += elapsed;
                    else if (queues.loadStages & LSQ::LoadTranslationStage)
                        activity.translationWithoutPacket += elapsed;
                    else
                        activity.localLoadCycles += elapsed;
                }
                if (demand[4]) {
                    owner->cycleActivityStats.unresolvedL1Cycles += elapsed;
                    owner->cycleActivityStats.noActionUnresolvedL1Cycles += stalled;
                }
                if (queues.loadStages) BOUND_ON_LOADS += stalled;
                if (queues.loadStages == LSQ::LoadCompletionStage)
                    noActionLoadCompletionOnlyCycles += stalled;
                if (queues.storesFull) {
                    noActionFullStoreCycles += stalled;
                    if (!queues.loadStages) BOUND_ON_STORES += stalled;
                    if (!(queues.loadStages & LSQ::LoadResponseStage))
                        fullStoreNoResponse += stalled;
                } else if (queues.nonempty && !queues.loadStages) {
                    EXE_BOUND_0_PORTS += stalled;
                }
                if (queues.loadStages & LSQ::LoadTranslationStage) {
                    noActionLoadTranslationCycles += stalled;
                    loadTranslationCycles += elapsed;
                }
                if (queues.loadStages & LSQ::LoadAdmissionStage) {
                    noActionLoadAdmissionCycles += stalled;
                    loadAdmissionCycles += elapsed;
                }
                if (queues.loadStages & LSQ::LoadResponseStage) {
                    noActionLoadResponseCycles += stalled;
                    loadResponseCycles += elapsed;
                }
                if (queues.loadStages & LSQ::LoadCompletionStage) {
                    noActionLoadCompletionCycles += stalled;
                    loadCompletionCycles += elapsed;
                }
                if (queues.loadStages & LSQ::LoadStoreAddressWaitStage)
                    noActionLoadStoreAddressWaitCycles += stalled;
                if (queues.loadOperandWait) {
                    noActionLoadOperandWaitCycles += stalled;
                    if (!queues.loadStages)
                        noActionLoadOperandOnlyCycles += stalled;
                }
                if (!queues.nonempty) {
                    owner->rsStats.EMPTY += elapsed;
                    if (queues.storesFull)
                        owner->rsStats.modelEmptyStoreFull += elapsed;
                    rsEmptyNoActionCycles += stalled;
                } else {
                    if (!sample.actions) ++rsNonemptyNoActionCycles;
                    switch (sample.actions) {
                      case 1: ++PORTS_UTIL_1; break;
                      case 2: ++PORTS_UTIL_2; break;
                      case 3: ++PORTS_UTIL_3; break;
                      case 4: ++PORTS_UTIL_4; break;
                    }
                    // With no CPU tick or action the saved residency remains
                    // unchanged. No unsampled port actions are invented.
                    rsNonemptyNoActionCycles += elapsed - 1;
                }
            } else {
                sample.rsStateKnown = false;
            }
            sample.actions = 0;
        }
    }
    lastCycle = now;
    valid = true;
}

CPU::ExecutionActivityStats::Residency
CPU::ExecutionActivityStats::residency(ThreadID tid) const
{
    auto &lsq = owner->iew.ldstQueue;
    return {lsq.demandLoadStages(tid),
            owner->iew.instQueue.getResidentCount(tid) != 0,
            owner->collectLoadOperandWait && lsq.hasDemandLoadOperandWait(tid),
            lsq.numFreeStoreEntries(tid) == 0};
}

void
CPU::ExecutionActivityStats::observe()
{
    account();
    for (ThreadID tid = 0; tid < owner->numThreads; ++tid)
        samples[tid].queues = residency(tid);
}

void
CPU::ExecutionActivityStats::action(ThreadID tid)
{
    account();
    ++samples.at(tid).actions;
}

void
CPU::ExecutionActivityStats::preDumpStats()
{
    account();
    statistics::Group::preDumpStats();
}

void
CPU::ExecutionActivityStats::resetStats()
{
    account();
    statistics::Group::resetStats();
    for (auto &sample : samples) sample.actions = 0;
}

CPU::DividerStats::DividerStats(CPU *cpu)
    : statistics::Group(cpu, "ARITH"), owner(cpu),
      ADD_STAT(IDIV_ACTIVE, statistics::units::Cycle::get(),
               "Integer arithmetic-active cycles, excluding output publication and ending early on cancellation"),
      ADD_STAT(FPDIV_ACTIVE, statistics::units::Cycle::get(),
               "Union of admitted floating divide or square-root arithmetic-active intervals"),
      ADD_STAT(DIV_ACTIVE, statistics::units::Cycle::get(),
               "Union of integer and floating divide busy intervals; concurrent units count once")
{}

void
CPU::DividerStats::account()
{
    const uint64_t now = uint64_t(owner->curCycle());
    const uint64_t elapsed = now - lastCycle;
    if (integerBusy) IDIV_ACTIVE += elapsed;
    if (floatingBusy) FPDIV_ACTIVE += elapsed;
    if (integerBusy || floatingBusy) DIV_ACTIVE += elapsed;
    lastCycle = now;
}

void
CPU::DividerStats::start(bool floating)
{
    account();
    ++(floating ? floatingBusy : integerBusy);
}

void
CPU::DividerStats::finish(bool floating)
{
    account();
    auto &busy = floating ? floatingBusy : integerBusy;
    panic_if(!busy, "Divider completion without a busy operation");
    --busy;
}

void
CPU::DividerStats::preDumpStats()
{
    account();
    statistics::Group::preDumpStats();
}

void
CPU::DividerStats::resetStats()
{
    account();
    statistics::Group::resetStats();
}

void
CPU::recordFrontendDelivery(FrontendSource source, unsigned units, uint64_t cycle)
{
    if (units) {
        if (source == FrontendSource::Microcode && idqStats.haveSource &&
            (idqStats.previousSource == FrontendSource::Mite ||
             idqStats.previousSource == FrontendSource::Dsb))
            ++idqStats.MS_SWITCHES;
        idqStats.previousSource = source;
        idqStats.haveSource = true;
    }
    if (!units) return;
    statistics::Scalar *total, *any, *ok = nullptr;
    ActionCycle *activity;
    if (source == FrontendSource::Mite) {
        total = &idqStats.MITE_UOPS;
        any = &idqStats.MITE_CYCLES_ANY;
        ok = &idqStats.MITE_CYCLES_OK;
        activity = &idqStats.activity[0];
    } else if (source == FrontendSource::Dsb) {
        total = &idqStats.DSB_UOPS;
        any = &idqStats.DSB_CYCLES_ANY;
        ok = &idqStats.DSB_CYCLES_OK;
        activity = &idqStats.activity[1];
    } else {
        total = &idqStats.MS_UOPS;
        any = &idqStats.MS_SOURCE_CYCLES_ANY;
        ok = &idqStats.MS_SOURCE_CYCLES_OK;
        activity = &idqStats.activity[2];
    }
    const unsigned before = activity->add(cycle, units);
    *total += units;
    if (!before) ++*any;
    if (ok && before < 6 && activity->units >= 6) ++*ok;
}

void
CPU::recordAllocatedUops(unsigned count, const DynInstPtr &inst)
{
    if (!count) return;
    uopsIssuedStats.ratSlots += count;
    ++uopsIssuedStats.ratGroups;
    if (inst->bypassesIQ()) uopsIssuedStats.ratBypassSlots += count;
    recoveryStats.allocated(inst);
}

void
CPU::recordExecutionStart(const DynInstPtr &inst)
{
    const ThreadID tid = inst->threadNumber;
    assert(tid < numThreads);
    const auto &architecture = inst->macroop ? inst->macroop : inst->staticInst;
    ++uopsExecutedStats.THREAD;
    if (!inst->notAnInst() && architecture->isArchitecturalX87()) {
        // FLD1/FSTP and memory FLD/FSTP controls have zero X87 events.
        // Movfp80 can carry FloatAddOp, so test the architectural form too.
        const auto &x86 = static_cast<const X86ISA::X86StaticInst &>(*architecture);
        switch (x86.machInst.iclass) {
          case XED_ICLASS_FLD:
          case XED_ICLASS_FLD1:
          case XED_ICLASS_FST:
          case XED_ICLASS_FSTP:
            break;
          default:
            if (inst->opClass() == FloatAddOp || inst->opClass() == FloatMultOp ||
                inst->opClass() == FloatDivOp || inst->opClass() == FloatSqrtOp ||
                inst->opClass() == FloatCmpOp)
                ++uopsExecutedStats.X87;
        }
    }
    auto &activity = uopsExecutedStats.activity.at(tid);
    const unsigned before = activity.add(uint64_t(curCycle()), 1);
    if (before == 0) ++uopsExecutedStats.CYCLES_GE_1;
    if (before == 1) ++uopsExecutedStats.CYCLES_GE_2;
    if (before == 2) ++uopsExecutedStats.CYCLES_GE_3;
    if (before == 3) ++uopsExecutedStats.CYCLES_GE_4;
}

void
CPU::recordPortGrant(const DynInstPtr &inst, int port)
{
    executionActivityStats.action(inst->threadNumber);
    const auto &architecture = inst->macroop ? inst->macroop : inst->staticInst;
    const auto op = inst->opClass();
    const bool fp_action = op == FloatAddOp || op == SimdFloatAddOp ||
        op == FloatMultOp || op == SimdFloatMultOp ||
        op == FloatDivOp || op == SimdFloatDivOp ||
        op == FloatSqrtOp || op == SimdFloatSqrtOp ||
        op == X86FloatSqrt32Op || op == X86FloatSqrt64Op ||
        op == SimdFloatCmpOp || op == SimdFloatAluOp;
    if (!inst->notAnInst() && architecture->sseArithmeticKind() && fp_action) {
        switch (port) {
          case -1: ++fpDispatchedStats.unmappedActions; break;
          case 0: ++fpDispatchedStats.PORT_0; break;
          case 1: ++fpDispatchedStats.PORT_1; break;
          case 5: ++fpDispatchedStats.PORT_5; break;
        }
    }
    if (inst->isDataPrefetch()) {
        switch (architecture->softwarePrefetchKind()) {
          case 1: ++softwarePrefetchStats.NTA; break;
          case 2: ++softwarePrefetchStats.T0; break;
          case 3: ++softwarePrefetchStats.T1_T2; break;
          case 4: ++softwarePrefetchStats.PREFETCHW; break;
          default: break;
        }
        if (architecture->softwarePrefetchKind()) {
            ++softwarePrefetchStats.ANY;
            if (inst->softwarePrefetchActionSeen)
                ++softwarePrefetchStats.modelRepeatedActions;
            else {
                inst->softwarePrefetchActionSeen = true;
                ++softwarePrefetchStats.modelFirstActions;
            }
        }
    }
    switch (port) {
      case -1: ++uopsExecutedStats.unmappedPortActions; break;
      case 0: ++uopsDispatchedStats.PORT_0; break;
      case 1: ++uopsDispatchedStats.PORT_1; break;
      case 2: case 3: case 10: ++uopsDispatchedStats.PORT_2_3_10; break;
      case 4: case 9: ++uopsDispatchedStats.PORT_4_9; break;
      case 5: case 11: ++uopsDispatchedStats.PORT_5_11; break;
      case 6: ++uopsDispatchedStats.PORT_6; break;
      case 7: case 8: ++uopsDispatchedStats.PORT_7_8; break;
      default: panic("Invalid SPR execution port %d", port);
    }
}

void
CPU::recordRetiredUops(const DynInstPtr &inst)
{
    const ThreadID tid = inst->threadNumber;
    assert(tid < numThreads);
    if (inst->notAnInst()) return;
    auto &pending = pendingRetirement.at(tid);
    pending.key = inst->retirementKey();
    ++pending.members;
    const auto &architecture = inst->macroop ? inst->macroop : inst->staticInst;
    const unsigned retired_units = inst->stageDemand.retirementUops;
    const auto ordering = orderingRetirement(orderingForm(*this, *architecture));
    if (retired_units && !architecture->isArchitecturalPortIO() &&
        (inst->isLoad() || inst->isStore() || inst->isAtomic() || inst->isDataPrefetch())) {
        memoryUopRetiredStats.ANY += retired_units;
        if (inst->isDataPrefetch()) memoryUopRetiredStats.modelPrefetch += retired_units;
        else if (inst->isAtomic()) memoryUopRetiredStats.modelAtomic += retired_units;
        else if (inst->isStore()) memoryUopRetiredStats.modelStore += retired_units;
        else memoryUopRetiredStats.modelLoad += retired_units;
    }
    // Attribute work to the retiring member, including progress before
    // a snapshot or interrupt. Zero-unit helpers can trail the last
    // charged member (e.g. the control transfer of a direct call).
    if (retired_units) {
        pending.retiredUops = true;
        bool last = !inst->isMicroop() || inst->isLastMicroop();
        if (!last && inst->macroop) {
            const auto count = architecture->functionalMicroops();
            auto next = inst->pcState().microPC() + 1;
            if (next < count) {
                const auto group = instructionMemberGroup(
                    architecture.get(), next - 1, false);
                next = group.first + group.count;
                while (next < count) {
                    const auto &d = architecture->fetchMicroop(next)->memberDemand;
                    if (!d || d->retirementUops) break;
                    ++next;
                }
                last = next == count;
            }
        }
        uopsRetiredStats.HEAVY += retired_units - unsigned(last);
        if (!ordering.msUnits && inst->frontendMicrocode)
            uopsRetiredStats.MS += retired_units;
    }
    const auto role = inst->staticInst->microopRole();
    if (inst->repOrdinaryProgress())
        ++instRetiredStats.repOrdinaryElements;
    if (role == MicroopRole::RepProgress ||
        role == MicroopRole::RepProgressPiece ||
        role == MicroopRole::RepProgressLine) {
        for (int i = 0; i < inst->numSrcRegs(); ++i) {
            if (inst->srcRegIdx(i) != X86ISA::int_reg::Rcx)
                continue;
            for (int j = 0; j < inst->numDestRegs(); ++j) {
                if (inst->destRegIdx(j) != X86ISA::int_reg::Rcx)
                    continue;
                const auto before = inst->getRegOperand(inst->staticInst.get(), i);
                const auto after = getReg(inst->renamedDestIdx(j), tid);
                // A masked short-string fragment does not advance RCX.
                if (after == before)
                    break;
                ++instRetiredStats.repProgressUpdates;
                instRetiredStats.repProgressElements += before - after;
                if (role == MicroopRole::RepProgressLine && before - after == 64)
                    ++instRetiredStats.repAdditionalCopyLines;
                break;
            }
            break;
        }
    }
    pending.dsbMiss |= inst->frontendDsbMiss;
    pending.emptyDeliveryGap = std::max(pending.emptyDeliveryGap,
                                        inst->frontendEmptyDeliveryGap);
    if (inst->frontendDsbMissExposed)
        pending.dsbMissExposed = inst->frontendDsbMissExposed;
    if (inst->retirementGroupEnd()) {
        ++uopsRetiredStats.completedGroups;
        const unsigned slots = inst->retirementSlots();
        uopsRetiredStats.SLOTS += slots;
        if (slots) {
            auto &s = uopsRetiredStats;
            if (!s.activity.at(tid).add(uint64_t(curCycle()), slots))
                ++s.CYCLES;
        }
        pending.key = 0;
        pending.members = 0;
    }
    if (!inst->isMicroop() || inst->isLastMicroop()) {
        uopsRetiredStats.MS += ordering.msUnits;
        memoryUopRetiredStats.ANY += ordering.memoryUnits;
        if (architecture->isArchitecturalLfence())
            ++misc2RetiredStats.LFENCE;
        if (architecture->isArchitecturalPause())
            ++unhaltedClockStats.PAUSE_INST;
        if (architecture->softwarePrefetchKind())
            ++softwarePrefetchStats.modelRetiredHints;
        if (pending.dsbMiss) ++frontendRetiredStats.ANY_DSB_MISS;
        if (pending.dsbMissExposed && *pending.dsbMissExposed)
            ++frontendRetiredStats.DSB_MISS;
        pending.dsbMiss = false;
        pending.dsbMissExposed.reset();
        if (ordering.msFlow || architecture->usesMicrocodeService())
            ++frontendRetiredStats.MS_FLOWS;
        const unsigned gap = pending.emptyDeliveryGap;
        if (gap >= 1) ++frontendRetiredStats.LATENCY_GE_1;
        if (gap >= 2) ++frontendRetiredStats.LATENCY_GE_2;
        if (gap >= 4) ++frontendRetiredStats.LATENCY_GE_4;
        if (gap >= 8) ++frontendRetiredStats.LATENCY_GE_8;
        if (gap >= 16) ++frontendRetiredStats.LATENCY_GE_16;
        if (gap >= 32) ++frontendRetiredStats.LATENCY_GE_32;
        if (gap >= 64) ++frontendRetiredStats.LATENCY_GE_64;
        if (gap >= 128) ++frontendRetiredStats.LATENCY_GE_128;
        if (gap >= 256) ++frontendRetiredStats.LATENCY_GE_256;
        if (gap >= 512) ++frontendRetiredStats.LATENCY_GE_512;
        pending.emptyDeliveryGap = 0;
        const unsigned fp = architecture->sseArithmeticKind();
        if (fp) {
            switch (fp) {
              case 1: ++fpArithmeticStats.SCALAR_DOUBLE; break;
              case 2: ++fpArithmeticStats.SCALAR_SINGLE; break;
              case 3: ++fpArithmeticStats.PACKED_128B_DOUBLE; break;
              case 4: ++fpArithmeticStats.PACKED_128B_SINGLE; break;
            }
            if (fp <= 2) ++fpArithmeticStats.SCALAR;
            else ++fpArithmeticStats.VECTOR;
            if (fp == 4) ++fpArithmeticStats.FOUR_FLOPS;
            const uint64_t mxcsr = tcBase(tid)->readMiscRegNoEffect(X86ISA::misc_reg::Mxcsr);
            if ((mxcsr & 0x8040) == 0x8040) ++fpArithmeticStats.mxcsrDazFtz;
            else ++fpArithmeticStats.mxcsrOther;
        }
        if (architecture->isSseIntegerAddSub128()) {
            ++integerVectorRetiredStats.ADD_128;
            ++integerVectorRetiredStats.BIT_128;
        }
        pending.retiredUops = false;
    }
}

void
CPU::discardRetirement(ThreadID tid, bool fault)
{
    auto &pending = pendingRetirement.at(tid);
    if (pending.members) {
        ++uopsRetiredStats.interruptedGroups;
        if (fault) ++uopsRetiredStats.faultInterruptedGroups;
    }
    if (pending.retiredUops)
        ++uopsRetiredStats.interruptedInstructions;
    pending = {};
}

CPU::BranchMispStats::BranchMispStats(CPU *cpu)
    : statistics::Group(cpu, "BR_MISP_RETIRED"),
      ADD_STAT(ALL_BRANCHES, statistics::units::Count::get(), "Retired execution-stage address mismatches and unresolved-target near return direction misses"),
      ADD_STAT(COND, statistics::units::Count::get(), "Retired conditional branches with execution-stage address mismatch"),
      ADD_STAT(INDIRECT, statistics::units::Count::get(), "Retired near indirect mismatches excluding TSX"),
      ADD_STAT(RET, statistics::units::Count::get(), "Retired return mismatches detected at execution"),
      ADD_STAT(COND_TAKEN, statistics::units::Count::get(), "Retired taken conditional execution-stage mismatches"),
      ADD_STAT(COND_NTAKEN, statistics::units::Count::get(), "Retired non-taken conditional execution-stage mismatches"),
      ADD_STAT(INDIRECT_CALL, statistics::units::Count::get(), "Retired near indirect CALL execution-stage mismatches"),
      ADD_STAT(NEAR_TAKEN, statistics::units::Count::get(), "Retired taken near branch execution-stage mismatches")
{}

void
CPU::recordBranchRetirement(const DynInstPtr &inst)
{
    if (inst->notAnInst()) return;
    auto &pending = pendingBranchRetirement.at(inst->threadNumber);
    if (inst->executionBranchResolved) {
        pending.resolved = true;
        pending.taken = inst->executionBranchTaken;
        pending.mispredicted |= inst->executionBranchMispredicted;
    }
    if (inst->isMicroop() && !inst->isLastMicroop()) return;
    const auto facts = pending;
    pending = {};
    const auto &group = inst->allocationGroup;
    if (group && group->branchProducer && group->branch == inst->seqNum)
        ++instRetiredStats.MACRO_FUSED;
    const auto &op = inst->macroop ? inst->macroop : inst->staticInst;
    if (!op->isArchitecturalBranch()) return;
    ++branchInstStats.ALL_BRANCHES;
    const bool conditional = op->isArchitecturalConditionalBranch();
    const bool far = op->isArchitecturalFarBranch();
    const bool call = op->isArchitecturalNearCall();
    const bool callToNext = op->isDirectCallToNextInstruction();
    const bool indirect = op->isArchitecturalNearIndirectBranch();
    const bool near_return = op->isArchitecturalNearReturn();
    if (conditional) {
        ++branchInstStats.COND;
        if (facts.resolved) {
            if (facts.taken) ++branchInstStats.COND_TAKEN;
            else ++branchInstStats.COND_NTAKEN;
        }
    }
    if (!facts.resolved) ++branchInstStats.unresolvedDirection;
    if (call && !callToNext) ++branchInstStats.NEAR_CALL;
    if (far) ++branchInstStats.FAR_BRANCH;
    else if (!callToNext && facts.resolved && facts.taken) ++branchInstStats.NEAR_TAKEN;
    if (indirect) ++branchInstStats.INDIRECT;
    if (near_return) ++branchInstStats.NEAR_RETURN;
    // A near RET may pop the fall-through PC. With no predicted target
    // Commit still recovers on the taken mismatch reported by IEW. Count
    // that resolution once, even though the two addresses compare equal.
    const bool return_direction_miss = near_return &&
        inst->predictionResolutionSent && inst->executionBranchResolved &&
        inst->executionBranchTaken && !inst->readPredTaken();
    if (!facts.mispredicted && !return_direction_miss) return;
    ++branchMispStats.ALL_BRANCHES;
    if (conditional) {
        ++branchMispStats.COND;
        if (facts.taken) ++branchMispStats.COND_TAKEN;
        else ++branchMispStats.COND_NTAKEN;
    }
    if (!far && !callToNext && facts.taken) ++branchMispStats.NEAR_TAKEN;
    if (call && indirect) ++branchMispStats.INDIRECT_CALL;
    // TODO: Intel's INDIRECT event also covers TSX aborts; the current model
    // reports only ordinary near-indirect branch mismatches.
    if (indirect) ++branchMispStats.INDIRECT;
    if (near_return) ++branchMispStats.RET;
}

CPU::UnhaltedClockStats::UnhaltedClockStats(CPU *cpu)
    : statistics::Group(cpu, "CPU_CLK_UNHALTED"), owner(cpu),
      ADD_STAT(THREAD, statistics::units::Cycle::get(),
               "Cycles while an O3 thread is active, including unscheduled cycles"),
      ADD_STAT(REF_TSC, statistics::units::Cycle::get(),
               "Active O3 thread reference-clock cycles, where the ISA exposes a reference clock"),
      ADD_STAT(PAUSE_INST, statistics::units::Count::get(),
               "Retired architectural PAUSE instructions, independent of admission delay"),
      ADD_STAT(PAUSE, statistics::units::Cycle::get(),
               "Active PAUSE service edges, excluding startup and cancelled waits")
{}

void
CPU::UnhaltedClockStats::account()
{
    const uint64_t now = uint64_t(owner->curCycle());
    const Tick tick = curTick();
    for (ThreadID tid = 0; tid < owner->numThreads; ++tid) {
        owner->uopsRetiredStats.sample(tid, now);
        if (running[tid]) {
            const uint64_t elapsed = now - lastCycle[tid];
            THREAD += elapsed;
            uint64_t begin_ref, end_ref;
            if (owner->isa[tid]->referenceClockCycles(lastTick[tid], begin_ref) &&
                owner->isa[tid]->referenceClockCycles(tick, end_ref))
                REF_TSC += end_ref - begin_ref;
        }
        lastCycle[tid] = now;
        lastTick[tid] = tick;
    }
}

void
CPU::UnhaltedClockStats::setActive(ThreadID tid, bool value)
{
    account();
    owner->executionActivityStats.account();
    if (running.at(tid) != value)
        owner->executionActivityStats.samples.at(tid).rsStateKnown = false;
    running.at(tid) = value;
}

void
CPU::UnhaltedClockStats::preDumpStats()
{
    account();
    statistics::Group::preDumpStats();
}

void
CPU::UnhaltedClockStats::resetStats()
{
    account();
    statistics::Group::resetStats();
}

CPU::TmaStats::TmaStats(CPU *cpu, unsigned allocation_width)
    : statistics::Group(cpu, "tma"), owner(cpu), width(allocation_width),
      ADD_STAT(slots, statistics::units::Count::get(), "Model allocation slots"),
      ADD_STAT(retiring, statistics::units::Count::get(),
               "Window-allocated slots confirmed retired before the snapshot"),
      ADD_STAT(badSpeculation, statistics::units::Count::get(),
               "Discarded speculative slots and recovery bubbles"),
      ADD_STAT(frontendBound, statistics::units::Count::get(),
               "Unfilled slots with no determined backend block or speculation recovery"),
      ADD_STAT(backendBound, statistics::units::Count::get(),
               "Unfilled slots blocked by backend resources"),
      ADD_STAT(pending, statistics::units::Count::get(),
               "Window allocations still in flight at the snapshot"),
      ADD_STAT(otherSquashes, statistics::units::Count::get(),
               "Window allocations discarded for a non-speculation reason"),
      ADD_STAT(unknownSquashes, statistics::units::Count::get(),
               "Window allocations discarded without a confirmed speculation cause"),
      ADD_STAT(unattributed, statistics::units::Count::get(),
               "Empty slots with an unknown or overlapping cause"),
      ADD_STAT(carryInRetired, statistics::units::Count::get(),
               "Pre-window allocation units retired within the window"),
      ADD_STAT(allocatedOps, statistics::units::Count::get(),
               "Functional operations accepted in the measured window"),
      ADD_STAT(fusedPairs, statistics::units::Count::get(),
               "Flag producer/Jcc groups formed by the frontend and allocated"),
      ADD_STAT(branchSquashedAllocations, statistics::units::Count::get(),
               "Window allocation units squashed by branch recovery; excludes recovery bubbles"),
      ADD_STAT(branchRecoveryEmpty, statistics::units::Count::get(),
               "Recovery empty units with an accepted architectural branch cause"),
      ADD_STAT(frontendOnlyEmpty, statistics::units::Count::get(),
               "Empty allocation units when no candidate and no backend block were observed"),
      ADD_STAT(backendOnlyEmpty, statistics::units::Count::get(),
               "Empty allocation units with a backend block and an available candidate"),
      ADD_STAT(overlapEmpty, statistics::units::Count::get(),
               "Empty allocation units with both no candidate and a backend block"),
      ADD_STAT(recoveryEmpty, statistics::units::Count::get(),
               "Empty allocation units during an accepted clear/resteer episode"),
      ADD_STAT(unknownEmpty, statistics::units::Count::get(),
               "Observed empty allocation units with no exclusive cause")
{}

void
CPU::TmaStats::emptySlots(uint64_t count, EmptyReason reason)
{
    slots += count;
    switch (reason) {
      case EmptyReason::Frontend:
        frontendBound += count;
        frontendOnlyEmpty += count;
        break;
      case EmptyReason::Backend:
        backendBound += count;
        backendOnlyEmpty += count;
        break;
      case EmptyReason::BranchRecovery:
        branchRecoveryEmpty += count;
        [[fallthrough]];
      case EmptyReason::Recovery:
        badSpeculation += count;
        recoveryEmpty += count;
        break;
      case EmptyReason::Overlap:
        overlapEmpty += count;
        unattributed += count;
        break;
      case EmptyReason::Unknown:
        unknownEmpty += count;
        unattributed += count;
        break;
      case EmptyReason::Unattributed: unattributed += count; break;
    }
}

void
CPU::TmaStats::configureCapture(bool lifetime, bool empty)
{
    collectAllocationLifetime = lifetime;
    collectEmptySlots = empty;
}

void
CPU::TmaStats::accountUntil(uint64_t now)
{
    if (countsEmptySlotsNow() && now > lastCycle) {
        const uint64_t missing = (now - lastCycle) * width;
        // A parked core preserves the last observed admission condition.
        // Other gaps have no evidence attributing the missing slots.
        emptySlots(missing, owner->parked ? observed :
                   EmptyReason::Unattributed);
    }
    lastCycle = now;
}

void
CPU::TmaStats::setActive(bool value)
{
    if (active == value) return;
    accountUntil(uint64_t(owner->curCycle()));
    active = value;
}

void
CPU::TmaStats::begin()
{
    fatal_if(owner->numThreads != 1 || width != 6,
             "TMA slot model requires one thread and renameWidth=6");
    statistics::Group::resetStats();
    outstanding.clear();
    accepted = 0;
    lastCycle = uint64_t(owner->curCycle());
    tracking = true;
}

void
CPU::TmaStats::end()
{
    accountUntil(uint64_t(owner->curCycle()));
    pending = outstandingUnits();
    tracking = false;
}

uint64_t
CPU::TmaStats::outstandingUnits() const
{
    uint64_t units = 0;
    for (const auto &allocation : outstanding)
        units += allocation.units;
    return units;
}

void
CPU::TmaStats::allocated(const DynInstPtr &inst)
{
    if (!tracking || !active) return;
    ++allocatedOps;
    const unsigned units = inst->allocationSlots();
    if (!units) return;
    if (inst->allocationGroup && inst->allocationGroup->branch) ++fusedPairs;
    if (collectEmptySlots) {
        accepted += units;
        slots += units;
    }
    if (!collectAllocationLifetime)
        return;
    const auto key = inst->allocationKey();
    panic_if(!outstanding.empty() && outstanding.back().key >= key,
             "TMA allocations must be unique and in program order");
    outstanding.push_back({key, inst->allocationGroup, units});
}

unsigned
CPU::TmaStats::removeAllocation(InstSeqNum key)
{
    if (outstanding.empty() || key < outstanding.front().key ||
        key > outstanding.back().key)
        return 0;
    if (outstanding.front().key == key) {
        const unsigned units = outstanding.front().units;
        outstanding.pop_front();
        return units;
    }
    const auto found = std::lower_bound(
        outstanding.begin(), outstanding.end(), key,
        [](const Allocation &a, InstSeqNum k) { return a.key < k; });
    if (found == outstanding.end() || found->key != key)
        return 0;
    const unsigned units = found->units;
    outstanding.erase(found);
    return units;
}

void
CPU::TmaStats::onRetire(const DynInstPtr &inst)
{
    if (!tracking || !collectAllocationLifetime) return;
    const auto group = inst->allocationGroup;
    if (!group || group->end == inst->seqNum) {
        if (const auto units = removeAllocation(inst->allocationKey())) {
            retiring += units;
        } else {
            // Formed fusion groups have one allocation unit. Standalone
            // operations can have several, while helpers can have none.
            carryInRetired += group ? 1 : inst->allocationSlots();
        }
    }
}

void
CPU::TmaStats::onOtherSquash(const DynInstPtr &inst)
{
    if (!tracking || !collectAllocationLifetime) return;
    if (const auto units = removeAllocation(inst->allocationKey()))
        otherSquashes += units;
}

void
CPU::TmaStats::squashAfter(InstSeqNum sequence, bool speculation, bool branch,
                           bool unknown)
{
    if (!tracking || !collectAllocationLifetime) return;
    assert(!(speculation && unknown));
    while (!outstanding.empty()) {
        const auto &entry = outstanding.back();
        if ((entry.group ? entry.group->end : entry.key) <= sequence)
            break;
        if (speculation) {
            badSpeculation += entry.units;
            if (branch) branchSquashedAllocations += entry.units;
        } else if (unknown) {
            unknownSquashes += entry.units;
        } else {
            otherSquashes += entry.units;
        }
        outstanding.pop_back();
    }
}

void
CPU::TmaStats::renameCycle(bool blocked, bool squashing, bool no_candidate)
{
    if (!countsEmptySlotsNow()) return;
    const uint64_t now = uint64_t(owner->curCycle());
    if (now > lastCycle + 1) accountUntil(now - 1);
    lastCycle = now;
    panic_if(accepted > width, "TMA accepted more than the allocation width");
    // Sample at allocation, before recovery can end. A parked interval
    // has the same cause, including a confirmed branch recovery.
    if (squashing && owner->recoveryStats.tmaSpeculationRecovery(0)) {
        observed = owner->recoveryStats.tmaBranchRecovery(0) ?
            EmptyReason::BranchRecovery : EmptyReason::Recovery;
    } else if (blocked && no_candidate) {
        observed = EmptyReason::Overlap;
    } else if (blocked) {
        observed = EmptyReason::Backend;
    } else if (no_candidate) {
        observed = EmptyReason::Frontend;
    } else {
        observed = EmptyReason::Unknown;
    }
    emptySlots(width - accepted, observed);
    accepted = 0;
}

void
CPU::TmaStats::preDumpStats()
{
    accountUntil(uint64_t(owner->curCycle()));
    if (tracking) pending = outstandingUnits();
    statistics::Group::preDumpStats();
}

void
CPU::TmaStats::resetStats()
{
    accountUntil(uint64_t(owner->curCycle()));
    outstanding.clear();
    accepted = 0;
    statistics::Group::resetStats();
}

} // namespace gem5::o3
