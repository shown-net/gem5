// SPDX-License-Identifier: BSD-3-Clause
// Read-only retirement observation; HANDOFF controls only the KVM prefix.
#include "cpu/o3/probe/calibration_marker.hh"
#include "cpu/o3/probe/linux_service.hh"
#include "cpu/o3/dyn_inst.hh"
#include "params/CalibrationMarker.hh"
#include <algorithm>
#include <stdexcept>
#include <unordered_set>
#include <vector>
#include "arch/x86/mmu.hh"
#include "arch/x86/regs/misc.hh"
#include "arch/x86/tlb.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/thread_context.hh"
#include "mem/ruby/structures/CacheMemory.hh"
#include "mem/ruby/system/SprWarmup.hh"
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
// System owns the handoff context ID and the ROI page table root.
// Per-core probes only retain their own phase and (for copies) local CR3.
struct CalibrationMarker::Session
{
    enum State { Idle, Held, AwaitExec, Running, Complete } state = Idle;
    System *system = nullptr;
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
        return stat_names_.contains(prefix + name);
    };
    if (params.marker_fill_source &&
        (selects("CYCLE_ACTIVITY.CYCLES_L1D_MISS") ||
         selects("CYCLE_ACTIVITY.STALLS_L1D_MISS") ||
         selects("MEMORY_ACTIVITY.CYCLES_L1D_MISS") ||
         selects("MEMORY_ACTIVITY.STALLS_L1D_MISS"))) {
        fill_source_ = params.marker_fill_source;
        cpu->cycleActivityStats.observedL1Fill = false;
    }
    const auto selects_group = [&](const std::string &name) {
        const auto group = prefix + name;
        return std::any_of(stat_names_.begin(), stat_names_.end(),
            [&](const auto &stat) { return stat.starts_with(group); });
    };
    cpu->collectRetiredMemoryInstructions =
        selects_group("MEM_INST_RETIRED.") ||
        selects("MEM_TRANS_RETIRED.STORE_SAMPLE");
    cpu->collectRetiredTranslationDetails =
        selects_group("MEM_INST_RETIRED.STLB_MISS_") ||
        selects_group("MEM_INST_RETIRED.stlb");
    if (selects_group("firstReads.")) {
        unsigned code_blocks = 0;
        if (selects("firstReads.codeLines")) {
            auto *cache = dynamic_cast<ruby::CacheMemory *>(
                params.marker_icache_source);
            fatal_if(!cache, "Code observations require a private I-cache");
            code_blocks = cache->getCacheSize() / cpu->system->cacheLineSize();
        }
        cpu->firstReads.emplace(cpu, code_blocks);
    }
    if (selects("firstReads.sharedFills")) {
        auto *dtb = cpu->tcBase(0)->getMMUPtr()->dtb;
        auto *shared = static_cast<X86ISA::TLB *>(dtb->nextLevel());
        fatal_if(!shared, "Shared translation records require an STLB");
        shared_fills_.resize(cpu->firstReads->RecentFills);
        shared->onSharedFill([this, cpu](Addr va, unsigned size, unsigned slot,
                                         Addr victim, uint64_t pcid) {
            auto &reads = *cpu->firstReads;
            if (reads.start)
                return;
            auto &row = shared_fills_[reads.fills % reads.RecentFills];
            row[0] = ++reads.fills;
            row[1] = curTick();
            row[2] = va & mask(48);
            row[3] = size;
            row[4] = slot;
            row[5] = victim == MaxAddr ? -1 : int64_t(victim & mask(48));
            row[6] = pcid;
        });
    }
    cpu->collectRetiredLoadSources = cpu->firstReads.has_value() ||
        selects_group("MEM_LOAD_RETIRED.") ||
        selects_group("MEM_LOAD_L3_HIT_RETIRED.") ||
        selects_group("MEM_LOAD_L3_MISS_RETIRED.");
    cpu->collectLoadCompletions = selects("MEM_LOAD_COMPLETED.L1_MISS_ANY");
    cpu->collectFetchMisses = selects("firstReads.fetchMisses") ||
        selects("firstReads.fetchDropped") ||
        selects("FRONTEND_RETIRED.ITLB_MISS") ||
        selects("FRONTEND_RETIRED.STLB_MISS") ||
        selects("FRONTEND_RETIRED.L1I_MISS") ||
        selects("FRONTEND_RETIRED.L2_MISS") ||
        std::any_of(stat_names_.begin(), stat_names_.end(),
            [](const auto &name) {
                return name.ends_with(".L2_RQSTS.ALL_CODE_RD_USER") ||
                       name.ends_with(".L2_RQSTS.ALL_CODE_RD_NONUSER") ||
                       name.ends_with(".L2_RQSTS.ALL_CODE_RD_UNKNOWN");
            });
    cpu->collectLoadOperandWait = selects("EXE_ACTIVITY.noActionLoadOperandWaitCycles") ||
        selects("EXE_ACTIVITY.noActionLoadOperandOnlyCycles");
    cpu->collectLoadStoreAddressWait =
        selects("EXE_ACTIVITY.noActionLoadStoreAddressWaitCycles");
    if (sampled_) {
        // Coordinator snapshots have no local START/END service interval.
        for (const auto &name : stat_names_) {
            if (name.starts_with(prefix + "linuxService."))
                statistics::setCalibrationStatUnavailable(name);
        }
    } else if (selects_group("linuxService.")) {
        linux_service_ = std::make_unique<LinuxServiceStats>(
            *cpu, params.marker_kernel_pcs, selects("linuxService.timeline"));
    }
    cpu->setCollectUniqueBranches(selects("branchPred.BTBUniqueBranches"));
    const auto &cpu_params =
        static_cast<const BaseO3CPUParams &>(cpu->params());
    if (!cpu_params.lsq->params().splitLoadResources) {
        statistics::setCalibrationStatUnavailable(
            prefix + "LD_BLOCKS.NO_SR");
    }
    const auto pool = prefix + "executionFUPool";
    if (const auto *object = SimObject::find(pool.c_str());
        object && !static_cast<const FUPoolParams &>(
            object->params()).fpDiv64AssistLatency) {
        statistics::setCalibrationStatUnavailable(pool + ".fpDiv64AssistIssued");
    }
    cpu->collectStoreStalls = selects_group("RESOURCE_STALLS.");
    cpu->collectAddressAlias = selects("LD_BLOCKS.ADDRESS_ALIAS") ||
        selects("LD_BLOCKS.modelPhysicalUnknown");
    cpu->ferrerCoherenceStats.collect |= selects_group("FERRER_COHERENCE.");
    cpu->cycleActivityStats.collectDemandEvents |=
        selects_group("CYCLE_ACTIVITY.") ||
        selects_group("MEMORY_ACTIVITY.") ||
        cpu->ferrerCoherenceStats.collect;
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
        fatal_if(roi.system->getHandoffContext() != InvalidContextID,
                 "Overlapping Marker handoffs");
        roi.system->setHandoffContext(tc->contextId());
        // Finish the address-ABI load on the vCPU queue before halting.
        tc->setStatus(gem5::ThreadContext::Halting);
    }
}
gem5::ThreadContext *
CalibrationMarker::heldOwner() const
{
    auto *system = roi.system;
    const ContextID id = system->getHandoffContext();
    fatal_if(id < 0 || id >= system->threads.size(),
             "Invalid Marker handoff context in m5.cpt. Re-prepare the object "
             "with --only prepare --force and the required takeover options");
    auto *tc = system->threads[id];
    const auto root = system->getSourceRoiAddressSpaceId();
    fatal_if(!tc || tc->getSystemPtr() != system || !root ||
             tc->status() != gem5::ThreadContext::Halted ||
             (tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) &
              ~uint64_t(0xfff)) != root,
             "Marker handoff requires the held address space");

    // Any team member may trigger HANDOFF. Copies require the coordinator.
    const bool owner = std::any_of(roi.members.begin(), roi.members.end(),
        [&](const auto *member) {
            return member->coordinator_only_ == roi.copies &&
                   member->marker_cpu_->cpuId() == tc->getCpuPtr()->cpuId();
        });
    fatal_if(!owner, "Marker handoff requires the held team owner");
    return tc;
}

