// SPDX-License-Identifier: BSD-3-Clause
// Read-only retirement observation; HANDOFF controls only the KVM prefix.
#include "cpu/o3/probe/calibration_marker.hh"
#include "cpu/o3/probe/linux_service.hh"
#include "cpu/o3/dyn_inst.hh"
#include "params/CalibrationMarker.hh"
#include <algorithm>
#include <initializer_list>
#include <stdexcept>
#include <unordered_set>
#include <vector>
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
// One SPR board per simulation. The System owns the checkpointed CR3.
// Per-core probes only retain their own phase and (for copies) local CR3.
struct CalibrationMarker::Session
{
    enum State { Idle, Held, AwaitExec, Running, Complete } state = Idle;
    System *system = nullptr;
    gem5::ThreadContext *held = nullptr;
    Addr start = 0, end = 0, complete = 0, exec = 0;
    bool copies = false;
    bool stats = false;
    std::vector<CalibrationMarker *> members;

    bool
    all(Phase phase) const
    {
        return std::all_of(members.begin(), members.end(), [=](auto *m) {
            return m->coordinator_only_ || m->sampled_ || m->phase_ == phase;
        });
    }
};

CalibrationMarker::Session CalibrationMarker::roi;

CalibrationMarker::CalibrationMarker(const CalibrationMarkerParams &params)
    : ProbeListenerObject(params), endpoint_(getProbeManager(), "RoiEndpoint"),
      marker_cpu_(dynamic_cast<CPU *>(params.manager)),
      coordinator_only_(params.marker_copies && marker_cpu_ &&
                        marker_cpu_->cpuId() == 0),
      sampled_(params.marker_sampled)
{
    fatal_if(!marker_cpu_ || marker_cpu_->numThreads != 1,
             "Marker requires a single-threaded O3 CPU");
    if (roi.members.empty()) {
        roi.system = marker_cpu_->system;
        roi.start = params.marker_start_pc;
        roi.end = params.marker_end_pc;
        roi.complete = params.marker_complete_pc;
        roi.exec = params.marker_exec_pc;
        roi.copies = params.marker_copies;
        roi.stats = params.marker_capture_stats;
        fatal_if(!roi.start || !roi.end || !roi.complete ||
                 roi.start == roi.end || roi.start == roi.complete ||
                 roi.end == roi.complete || roi.exec == roi.start ||
                 roi.exec == roi.end || roi.exec == roi.complete,
                 "Marker requires distinct START, END, COMPLETE and EXEC PCs");
    }
    fatal_if(roi.system != marker_cpu_->system ||
             roi.start != params.marker_start_pc ||
             roi.end != params.marker_end_pc ||
             roi.complete != params.marker_complete_pc ||
             roi.exec != params.marker_exec_pc ||
             roi.copies != params.marker_copies ||
             roi.stats != params.marker_capture_stats ||
             (sampled_ && (!roi.stats || roi.copies)),
             "Inconsistent Marker session");
    roi.members.push_back(this);
    if (coordinator_only_ || !roi.stats)
        return;
    const std::unordered_set<std::string> stat_names_(
        params.marker_stat_names.begin(), params.marker_stat_names.end());
    auto *cpu = marker_cpu_;
    const auto prefix = cpu->name() + ".";
    const auto selects = [&](const std::string &name) {
        return stat_names_.empty() || stat_names_.count(prefix + name);
    };
    if (params.marker_fill_source &&
        (selects("CYCLE_ACTIVITY.CYCLES_L1D_MISS") ||
         selects("CYCLE_ACTIVITY.STALLS_L1D_MISS"))) {
        fill_source_ = params.marker_fill_source;
        cpu->cycleActivityStats.observedL1Fill = false;
    }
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
        selects_group("MEM_INST_RETIRED.stlb");
    cpu->collectRetiredLoadSources =
        selects_group("MEM_LOAD_RETIRED.") ||
        selects_group("MEM_LOAD_L3_HIT_RETIRED.") ||
        selects_group("MEM_LOAD_L3_MISS_RETIRED.");
    cpu->collectLoadCompletions = selects("MEM_LOAD_COMPLETED.L1_MISS_ANY");
    cpu->collectLoadOperandWait = selects("EXE_ACTIVITY.noActionLoadOperandWaitCycles") ||
        selects("EXE_ACTIVITY.noActionLoadOperandOnlyCycles");
    cpu->collectLoadStoreAddressWait =
        selects("EXE_ACTIVITY.noActionLoadStoreAddressWaitCycles");
    cpu->collectTma = selects_group("tma.");
    if (!stat_names_.empty() && selects_group("linuxService."))
        linux_service_ = std::make_unique<LinuxServiceStats>(
            *cpu, params.marker_kernel_pcs);
    cpu->tmaStats.configureCapture(
        selects_tma({
            "retiring", "pending", "carryInRetired", "otherSquashes",
            "unknownSquashes", "branchSquashedAllocations", "badSpeculation"
        }),
        selects_tma({
            "slots", "badSpeculation", "frontendBound", "backendBound",
            "unattributed",
            "branchRecoveryEmpty", "frontendOnlyEmpty", "backendOnlyEmpty",
            "overlapEmpty", "recoveryEmpty", "unknownEmpty"
        }));
    cpu->setCollectUniqueBranches(selects("branchPred.BTBUniqueBranches"));
    const auto &cpu_params =
        static_cast<const BaseO3CPUParams &>(cpu->params());
    if (!cpu_params.lsq->params().splitLoadResources) {
        statistics::setCalibrationStatUnavailable(
            prefix + "LD_BLOCKS.modelSplitResourceRejected");
    }
    const auto pool = prefix + "executionFUPool";
    if (const auto *object = SimObject::find(pool.c_str());
        object && !static_cast<const FUPoolParams &>(
            object->params()).fpDiv64AssistLatency) {
        statistics::setCalibrationStatUnavailable(pool + ".fpDiv64AssistIssued");
    }
    cpu->collectStoreStalls = selects_group("RESOURCE_STALLS.");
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
                              "admittedLoadCycles", "translationWithoutPacket",
                              "localLoadCycles", "modelPacketL1MissCycles",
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
    std::erase(roi.members, this);
    if (roi.members.empty())
        roi = {};
}
void
CalibrationMarker::regProbeListeners()
{
    using Listener = ProbeListenerArg<CalibrationMarker, DynInstPtr>;
    connectListener<Listener>(this, "Commit", &CalibrationMarker::observeMarkerCommit);
    if (linux_service_) {
        using Entry = ProbeListenerArg<LinuxServiceStats, KernelEntryEvent>;
        connectListener<Entry>(linux_service_.get(), "KernelEntry",
                                      &LinuxServiceStats::kernelEntry);
    }
    if (fill_source_) {
        using FillListener = ProbeListenerArg<CalibrationMarker, bool>;
        auto *manager = fill_source_->getProbeManager();
        fatal_if(!manager->getFirstProbePoint("DemandReadFill"),
                 "Missing demand-fill probe on %s", fill_source_->name());
        fill_listener_ = manager->connect<FillListener>(
            this, "DemandReadFill", &CalibrationMarker::observeDemandFill);
    }
}

