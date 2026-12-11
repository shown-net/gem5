// SPDX-License-Identifier: BSD-3-Clause
// Read-only retirement observation; HANDOFF controls only the KVM prefix.
#include "cpu/o3/probe/calibration_marker.hh"
#include "cpu/o3/probe/tao_trace.hh"
#include <algorithm>
#include <initializer_list>
#include <stdexcept>
#include <utility>
#include "arch/x86/regs/misc.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/frontend.hh"
#include "cpu/thread_context.hh"
#include "params/BaseO3CPU.hh"
#include "params/FUPool.hh"
#include "sim/calibration_stats.hh"
#include "sim/core.hh"
#include "sim/cur_tick.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"
#include "sim/sim_object.hh"
#include "sim/stats.hh"

namespace gem5 { namespace o3 {
uint64_t CalibrationMarker::marker_address_root_ = 0;
const CPU *CalibrationMarker::completion_cpu_ = nullptr;
InstSeqNum CalibrationMarker::completion_seq_ = 0;
gem5::ThreadContext *CalibrationMarker::marker_handoff_context_ = nullptr;
std::unordered_set<CalibrationMarker *> CalibrationMarker::marker_instances_;


CalibrationMarker::CalibrationMarker(TaoTrace &owner, const TaoTraceParams &params)
    : owner_(owner), marker_start_pc_(params.marker_start_pc),
      marker_end_pc_(params.marker_end_pc),
      marker_complete_pc_(params.marker_complete_pc),
      marker_cpu_(dynamic_cast<CPU *>(params.manager)),
      copies_(params.marker_copies),
      coordinator_only_(copies_ && marker_cpu_ && marker_cpu_->cpuId() == 0),
      capture_stats_(params.marker_capture_stats),
      stat_names_(params.marker_stat_names.begin(), params.marker_stat_names.end())
{
    fatal_if(!marker_cpu_ || marker_cpu_->numThreads != 1,
             "Marker requires a single-threaded O3 CPU");
    fatal_if(!marker_start_pc_ || !marker_end_pc_ || !marker_complete_pc_ ||
             marker_start_pc_ == marker_end_pc_ ||
             marker_start_pc_ == marker_complete_pc_ ||
             marker_end_pc_ == marker_complete_pc_,
             "Marker requires distinct START, END and COMPLETE PCs");
    marker_instances_.insert(this);
    if (coordinator_only_ || !capture_stats_)
        return;
    auto *cpu = marker_cpu_;
    const auto prefix = cpu->name() + ".";
    const auto selects = [&](const std::string &name) {
        return stat_names_.empty() || stat_names_.count(prefix + name);
    };
    const auto selects_tma = [&](std::initializer_list<const char *> fields) {
        return std::any_of(fields.begin(), fields.end(), [&](const char *field) {
            return selects(std::string("tma.") + field);
        });
    };
    const auto selects_group = [&](const std::string &name) {
        const auto group = prefix + name;
        return stat_names_.empty() ||
            std::any_of(stat_names_.begin(), stat_names_.end(),
                [&](const auto &stat) {
                    return stat.starts_with(group);
                });
    };
    cpu->collectRetiredMemoryInstructions =
        selects_group("MEM_INST_RETIRED.");
    cpu->collectRetiredTranslationDetails =
        selects_group("MEM_INST_RETIRED.STLB_MISS_") ||
        selects_group("MEM_INST_RETIRED.stlbWalk");
    cpu->collectRetiredLoadSources =
        selects_group("MEM_LOAD_RETIRED.") ||
        selects_group("MEM_LOAD_L3_HIT_RETIRED.") ||
        selects_group("MEM_LOAD_L3_MISS_RETIRED.");
    cpu->collectLoadCompletions = selects("MEM_LOAD_COMPLETED.L1_MISS_ANY");
    cpu->collectTma = selects_group("tma.");
    cpu->tmaStats.configureCapture(
        selects_tma({
            "retiring", "pending", "carryInRetired", "otherSquashes",
            "unknownSquashes", "branchSquashedAllocations", "badSpeculation"
        }),
        selects_tma({
            "slots", "badSpeculation", "frontendBound", "backendBound",
            "unattributed", "frontendAmbiguous", "frontendBackendOverlap",
            "branchRecoveryEmpty", "frontendOnlyEmpty", "backendOnlyEmpty",
            "overlapEmpty", "recoveryEmpty", "unknownEmpty"
        }));
    cpu->setCollectUniqueBranches(selects("branchPred.BTBUniqueBranches"));
    cpu->reuseRetiredInstructionCount = true;
    const auto &cpu_params =
        static_cast<const BaseO3CPUParams &>(cpu->params());
    if (!cpu_params.splitLoadResources) {
        statistics::setCalibrationStatUnavailable(
            prefix + "LD_BLOCKS.modelSplitResourceRejected");
    }
    const auto pool = prefix + "executionFUPool";
    if (const auto *object = SimObject::find(pool.c_str());
        object && !static_cast<const FUPoolParams &>(
            object->params()).fpDiv64AssistLatency) {
        statistics::setCalibrationStatUnavailable(pool + ".fpDiv64AssistIssued");
    }
    cpu->collectRobRetirementDiagnostics =
        selects("rename.modelRobRetiredTrackingSlots") ||
        selects("rename.modelRobNopDeniedCycles") ||
        selects("rename.modelRobNopRetireOverlapCycles");
    for (const auto *field : {"modelUnknownStoreAddress",
                              "modelDifferentPageOffset",
                              "modelSameVirtualPage",
                              "modelPhysicalLow20Match",
                              "modelPhysicalDifferentLow20",
                              "modelPhysicalTrueAlias",
                              "modelPhysicalUnknown"}) {
        cpu->collectMemoryAliasDiagnostics |=
            selects(std::string("LD_BLOCKS.") + field);
    }
    if (stat_names_.empty())
        return;
    cpu->collectSplitTranslationDiagnostic =
        stat_names_.count(prefix + "lsq0.noncontiguousTranslations");
    const auto activity = prefix + "CYCLE_ACTIVITY.";
    for (const auto *event : {"STALLS_L1D_MISS", "STALLS_L2_MISS",
                              "STALLS_L3_MISS", "CYCLES_L1D_MISS",
                              "CYCLES_L2_MISS", "CYCLES_MEM_ANY",
                              "unresolvedL1Cycles", "noActionUnresolvedL1Cycles",
                              "acceptedDemandPackets", "completedDemandPackets",
                              "squashedDemandResponses", "outstandingLoads",
                              "outstandingL1Misses", "outstandingL2Misses",
                              "outstandingL3Misses"})
        cpu->cycleActivityStats.collectDemandEvents |= stat_names_.count(activity + event);
    const auto ferrer = prefix + "FERRER_COHERENCE.";
    for (const auto *event : {"eligible", "FwdInv", "FwdGetX", "FwdGetS",
                              "Other", "overlap", "memoryPending", "invalidationPending",
                              "getXPending", "getSPending"})
        cpu->ferrerCoherenceStats.collect |= stat_names_.count(ferrer + event);
    cpu->cycleActivityStats.collectDemandEvents |= cpu->ferrerCoherenceStats.collect;
    const auto stalls = prefix + "RESOURCE_STALLS.";
    unsigned store_stall_diagnostics = 0;
    if (stat_names_.count(stalls + "SB"))
        store_stall_diagnostics |= Rename::StoreBuffer;
    if (stat_names_.count(stalls + "SB_RAW"))
        store_stall_diagnostics |= Rename::StoreBufferRaw;
    if (stat_names_.count(stalls + "SB_ROB_OVERLAP"))
        store_stall_diagnostics |= Rename::StoreBufferAndROB;
    if (stat_names_.count(stalls + "SB_IQ_OVERLAP"))
        store_stall_diagnostics |= Rename::StoreBufferAndIQ;
    if (stat_names_.count(stalls + "SB_LQ_OVERLAP"))
        store_stall_diagnostics |= Rename::StoreBufferAndLQ;
    if (stat_names_.count(stalls + "SB_ONLY_OBSERVED"))
        store_stall_diagnostics |= Rename::StoreBufferOnlyObserved |
            Rename::StoreBufferAndROB | Rename::StoreBufferAndIQ | Rename::StoreBufferAndLQ;
    if (stat_names_.count(stalls + "SB_RESOURCE_OVERLAP"))
        store_stall_diagnostics |= Rename::StoreBufferResourceOverlap |
            Rename::StoreBufferAndROB | Rename::StoreBufferAndIQ | Rename::StoreBufferAndLQ;
    if (stat_names_.count(stalls + "SB_FRONTEND_BLOCKED"))
        store_stall_diagnostics |= Rename::StoreBufferAndFrontend;
    if (stat_names_.count(stalls + "SB_BARRIER_HEAD"))
        store_stall_diagnostics |= Rename::StoreBufferAndBarrierHead;
    if (stat_names_.count(stalls + "SB_BARRIER_DRAIN"))
        store_stall_diagnostics |= Rename::StoreBufferAndBarrierDrain;
    cpu->setStoreStallDiagnostics(store_stall_diagnostics);
    if (auto *frontend = cpu->frontend) {
        for (auto *source : {frontend->mite,
                             static_cast<MiteService *>(frontend->dsb),
                             static_cast<MiteService *>(frontend->ms)}) {
            if (!source)
                continue;
            source->setWidthDiagnostics(
                stat_names_.count(source->name() + ".sourceWidths"),
                stat_names_.count(source->name() + ".sourceSlotWidths"));
        }
    }
    if (auto *forwarding = cpu->resultForwarding) {
        forwarding->setCollectLateSources(stat_names_.count(
            forwarding->name() + ".lateSources"));
    }
}
CalibrationMarker::~CalibrationMarker()
{
    marker_instances_.erase(this);
}
void
CalibrationMarker::regProbeListeners()
{
    using Listener = ProbeListenerArg<CalibrationMarker, DynInstPtr>;
    owner_.connectListener<Listener>(this, "Commit", &CalibrationMarker::observeMarkerCommit);
}
void
CalibrationMarker::startMarkerCapture()
{
    fatal_if(marker_capture_started_ || !marker_address_root_,
             "Marker capture requires a handoff address space");
    marker_capture_started_ = true;
    if (!coordinator_only_ && capture_stats_ && marker_cpu_->collectRetiredLoadMissV2)
        marker_cpu_->armRetiredLoadMissV2();
}
void
CalibrationMarker::traceMarkerHandoff(gem5::ThreadContext *tc)
{
    if (marker_instances_.empty()) {
        return;
    }
    // Capture the target identity before leaving KVM.
    traceSourceRoiCheckpoint(tc);
    marker_address_root_ = tc->getSystemPtr()->getSourceRoiAddressSpaceId();
    if (simQuantum) {
        // Parallel KVM hypercalls exit at the next safe global boundary.
        // Hold the triggering context so adjacent START/END instructions
        // cannot execute in KVM before handoff or fork.
        fatal_if(marker_handoff_context_, "overlapping Marker handoff hooks");
        marker_handoff_context_ = tc;
        // Halt is explicitly resumed by the handler; unlike suspend it
        // cannot be undone by an interrupt during the KVM quantum.
        tc->halt();
    }
}
void
CalibrationMarker::restoreMarkerHandoff(uint32_t context)
{
    auto *system = marker_cpu_->tcBase(0)->getSystemPtr();
    fatal_if(marker_address_root_ || marker_handoff_context_ ||
             context >= static_cast<uint32_t>(system->threads.size()),
             "Invalid restored Marker handoff context");
    auto *tc = system->threads[context];
    const auto root = system->getSourceRoiAddressSpaceId();
    fatal_if(!tc || tc->getCpuPtr()->cpuId() != marker_cpu_->cpuId() ||
             tc->status() != gem5::ThreadContext::Halted || !root ||
             (tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) & ~uint64_t(0xfff)) != root,
             "Restored Marker handoff lacks the held team owner");
    marker_address_root_ = root;
    marker_handoff_context_ = tc;
}

uint32_t
CalibrationMarker::markerHandoffContext() const
{
    fatal_if(!marker_handoff_context_ || !marker_address_root_ ||
             marker_handoff_context_->getCpuPtr()->cpuId() != marker_cpu_->cpuId() ||
             marker_handoff_context_->status() != gem5::ThreadContext::Halted,
             "Marker handoff requires the held team owner");
    return marker_handoff_context_->contextId();
}

void
CalibrationMarker::resumeMarkerHandoff()
{
    if (!marker_handoff_context_) {
        return;
    }
    auto *tc = marker_handoff_context_;
    marker_handoff_context_ = nullptr;
    // CPU takeover replaces the System's context for the same context ID.
    tc->getSystemPtr()->threads[tc->contextId()]->activate();
}
void
CalibrationMarker::traceSourceRoiCheckpoint(gem5::ThreadContext *tc)
{
    if (!tc || !tc->getSystemPtr()) return;
    X86ISA::Efer efer =
        tc->readMiscRegNoEffect(X86ISA::misc_reg::Efer);
    if (!efer.lma) {
        warn("CalibrationMarker: source ROI checkpoint ignored outside x86-64 "
             "long mode");
        return;
    }
    X86ISA::CR3 cr3 =
        tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3);
    const uint64_t root = uint64_t(cr3.longPdtb) << 12;
    if (root == 0) {
        throw std::runtime_error(
            "CalibrationMarker source ROI checkpoint captured a zero guest CR3");
    }
    tc->getSystemPtr()->setSourceRoiAddressSpaceId(root);
    inform("CalibrationMarker: source ROI checkpoint captured guest PTE root=%#lx",
           (unsigned long)root);
}
void
CalibrationMarker::setTeamEndpointListener(CPU *cpu, EndpointListener listener)
{
    for (auto *marker : marker_instances_) {
        if (marker->marker_cpu_ != cpu || marker->coordinator_only_)
            continue;
        fatal_if(listener && marker->endpoint_listener_,
                 "Duplicate team Marker listener on CPU %d", cpu->cpuId());
        marker->endpoint_listener_ = std::move(listener);
        return;
    }
    fatal_if(listener, "Missing team Marker on CPU %d", cpu->cpuId());
}