void
CalibrationMarker::holdMarkerHandoff(bool at_start)
{
    // Called at the early and/or late stop, or on checkpoint restore.
    fatal_if(roi.state != Session::Idle && roi.state != Session::Held,
             "Unexpected Marker handoff phase");
    auto *tc = heldOwner();
    fatal_if(at_start && tc->pcState().instAddr() != roi.start,
             "START takeover requires the held thread before START");
    roi.state = Session::Held;
}

void
CalibrationMarker::resumeMarkerHandoff()
{
    fatal_if(roi.state != Session::Held,
             "Marker resume requires a restored HANDOFF");
    auto *tc = heldOwner();
    fatal_if(!dynamic_cast<CPU *>(tc->getCpuPtr()),
             "Marker owner did not switch to O3");
    for (auto *member : roi.members) {
        if (member->linux_service_)
            member->linux_service_->start();
    }
    roi.state = roi.exec ? Session::AwaitExec : Session::Running;
    tc->activate();
    roi.system->setHandoffContext(InvalidContextID);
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
CalibrationMarker::captureReadTags(bool after_restore)
{
    auto &reads = marker_cpu_->firstReads;
    if (!reads)
        return;
    auto &tags = after_restore ? reads->atRestore.emplace() : reads->atStart;
    if (!after_restore) {
        for (unsigned i = 0; i < shared_fills_.size(); ++i) {
            const auto &record = shared_fills_[i];
            auto row = reads->sharedFills[i];
            for (unsigned col = 0; col < record.size(); ++col)
                row[col] = record[col];
        }
    }
    auto *tc = marker_cpu_->tcBase(0);
    auto *dtb = static_cast<X86ISA::TLB *>(tc->getMMUPtr()->dtb);
    X86ISA::CR3 cr3 = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3);
    X86ISA::CR4 cr4 = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr4);
    const uint16_t pcid = cr4.pcide ? cr3.pcid : 0;
    tags.dtlb = dtb->readPages4K(pcid);
    if (auto *shared = static_cast<X86ISA::TLB *>(dtb->nextLevel()))
        tags.stlb = shared->readPages4K(pcid);

    const auto &cfg = static_cast<const CalibrationMarkerParams &>(params());
    if (reads->codeBlocks) {
        auto *cache = dynamic_cast<ruby::CacheMemory *>(cfg.marker_icache_source);
        fatal_if(!cache || unsigned(cache->getNumBlocks()) != reads->codeBlocks,
                 "Inconsistent instruction tag capacity");
        const auto *frontend = marker_cpu_->frontend;
        const auto size = tc->getSystemPtr()->cacheLineSize();
        if (!after_restore) {
            for (unsigned i = 0; i < installed_code_.size(); ++i) {
                auto row = reads->codeLines[i];
                row[0] = installed_code_[i].first + 1;
                row[1] = installed_code_[i].second;
            }
        }
        unsigned count = 0;
        auto record = [&](Addr pa) {
            const bool buffered = frontend &&
                frontend->instructionBytes->matchesPhysicalBlock(pa, size);
            if (after_restore) {
                installed_code_.emplace_back(pa, buffered);
            } else {
                auto row = reads->codeLines[count++];
                row[2] = pa + 1;
                row[3] = buffered;
            }
        };
        for (int i = 0; i < cache->getNumBlocks(); ++i) {
            const Addr pa = cache->getAddressAtIdx(i);
            if (pa && cache->hasReadableData(pa))
                record(pa);
        }
        if (cache->hasReadableData(0))
            record(0);
    }
    if (auto *cache = dynamic_cast<ruby::CacheMemory *>(cfg.marker_fill_source)) {
        tags.cacheObserved = true;
        for (int i = 0; i < cache->getNumBlocks(); ++i) {
            const Addr pa = cache->getAddressAtIdx(i);
            if (pa && cache->hasReadableData(pa))
                tags.readable.insert(pa >> 6);
        }
        // getAddressAtIdx also returns zero on an empty way.
        if (cache->hasReadableData(0))
            tags.readable.insert(0);
    }
    if (cfg.warmup_ruby) {
        tags.homeObserved =
            ruby::snapshotSprHome(*cfg.warmup_ruby, tags.homeTags);
    }
    if (auto *cache = dynamic_cast<ruby::CacheMemory *>(cfg.marker_l2_source)) {
        // Only tag presence is observable here. Ownership and transient
        // states can still prevent a subsequent L2 data response.
        tags.l2Observed = true;
        for (int i = 0; i < cache->getNumBlocks(); ++i) {
            const Addr pa = cache->getAddressAtIdx(i);
            if (pa)
                tags.l2Tags.insert(pa >> 6);
        }
        if (const auto *zero = cache->lookup(0);
            zero && zero->m_Permission != ruby::AccessPermission_Invalid)
            tags.l2Tags.insert(0);
    }
}

void
CalibrationMarker::observeBoundary(bool begin)
{
    if (sampled_)
        marker_cpu_->accountParked();
    if (begin) {
        captureReadTags(false);
        marker_cpu_->beginMemoryObservation();
    } else {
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
        observeBoundary(begin);
        for (auto *marker : roi.members) {
            if (marker->sampled_)
                marker->observeBoundary(begin);
        }
        statistics::captureCalibrationEndpoint(
            marker_cpu_->cpuId(), marker_cpu_->clockPeriod(), begin,
            first || (!begin && roi.all(Phase::Ended)));
    }
    if (linux_service_ && begin)
        linux_service_->boundary(true, pc);
    endpoint_.notify({begin, inst->seqNum, pc, root, curTick()});
    report(begin ? "START" : "END");
}
} }
