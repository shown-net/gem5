// SPDX-License-Identifier: BSD-3-Clause
// Read-only retirement observation; HANDOFF controls only the KVM prefix.
#include "cpu/o3/probe/calibration_marker.hh"
#include "cpu/o3/probe/tao_trace.hh"
#include <stdexcept>
#include <algorithm>
#include <set>
#include <utility>
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/frontend.hh"
#include "cpu/thread_context.hh"
#include "sim/core.hh"
#include "sim/cur_tick.hh"
#include "sim/sim_exit.hh"
#include "sim/system.hh"
#include "sim/sim_object.hh"
#include "sim/stat_control.hh"
#include "sim/stats.hh"

namespace gem5 { namespace o3 {
uint64_t CalibrationMarker::marker_address_root_ = 0;
gem5::ThreadContext *CalibrationMarker::marker_handoff_context_ = nullptr;
std::unordered_set<CalibrationMarker *> CalibrationMarker::marker_instances_;


CalibrationMarker::CalibrationMarker(TaoTrace &owner, const TaoTraceParams &params)
    : owner_(owner), marker_pc_(params.marker_pc),
      marker_completion_pc_(params.marker_completion_pc),
      marker_cpu_(dynamic_cast<CPU *>(params.manager)),
      local_window_(params.marker_local_window), team_(params.marker_team),
      capture_stats_(params.marker_capture_stats),
      worker_(params.marker_worker), begin_pcs_(params.marker_begin_pcs),
      end_pcs_(params.marker_end_pcs), workids_(params.marker_workids),
      stat_names_(params.marker_stat_names.begin(), params.marker_stat_names.end())
{
    fatal_if(!marker_pc_ || !marker_cpu_, "Marker requires O3 manager and boundary PC");
    fatal_if(marker_cpu_->numThreads != 1, "Marker core windows require one hardware thread");
    for (auto *base : params.marker_observed_cpus) {
        auto *cpu = dynamic_cast<CPU *>(base);
        fatal_if(!cpu || cpu->numThreads != 1,
                 "Marker observed cores must be single-threaded O3 CPUs");
        fatal_if(std::find(observed_cpus_.begin(), observed_cpus_.end(), cpu) !=
                     observed_cpus_.end(),
                 "Marker observed core appears more than once");
        observed_cpus_.push_back(cpu);
    }
    if (observed_cpus_.empty())
        observed_cpus_.push_back(marker_cpu_);
    fatal_if(std::find(observed_cpus_.begin(), observed_cpus_.end(), marker_cpu_) ==
                 observed_cpus_.end(),
             "Marker observed cores must include the Marker core");
    fatal_if(local_window_ && !begin_pcs_.empty(),
             "Local ROI and fixed-work endpoints are separate modes");
    fatal_if(local_window_ &&
                 (!marker_completion_pc_ || marker_completion_pc_ == marker_pc_),
             "Local ROI requires a distinct read group completion PC");
    if (!begin_pcs_.empty()) {
        fatal_if(end_pcs_.size() != begin_pcs_.size() ||
                 workids_.size() != begin_pcs_.size() || worker_ >= begin_pcs_.size(),
                 "Marker fixed-work participant mismatch");
        std::set<Addr> pcs;
        for (const auto pc : begin_pcs_)
            fatal_if(!pc || !pcs.insert(pc).second, "Marker BEGIN PCs must be distinct");
        for (const auto pc : end_pcs_)
            fatal_if(!pc || !pcs.insert(pc).second, "Marker END PCs must be distinct");
    } else {
        fatal_if(!end_pcs_.empty() || !workids_.empty(), "Marker lacks fixed-work BEGIN PCs");
    }
    if (!capture_stats_) {
        marker_instances_.insert(this);
        return;
    }
    for (auto *cpu : observed_cpus_) {
        const auto prefix = cpu->name() + ".";
        const auto selects = [&](const std::string &name) {
            return stat_names_.empty() || stat_names_.count(prefix + name);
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
            continue;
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
    marker_instances_.insert(this);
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
CalibrationMarker::startMarkerCapture(const std::string &)
{
    fatal_if(marker_capture_started_ || !selected_, "Marker capture requires a selected window");
    marker_capture_started_ = true;
    if (team_ && capture_stats_ && marker_cpu_->collectRetiredLoadMissV2)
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
CalibrationMarker::selectMarkerWindow(uint64_t begin, uint64_t end)
{
    fatal_if(selected_ || !begin || end <= begin,
             "invalid CalibrationMarker Marker window selection");
    selected_ = true;
    fatal_if(!marker_address_root_,
             "CalibrationMarker warmup lacks target address space");
    marker_address_space_ = begin_pcs_.empty() ? marker_address_root_ : 0;
    marker_begin_ = begin;
    marker_end_ = end;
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
        if (marker->marker_cpu_ != cpu || !marker->team_)
            continue;
        fatal_if(listener && marker->endpoint_listener_,
                 "Duplicate team Marker listener on CPU %d", cpu->cpuId());
        marker->endpoint_listener_ = std::move(listener);
        return;
    }
    fatal_if(listener, "Missing team Marker on CPU %d", cpu->cpuId());
}

void
CalibrationMarker::observeMarkerCommit(const DynInstPtr &inst)
{
    auto *owner = this;
    if (!selected_ || !marker_capture_started_ ||
        owner->marker_measurement_phase_ == MarkerMeasurementPhase::Complete ||
        (inst->isMicroop() && !inst->isLastMicroop()))
        return;
    const Addr pc = inst->pcState().instAddr();
    const bool closing = marker_measurement_phase_ ==
        MarkerMeasurementPhase::Closing;
    const bool completion = closing && pc == marker_completion_pc_;
    const bool fixed = !begin_pcs_.empty();
    const bool fixed_begin = fixed && pc == begin_pcs_[worker_];
    const bool fixed_end = fixed && pc == end_pcs_[worker_];
    const bool endpoint = fixed ? fixed_begin || fixed_end :
        !closing && pc == marker_pc_;
    if (!endpoint && !completion)
        return;
    // Endpoints belong to the retiring context. Fetch metadata can lag
    // x86 privilege returns and address-space transitions.
    auto *tc = owner->marker_cpu_->tcBase(inst->threadNumber);
    const uint64_t root = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) &
                          ~uint64_t(0xfff);
    if (!owner->marker_cpu_->inUserMode(inst->threadNumber) || !root ||
        (owner->marker_address_space_ && owner->marker_address_space_ != root)) {
        if (fixed_end)
            inform("CalibrationMarker: rejected END pc=%#lx cr3=%#lx "
                   "expected=%#lx user=%d seq=%lu",
                   pc, root, owner->marker_address_space_,
                   owner->marker_cpu_->inUserMode(inst->threadNumber),
                   inst->seqNum);
        return;
    }
    owner->marker_address_space_ = root;
    const auto notify = [&](Endpoint endpoint) {
        if (endpoint_listener_)
            endpoint_listener_({endpoint, inst->seqNum, pc, root, curTick()});
    };
    if (completion) {
        marker_measurement_phase_ = MarkerMeasurementPhase::Complete;
        notify(Endpoint::Complete);
        inform("CALIBRATION_MARKER END_COMPLETE cpu=%d pc=%llu cr3=%llu "
               "tick=%llu clock=%llu work=0",
               marker_cpu_->cpuId(), static_cast<unsigned long long>(pc),
               static_cast<unsigned long long>(root),
               static_cast<unsigned long long>(curTick()),
               static_cast<unsigned long long>(marker_cpu_->clockPeriod()));

        // CPU 1 owns the window. Helpers may run without a local pair.
        for (const auto *marker : marker_instances_) {
            const auto phase = marker->marker_measurement_phase_;
            if (phase == MarkerMeasurementPhase::Measuring ||
                phase == MarkerMeasurementPhase::Closing ||
                ((team_ || marker->marker_cpu_->cpuId() == 1) &&
                 phase != MarkerMeasurementPhase::Complete))
                return;
        }
        exitSimulationLoopNow(8, {{"kind", "end"}});
        return;
    }
    if (fixed) {
        fatal_if(uint64_t(tc->getReg(X86ISA::int_reg::Rdi)) != workids_[worker_] ||
                 uint64_t(tc->getReg(X86ISA::int_reg::Rsi)) != worker_,
                 "Marker fixed-work worker or work identity mismatch");
    }
    ++owner->marker_ordinal_;
    const bool begin = fixed ? fixed_begin : owner->marker_ordinal_ == owner->marker_begin_;
    const bool end = fixed ? fixed_end : owner->marker_ordinal_ == owner->marker_end_;
    if (!begin && !end) return;
    fatal_if((begin && marker_measurement_phase_ != MarkerMeasurementPhase::Warming) ||
             (end && marker_measurement_phase_ != MarkerMeasurementPhase::Measuring),
             "Marker core window endpoint order mismatch");
    owner->marker_measurement_phase_ = begin ?
        MarkerMeasurementPhase::Measuring :
        local_window_ ? MarkerMeasurementPhase::Closing :
                        MarkerMeasurementPhase::Complete;
    notify(begin ? Endpoint::Start : Endpoint::End);
    const auto observe = [begin](CPU *cpu) {
        if (begin) {
            cpu->beginMemoryObservation();
            if (cpu->tmaEnabled && cpu->collectTma)
                cpu->tmaStats.begin();
        } else {
            if (cpu->tmaEnabled && cpu->collectTma)
                cpu->tmaStats.end();
            cpu->endMemoryObservation();
        }
    };
    if (capture_stats_)
        for (auto *cpu : observed_cpus_)
            observe(cpu);
    if (capture_stats_ && local_window_ && !team_ &&
        marker_cpu_->cpuId() == 1) {
        // Helpers with no local endpoint pair use the owner's interval.
        for (const auto *marker : marker_instances_) {
            if (marker != this && marker->marker_measurement_phase_ ==
                    MarkerMeasurementPhase::Warming)
                observe(marker->marker_cpu_);
        }
    }
    // Snapshot at retirement without draining or changing pipeline state.
    const uint64_t completed = fixed && end ?
        uint64_t(marker_cpu_->tcBase(inst->threadNumber)->getReg(X86ISA::int_reg::Rdx)) : 0;
    if (capture_stats_ && local_window_)
        statistics::dumpMarkerSnapshot();
    else if (capture_stats_ && marker_instances_.size() == 1)
        statistics::dump();
    inform("CALIBRATION_MARKER %s cpu=%d pc=%llu cr3=%llu tick=%llu "
           "clock=%llu work=%llu",
           begin ? "BEGIN" : "END", marker_cpu_->cpuId(),
           static_cast<unsigned long long>(pc),
           static_cast<unsigned long long>(marker_address_space_),
           static_cast<unsigned long long>(curTick()),
           static_cast<unsigned long long>(marker_cpu_->clockPeriod()),
           static_cast<unsigned long long>(completed));
    if (!end || local_window_)
        return;
    if (!std::all_of(marker_instances_.begin(), marker_instances_.end(),
                     [](auto *marker) {
                         return marker->marker_measurement_phase_ ==
                             MarkerMeasurementPhase::Complete;
                     })) {
        return;
    }
    exitSimulationLoopNow(8, {{"kind", "end"}});
}
} }