void
CalibrationMarker::observeDemandFill(const bool &active)
{
    // The old value covers cycles up to this edge. No timing feedback.
    marker_cpu_->executionActivityStats.account();
    marker_cpu_->cycleActivityStats.observedL1Fill = active;
}
void
CalibrationMarker::traceMarkerHandoff(gem5::ThreadContext *tc)
{
    if (roi.members.empty()) {
        return;
    }
    // Capture the target identity before leaving KVM.
    traceSourceRoiCheckpoint(tc);
    fatal_if(tc->getSystemPtr() != roi.system || roi.state != Session::Idle,
             "Unexpected Marker HANDOFF");
    if (simQuantum) {
        // Parallel KVM hypercalls exit at the next safe global boundary.
        // Hold the triggering context so adjacent START/END instructions
        // cannot execute in KVM before handoff or fork.
        fatal_if(roi.held, "overlapping Marker handoff hooks");
        roi.held = tc;
        roi.state = Session::Held;
        // Finish the address-ABI load on the vCPU queue before halting.
        tc->setStatus(gem5::ThreadContext::Halting);
    }
}
bool
CalibrationMarker::heldOwner(gem5::ThreadContext *tc, uint64_t root) const
{
    if (!tc || !root || tc->status() != gem5::ThreadContext::Halted ||
        (tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) &
         ~uint64_t(0xfff)) != root) {
        return false;
    }

    // The first trace controls checkpoint I/O. A team may place its
    // initiating thread on any participating core, including a reversed
    // requester/owner experiment. Copies still require the coordinator.
    const auto *system = marker_cpu_->tcBase(0)->getSystemPtr();
    return tc->getSystemPtr() == system && std::any_of(
        roi.members.begin(), roi.members.end(),
        [&](const auto *member) {
            return member->coordinator_only_ == roi.copies &&
                   member->marker_cpu_->tcBase(0)->getSystemPtr() == system &&
                   member->marker_cpu_->cpuId() == tc->getCpuPtr()->cpuId();
        });
}

void
CalibrationMarker::restoreMarkerHandoff(uint32_t context)
{
    auto *system = marker_cpu_->tcBase(0)->getSystemPtr();
    fatal_if(roi.state != Session::Idle ||
             context >= static_cast<uint32_t>(system->threads.size()),
             "Invalid restored Marker handoff context");
    auto *tc = system->threads[context];
    const auto root = system->getSourceRoiAddressSpaceId();
    fatal_if(!heldOwner(tc, root),
             "Restored Marker handoff lacks the held team owner");
    roi.state = Session::Held;
    roi.held = tc;
}

uint32_t
CalibrationMarker::markerHandoffContext() const
{
    fatal_if(!heldOwner(roi.held, roi.system->getSourceRoiAddressSpaceId()),
             "Marker handoff requires the held team owner");
    return roi.held->contextId();
}