bool
CalibrationMarker::withinExecution(const CPU *cpu, InstSeqNum sequence)
{
    return !completion_cpu_ ||
           (cpu == completion_cpu_ && sequence == completion_seq_);
}

void
CalibrationMarker::observeMarkerCommit(const DynInstPtr &inst)
{
    if (!marker_capture_started_ ||
        (inst->isMicroop() && !inst->isLastMicroop()))
        return;
    const Addr pc = inst->pcState().instAddr();
    const bool begin = pc == marker_start_pc_;
    const bool end = pc == marker_end_pc_;
    const bool complete = pc == marker_complete_pc_;
    if ((!begin && !end && !complete) ||
        !marker_cpu_->inUserMode(inst->threadNumber))
        return;

    // Fetch metadata can lag privilege returns and address-space transitions.
    auto *tc = marker_cpu_->tcBase(inst->threadNumber);
    const uint64_t root = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) &
                          ~uint64_t(0xfff);
    const auto report = [&](const char *name) {
        inform("CALIBRATION_MARKER %s cpu=%d pc=%llu cr3=%llu tick=%llu clock=%llu",
               name, marker_cpu_->cpuId(), static_cast<unsigned long long>(pc),
               static_cast<unsigned long long>(root),
               static_cast<unsigned long long>(curTick()),
               static_cast<unsigned long long>(marker_cpu_->clockPeriod()));
    };
    if (complete) {
        fatal_if(!inst->staticInst->isArchitecturalNop() ||
                     root != marker_address_root_ ||
                     (copies_ ? !coordinator_only_ : phase_ != Phase::Ended),
                 "Marker COMPLETE has no eligible coordinator");
        for (auto *marker : marker_instances_) {
            fatal_if(!marker->coordinator_only_ && marker->phase_ != Phase::Ended,
                     "Marker COMPLETE precedes END on CPU %d",
                     marker->marker_cpu_->cpuId());
            marker->marker_capture_started_ = false;
        }
        completion_cpu_ = marker_cpu_;
        completion_seq_ = inst->seqNum;
        if (capture_stats_)
            statistics::completeCalibrationCapture(marker_cpu_->cpuId());
        report("COMPLETE");
        exitSimulationLoopNow(8, {{"kind", "end"}});
        return;
    }

    if (coordinator_only_ || !root ||
        (copies_ ? root == marker_address_root_ : root != marker_address_root_) ||
        (marker_address_space_ && marker_address_space_ != root))
        return;
    fatal_if(!inst->staticInst->isArchitecturalLfence() ||
                 phase_ != (begin ? Phase::AwaitStart : Phase::Measuring),
             "Invalid Marker LFENCE or endpoint order on CPU %d",
             marker_cpu_->cpuId());
    marker_address_space_ = root;
    phase_ = begin ? Phase::Measuring : Phase::Ended;

    if (endpoint_listener_)
        endpoint_listener_({begin ? Endpoint::Start : Endpoint::End,
                            inst->seqNum, pc, root, curTick()});

    if (capture_stats_) {
        if (begin) {
            marker_cpu_->beginMemoryObservation();
            if (marker_cpu_->tmaEnabled && marker_cpu_->collectTma)
                marker_cpu_->tmaStats.begin();
        } else {
            if (marker_cpu_->tmaEnabled && marker_cpu_->collectTma)
                marker_cpu_->tmaStats.end();
            marker_cpu_->endMemoryObservation();
        }
        statistics::captureCalibrationEndpoint(
            marker_cpu_->cpuId(), marker_cpu_->clockPeriod(), begin);
    }
    report(begin ? "START" : "END");
}
} }