void
CalibrationMarker::resumeMarkerHandoff()
{
    fatal_if(roi.state != Session::Held || !roi.held,
             "Marker resume requires a restored HANDOFF");
    for (auto *member : roi.members) {
        if (member->linux_service_)
            member->linux_service_->start();
    }
    roi.state = roi.exec ? Session::AwaitExec : Session::Running;
    auto *tc = roi.held;
    roi.held = nullptr;
    // CPU takeover replaces the System's context for the same context ID.
    tc->getSystemPtr()->threads[tc->contextId()]->activate();
}
void
CalibrationMarker::traceSourceRoiCheckpoint(gem5::ThreadContext *tc)
{
    if (roi.members.empty() || !tc || !tc->getSystemPtr()) return;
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
CalibrationMarker::observeBoundary(bool begin)
{
    if (begin) {
        if (!statistics::captureCommonCounters())
            marker_cpu_->beginMemoryObservation();
        if (marker_cpu_->tmaEnabled && marker_cpu_->collectTma)
            marker_cpu_->tmaStats.begin();
    } else {
        if (marker_cpu_->tmaEnabled && marker_cpu_->collectTma)
            marker_cpu_->tmaStats.end();
        if (!statistics::captureCommonCounters())
            marker_cpu_->endMemoryObservation();
    }
}

void
CalibrationMarker::observeMarkerCommit(const DynInstPtr &inst)
{
    if ((roi.state != Session::Running && roi.state != Session::AwaitExec) ||
        (inst->isMicroop() && !inst->isLastMicroop()))
        return;
    if (linux_service_ && phase_ != Phase::Ended && !inst->notAnInst())
        linux_service_->retire(inst);
    const Addr pc = inst->pcState().instAddr();
    const bool begin = pc == roi.start;
    const bool end = pc == roi.end;
    const bool complete = pc == roi.complete;
    const bool exec = roi.exec && pc == roi.exec;
    if ((!begin && !end && !complete && !exec) ||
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
    const auto owner = roi.system->getSourceRoiAddressSpaceId();
    if (exec) {
        // Only a pre-exec HANDOFF permits a change of the owner CR3.
        // Observe the NOP in the new image before fork or team release.
        fatal_if(roi.state != Session::AwaitExec || !root || root == owner ||
                 (roi.copies && !coordinator_only_) ||
                 !inst->staticInst->isArchitecturalNop(),
                 "Invalid post-exec Marker owner or duplicate identity");
        roi.state = Session::Running;
        tc->getSystemPtr()->setSourceRoiAddressSpaceId(root);
        report("EXEC");
        return;
    }
    fatal_if(roi.state != Session::Running, "Missing post-exec Marker identity");
    if (complete) {
        fatal_if(!inst->staticInst->isArchitecturalNop() ||
                     root != owner ||
                     (roi.copies ? !coordinator_only_ : phase_ != Phase::Ended),
                 "Marker COMPLETE has no eligible coordinator");
        fatal_if(!roi.all(Phase::Ended), "Marker COMPLETE precedes END");
        roi.state = Session::Complete;
        if (roi.stats)
            statistics::completeCalibrationCapture(marker_cpu_->cpuId());
        report("COMPLETE");
        exitSimulationLoopNow(8, {{"kind", "end"}});
        return;
    }

    if (coordinator_only_ || !root ||
        (roi.copies ? root == owner : root != owner) ||
        (marker_address_space_ && marker_address_space_ != root))
        return;
    fatal_if(sampled_,
             "Sampled CPU %d retired an unexpected Marker", marker_cpu_->cpuId());
    fatal_if(!inst->staticInst->isArchitecturalLfence() ||
                 phase_ != (begin ? Phase::AwaitStart : Phase::Measuring),
             "Invalid Marker LFENCE or endpoint order on CPU %d",
             marker_cpu_->cpuId());
    const bool first = begin && roi.all(Phase::AwaitStart);
    if (roi.copies)
        marker_address_space_ = root;
    phase_ = begin ? Phase::Measuring : Phase::Ended;
    // The two snapshots own separate timeline segments. Seal the prefix
    // before opening the local segment, and include END in the latter.
    if (linux_service_ && !begin)
        linux_service_->boundary(false, pc);

    if (roi.stats) {
        const bool edge = first || (!begin && roi.all(Phase::Ended));
        if (edge && statistics::captureCommonCounters()) {
            for (auto *marker : roi.members) {
                if (marker->coordinator_only_)
                    continue;
                if (begin)
                    marker->marker_cpu_->beginMemoryObservation();
                else
                    marker->marker_cpu_->endMemoryObservation();
            }
        }
        observeBoundary(begin);
        for (auto *marker : roi.members) {
            if (marker->sampled_)
                marker->observeBoundary(begin);
        }
        statistics::captureCalibrationEndpoint(
            marker_cpu_->cpuId(), marker_cpu_->clockPeriod(), begin,
            edge);
    }
    if (linux_service_ && begin)
        linux_service_->boundary(true, pc);
    endpoint_.notify({begin, inst->seqNum, pc, root, curTick()});
    report(begin ? "START" : "END");
}
} }
