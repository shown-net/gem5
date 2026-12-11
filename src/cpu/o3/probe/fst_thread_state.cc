// SPDX-License-Identifier: BSD-3-Clause
#include "cpu/o3/probe/fst_thread_state.hh"

#include <algorithm>
#include <cctype>
#include <cinttypes>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

#include "arch/x86/ldstflags.hh"
#include "arch/x86/regs/int.hh"
#include "arch/x86/regs/misc.hh"
#include "base/logging.hh"
#include "cpu/o3/cpu.hh"
#include "cpu/o3/dyn_inst.hh"
#include "cpu/thread_context.hh"
#include "mem/translating_port_proxy.hh"
#include "params/FstCapture.hh"
#include "sim/core.hh"
#include "sim/cur_tick.hh"
#include "thread_state_kernel_identity.hh"

namespace gem5::o3
{

FstThreadState::Group::Group(const std::string &directory)
{
    const auto oracle = directory + "/oracle";
    std::filesystem::create_directory(oracle);
    const auto path = oracle + "/thread-state-observation.jsonl";
    observation.reset(std::fopen(path.c_str(), "w"));
    fatal_if(!observation, "Cannot open FST thread-state observation %s", path);
}

FstThreadState::FstThreadState(const FstCaptureParams &params, CPU *cpu)
    : fst_core_id_(params.core), output_dir_(params.output_dir),
      sourceName("core" + std::to_string(params.core) + ".records.micro.fst"),
      functional_task_clock_(params.functional_task_clock),
      task_clock_cpu_(cpu),
      scheduler_account_out_pc_(params.scheduler_account_out_pc),
      scheduler_account_in_pc_(params.scheduler_account_in_pc),
      thread_state_marker_pc_(params.thread_state_marker_pc),
      scheduler_switch_pc_(params.scheduler_switch_pc),
      scheduler_wakeup_pc_(params.scheduler_wakeup_pc),
      scheduler_pid_offset_(params.scheduler_pid_offset),
      scheduler_state_offset_(params.scheduler_state_offset),
      scheduler_current_task_gs_offset_(params.scheduler_current_task_gs_offset),
      scheduler_profile_id_(params.scheduler_profile_id),
      scheduler_kernel_sha256_(params.scheduler_kernel_sha256)
{
    fatal_if(!thread_state_marker_pc_ || params.reference_only ||
                 !params.functional_retirement || !params.begin_pcs.empty(),
             "FST thread state requires continuous kernel retirement and a "
             "runtime identity marker");
    // The runner checks the actual ELF and each byte proof. Both audited
    // kernel variants use these committed scheduler ABI boundaries.
    fatal_if(!fastsim::audited_linux54_scheduler_kernel(scheduler_kernel_sha256_) ||
                 scheduler_switch_pc_ != 0xffffffff81600170ULL ||
                 scheduler_wakeup_pc_ != 0xffffffff810683b3ULL ||
                 scheduler_pid_offset_ != 0x758 || scheduler_state_offset_ != 0x10 ||
                 scheduler_current_task_gs_offset_ != 0x15d00,
             "FST thread state requires the audited kernel profile");
    fatal_if(functional_task_clock_ &&
                 (scheduler_account_out_pc_ != 0xffffffff81517a0aULL ||
                  scheduler_account_in_pc_ != 0xffffffff81067eefULL),
             "FST task clock requires the audited lifecycle cuts");
    fatal_if(scheduler_profile_id_.size() != 71 ||
                 scheduler_profile_id_.compare(0, 7, "sha256:") != 0 ||
                 !std::all_of(scheduler_profile_id_.begin() + 7,
                              scheduler_profile_id_.end(),
                              [](unsigned char c) { return std::isxdigit(c); }),
             "FST thread state requires the preflight scheduler profile SHA256");
}

void
FstThreadState::begin(uint64_t records)
{
    measurementStart = curTick();
    measurementStarted = true;
    warmupRecords = records;
    if (functional_task_clock_) {
        ensureTaskClockCounter();
        native_task_clock_.begin(curTick(), uint64_t(task_clock_cpu_->curCycle()),
                                 task_clock_cpu_->clockPeriod(), records);
    }
}

void
FstThreadState::observe(const DynInstPtr &inst, uint64_t ordinal,
                        bool measurement, bool user, bool completes_macro,
                        bool hardware_entry)
{
    if (functional_task_clock_)
        native_task_clock_.macro(completes_macro, hardware_entry);
    emitThreadState(inst, ordinal, measurement, user);
    observeTaskClockRetirement(ordinal + 1);
}

uint64_t
FstThreadState::retirementOwner(const DynInstPtr &inst, uint64_t ordinal,
                               bool measurement, bool user)
{
    ensureThreadStateOwner(inst, ordinal, measurement, user);
    return thread_state_owner_pointer_ ?
        session->tasks.at(thread_state_owner_pointer_).task_id : 0;
}

void
FstThreadState::finish(uint64_t records, uint64_t stream_hash, Tick common_end)
{
    fst_record_count_ = records;
    fst_memory_request_hash_ = stream_hash;
    commonEnd = common_end;
    closeTaskClock();
    finalizeThreadState();
}

void
FstThreadState::ensureThreadStateOwner(const DynInstPtr &inst, uint64_t ordinal,
                                 bool measurement, bool user)
{
    if (thread_state_initial_owner_ || !out_thread_state_) return;
    auto *tc = inst->tcBase();
    const uint64_t pointer = currentStateTask(tc, user);
    const StateTask &task = session->tasks.at(pointer);
    const std::string id = "core" + std::to_string(fst_core_id_) + ":e" +
                           std::to_string(thread_state_events_);
    const uint64_t asid = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) &
                          ~uint64_t(0xfff);
    std::ostringstream text;
    text << "{\"schema\":\"fastsim-thread-state-v1\",\"producer\":\"gem5-commit\","
         << "\"event_id\":\"" << id << "\",\"core_id\":" << fst_core_id_
         << ",\"record_ordinal\":" << ordinal
         << ",\"boundary\":\"before_record\",\"phase\":\""
         << (measurement ? "measurement" : "warmup")
         << "\",\"pc\":" << inst->pcState().instAddr()
         << ",\"observed_address_space_id\":" << asid
         << ",\"event_kind\":\"initial_owner\",\"task_id\":" << task.task_id
         << ",\"os_tid\":" << task.pid
         << ",\"state\":\"RUNNING\",\"scope_status\":\"context-boundary-proxy\"}";
    writeThreadStateRow(text.str(), id, ordinal, "initial_owner");
    thread_state_initial_owner_ = true;
    thread_state_owner_pointer_ = pointer;
    if (functional_task_clock_)
        native_task_clock_.initial(task.pid, user);
}
bool
FstThreadState::emitTaskClockCut(const DynInstPtr &inst, uint64_t ordinal, bool measurement)
{
    if (!functional_task_clock_)
        return false;
    const uint64_t pc=inst->pcState().instAddr();
    if (pc!=scheduler_account_out_pc_ && pc!=scheduler_account_in_pc_) return false;
    auto *tc=inst->tcBase();
    const bool outgoing=pc==scheduler_account_out_pc_;
    const uint64_t prev=tc->getReg(X86ISA::int_reg::Rbx);
    const uint64_t next=tc->getReg(outgoing?X86ISA::int_reg::R13:X86ISA::int_reg::R15);
    const uint64_t prev_id=registerStateTask(tc,prev),next_id=registerStateTask(tc,next);
    const auto prev_pid=session->tasks.at(prev).pid,next_pid=session->tasks.at(next).pid;
    const char *kind=outgoing?"account_out":"account_in";
    const std::string id="core"+std::to_string(fst_core_id_)+":e"+std::to_string(thread_state_events_);
    const uint64_t asid=tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3)&~uint64_t(0xfff);
    std::ostringstream text;
    text << "{\"schema\":\"fastsim-thread-state-v1\",\"producer\":\"gem5-commit\","
         << "\"event_id\":\"" << id << "\",\"core_id\":" << fst_core_id_
         << ",\"record_ordinal\":" << ordinal << ",\"boundary\":\"after_record\",\"phase\":\""
         << (measurement?"measurement":"warmup") << "\",\"pc\":" << pc
         << ",\"observed_address_space_id\":" << asid << ",\"event_kind\":\"" << kind
         << "\",\"prev_pid\":" << prev_pid << ",\"next_pid\":" << next_pid
         << ",\"prev_task_id\":" << prev_id << ",\"next_task_id\":" << next_id << "}";
    writeThreadStateRow(text.str(),id,ordinal,kind);
    const auto tick=uint64_t(curTick()),cycle=uint64_t(task_clock_cpu_->curCycle());
    const auto period=uint64_t(task_clock_cpu_->clockPeriod());
    if(outgoing)native_task_clock_.out(prev_pid,next_pid,tick,cycle,period,ordinal,
                                     taskClockContinuousCapture());
    else native_task_clock_.in(prev_pid,next_pid,tick,cycle,period,ordinal);
    return true;
}

void
FstThreadState::ensureTaskClockCounter()
{
    if (!functional_task_clock_ || native_task_clock_.observed()) return;
    const auto previous = task_clock_cpu_->observeCycleCounter();
    const auto state = previous.was_on ? task_clock::State::On :
        previous.was_sleeping ? task_clock::State::Sleep : task_clock::State::Wakeup;
    native_task_clock_.bootstrap(uint64_t(curTick()), uint64_t(task_clock_cpu_->curCycle()),
        uint64_t(task_clock_cpu_->clockPeriod()), previous.previous_cycle, state);
}

bool
FstThreadState::taskClockContinuousCapture() const
{
    return !thread_state_read_failures_ && !thread_state_identity_failures_;
}

std::string
FstThreadState::taskClockInitialResolution() const
{
    if (!native_task_clock_.initial_resolution() || !taskClockContinuousCapture()) return "null";
    std::ostringstream out;
    out << "{\"kind\":\"" << (native_task_clock_.initial_pid()==0 ?
        "first-account-out-idle-prefix-v1" : "first-account-out-task-prefix-v1") << "\",\"record_ordinal\":"
        << native_task_clock_.initial_resolution_ordinal()
        << ",\"prev_pid\":" << native_task_clock_.initial_pid() << ",\"source_stream_hash\":" << fst_memory_request_hash_ << '}';
    return out.str();
}

void
FstThreadState::onTaskClockActive(uint64_t delta)
{
    ensureTaskClockCounter();
    if (!native_task_clock_.closed()) native_task_clock_.active(delta);
}

void
FstThreadState::onTaskClockSleeping(bool sleeping)
{
    ensureTaskClockCounter();
    if (!native_task_clock_.closed()) native_task_clock_.sleeping(sleeping);
}

void
FstThreadState::onTaskClockCycles(uint64_t delta)
{
    ensureTaskClockCounter();
    if (!native_task_clock_.closed())
        native_task_clock_.cycles(delta, uint64_t(curTick()),
            uint64_t(task_clock_cpu_->curCycle()), uint64_t(task_clock_cpu_->clockPeriod()));
}

void
FstThreadState::observeTaskClockRetirement(uint64_t record_ordinal)
{
    if (!functional_task_clock_) return;
    ensureTaskClockCounter();
    native_task_clock_.observe_retirement(uint64_t(curTick()),
        uint64_t(task_clock_cpu_->curCycle()), uint64_t(task_clock_cpu_->clockPeriod()),
        record_ordinal);
}

void
FstThreadState::closeTaskClock()
{
    if (!functional_task_clock_ || native_task_clock_.closed()) return;
    native_task_clock_.end(uint64_t(curTick()), uint64_t(task_clock_cpu_->curCycle()),
        uint64_t(task_clock_cpu_->clockPeriod()), fst_record_count_);
}

std::string
FstThreadState::taskClockMetadata() const
{
    if (!functional_task_clock_) return "";
    std::ostringstream out;
    out << ",\"task_clock_contract\":\"" << task_clock::Contract
        << "\",\"task_clock_counter_domain\":\"" << task_clock::CounterDomain
        << "\",\"task_clock_initial_known\":" << (native_task_clock_.initial_known()?"true":"false")
        << ",\"task_clock_initial_enabled\":" << (native_task_clock_.initial_enabled()?"true":"false")
        << ",\"task_clock_initial_pid\":" << native_task_clock_.initial_pid()
        << ",\"task_clock_continuous_capture\":" << (taskClockContinuousCapture()?"true":"false")
        << ",\"task_clock_initial_resolution\":" << taskClockInitialResolution()
        << ",\"task_clock_common_cut_complete\":"
        << (native_task_clock_.closed() && commonEnd ? "true":"false");
    return out.str();
}

void
FstThreadState::finalizeTaskClock()
{
    if (!functional_task_clock_) return;
    std::set<int32_t> tasks;
    for (const auto &entry : session->tasks)
        if (entry.second.runtime_id && entry.second.pid > 0) tasks.insert(entry.second.pid);
    uint64_t active=0, other=0, transition=0, unknown=0, macros=0;
    for (const auto &span : native_task_clock_.intervals()) {
        if (native_task_clock_.resolved_prefix(span) && taskClockContinuousCapture()) {
            if(tasks.count(span.pid))active += span.active_cycles;
            else other += span.active_cycles;
        }
        else if (!span.known) unknown += span.active_cycles;
        else if (!span.enabled) transition += span.active_cycles;
        else if (tasks.count(span.pid)) active += span.active_cycles;
        else other += span.active_cycles;
    }
    for (auto pid : tasks) {
        macros += native_task_clock_.task_macros(pid);
        if (native_task_clock_.halted_pids().count(pid))
            native_task_clock_.reject("unsupported-workload-active-halt");
    }
    if (!native_task_clock_.closed()) native_task_clock_.reject("missing-native-common-cut");
    if (tasks.empty()) native_task_clock_.reject("missing-native-runtime-task-population");
    bool begin=false;
    for (const auto &snapshot : native_task_clock_.snapshots())
        if (snapshot.kind=="roi_begin") {begin=true;if(!snapshot.known &&
            !(native_task_clock_.initial_resolution() && taskClockContinuousCapture() &&
              snapshot.record_ordinal<=native_task_clock_.initial_resolution_ordinal()))
            native_task_clock_.reject("native-roi-initial-eligibility-unknown");}
    if (!begin) native_task_clock_.reject("missing-native-roi-begin");
    if (unknown) native_task_clock_.reject("unknown-native-task-clock-coverage");
    const std::string source=sourceName;
    std::ofstream out(output_dir_+"/oracle/task-clock-native-core"+std::to_string(fst_core_id_)+".json");
    if (!out) throw std::runtime_error("cannot open independent task clock oracle");
    out << "{\"schema\":\"gem5-task-clock-native-v1\",\"oracle_only\":true,"
        << "\"contract\":\"" << task_clock::Contract << "\",\"counter_domain\":\"" << task_clock::CounterDomain
        << "\",\"core_id\":" << fst_core_id_ << ",\"source_file\":\"" << source
        << "\",\"source_record_count\":" << fst_record_count_
        << ",\"source_stream_hash\":" << fst_memory_request_hash_
        << ",\"warmup_records\":" << warmupRecords
        << ",\"measurement_records\":" << fst_record_count_-warmupRecords
        << ",\"kernel_sha256\":\"" << scheduler_kernel_sha256_
        << "\",\"profile_id\":\"" << scheduler_profile_id_
        << "\",\"common_start_tick\":" << measurementStart
        << ",\"common_end_tick\":" << commonEnd
        << ",\"clock_period_ticks\":" << uint64_t(task_clock_cpu_->clockPeriod())
        << ",\"ticks_per_second\":" << uint64_t(sim_clock::Frequency)
        << ",\"initial_known\":" << (native_task_clock_.initial_known()?"true":"false")
        << ",\"initial_enabled\":" << (native_task_clock_.initial_enabled()?"true":"false")
        << ",\"initial_pid\":" << native_task_clock_.initial_pid()
        << ",\"initial_resolution\":" << taskClockInitialResolution()
        << ",\"common_cut_complete\":" << (native_task_clock_.closed()?"true":"false")
        << ",\"active_cycles\":" << active << ",\"other_active_cycles\":" << other
        << ",\"transition_active_cycles\":" << transition << ",\"unknown_active_cycles\":" << unknown
        << ",\"task_macro_instructions\":" << macros
        << ",\"perf_equivalence\":\"unverified\",\"active_counter_source\":\"BaseCPU::ActiveCycles/Cycles/Sleeping\","
        << "\"valid\":" << (native_task_clock_.valid()?"true":"false") << ",\"task_ids\":[";
    bool comma=false;for(auto pid:tasks){if(comma)out<<',';comma=true;out<<pid;}out<<"],";
    native_task_clock_.write_json(out);out<<"}\n";out.close();
    if (!out) throw std::runtime_error("failed writing independent task clock oracle");
}

// These internal PCs are byte-proved by the same exact-build profile as the
// public entries. They never apply to another kernel or guessed layout.
bool
FstThreadState::isThreadStateHook(uint64_t pc) const
{
    return pc == thread_state_marker_pc_ || pc == scheduler_switch_pc_ ||
        pc == scheduler_wakeup_pc_ || pc == 0xffffffff81517740ULL ||
        pc == 0xffffffff81517803ULL || pc == 0xffffffff81517851ULL ||
        pc == 0xffffffff810a021aULL || pc == 0xffffffff8109f97bULL ||
        (functional_task_clock_ && (pc == scheduler_account_out_pc_ || pc == scheduler_account_in_pc_));
}

void
FstThreadState::open(std::shared_ptr<Group> group)
{
    session = group ? std::move(group) : std::make_shared<Group>(output_dir_);
    const auto path = output_dir_ + "/thread-state-core" +
        std::to_string(fst_core_id_) + ".jsonl";
    out_thread_state_.reset(std::fopen(path.c_str(), "w"));
    fatal_if(!out_thread_state_, "Cannot open FST thread-state sidecar %s", path);
}

void
FstThreadState::readThreadStateMemory(gem5::ThreadContext *tc, uint64_t address,
                                     void *data, size_t size)
{
    if (!tc || address < 0xffff800000000000ULL ||
        !TranslatingPortProxy(tc, X86ISA::CPL0FlagBit)
             .tryReadBlob(address, data, size)) {
        ++thread_state_read_failures_;
        throw std::runtime_error("thread-state kernel virtual-memory read failed");
    }
}

uint64_t
FstThreadState::currentStateTask(gem5::ThreadContext *tc, bool user)
{
    const uint64_t gs = tc->readMiscRegNoEffect(user ?
        X86ISA::misc_reg::KernelGsBase : X86ISA::misc_reg::GsBase);
    uint64_t pointer = 0;
    readThreadStateMemory(tc, gs + scheduler_current_task_gs_offset_, &pointer, sizeof(pointer));
    registerStateTask(tc, pointer);
    return pointer;
}

uint64_t
FstThreadState::registerStateTask(gem5::ThreadContext *tc, uint64_t pointer)
{
    int32_t pid = -1;
    const auto boot_pid = fastsim::known_linux54_boot_task_pid(
        scheduler_kernel_sha256_, pointer);
    if (boot_pid) {
        // An observer's cold functional page walk can encounter a pending
        // Ruby read response. Avoid that walk only for the independently
        // audited, immutable static boot-task PID; never guess a live PID.
        pid = *boot_pid;
    } else {
        readThreadStateMemory(tc, pointer + scheduler_pid_offset_, &pid, sizeof(pid));
    }
    if (pid < 0) {
        ++thread_state_identity_failures_;
        throw std::runtime_error("thread-state task has invalid negative PID");
    }
    const auto existing = session->tasks.find(pointer);
    if (existing != session->tasks.end()) {
        if (existing->second.pid != pid) {
            ++thread_state_identity_failures_;
            throw std::runtime_error("thread-state task pointer recycling unsupported");
        }
        return existing->second.task_id;
    }
    // Each CPU has its own PID=0 idle task. Positive PID reuse is unsupported.
    if (pid && session->tasksByPid.count(pid)) {
        ++thread_state_identity_failures_;
        throw std::runtime_error("thread-state PID recycling or namespace mismatch unsupported");
    }
    StateTask task;
    task.pid = pid;
    task.task_id = ++session->taskSequence;
    session->tasks.emplace(pointer, task);
    if (pid) session->tasksByPid[pid] = pointer;
    return task.task_id;
}

void
FstThreadState::writeThreadStateRow(const std::string &body, const std::string &event_id,
                             uint64_t ordinal, const char *kind)
{
    const int written = std::fprintf(out_thread_state_.get(), "%s\n", body.c_str());
    const int observed = std::fprintf(session->observation.get(),
        "{\"schema\":\"fastsim-thread-state-observation-v1\",\"oracle_only\":true,"
        "\"event_id\":\"%s\",\"event_kind\":\"%s\",\"core_id\":%d,"
        "\"record_ordinal\":%" PRIu64 ",\"commit_tick\":%" PRIu64 "}\n",
        event_id.c_str(), kind, fst_core_id_, ordinal, uint64_t(curTick()));
    if (written < 0 || observed < 0)
        throw std::runtime_error("failed writing thread-state fact or observation");
    ++thread_state_events_;
}

void
FstThreadState::emitThreadState(const DynInstPtr &inst, uint64_t ordinal,
                                bool measurement, bool user) try
{
    if (!out_thread_state_ || !inst || !inst->tcBase()) return;
    const uint64_t pc = inst->pcState().instAddr();
    if (thread_state_initial_owner_ && !isThreadStateHook(pc)) return;
    auto *tc = inst->tcBase();
    const uint64_t asid = tc->readMiscRegNoEffect(X86ISA::misc_reg::Cr3) & ~uint64_t(0xfff);
    const auto row = [&](const char *kind, const char *boundary) {
        std::ostringstream text;
        text << "{\"schema\":\"fastsim-thread-state-v1\",\"producer\":\"gem5-commit\","
             << "\"event_id\":\"core" << fst_core_id_ << ":e" << thread_state_events_ << "\","
             << "\"core_id\":" << fst_core_id_ << ",\"record_ordinal\":" << ordinal
             << ",\"boundary\":\"" << boundary << "\",\"phase\":\""
             << (measurement ? "measurement" : "warmup") << "\",\"pc\":" << pc
             << ",\"observed_address_space_id\":" << asid << ",\"event_kind\":\"" << kind << "\"";
        return text;
    };
    const auto eventId = [&]() {
        return "core" + std::to_string(fst_core_id_) + ":e" + std::to_string(thread_state_events_);
    };
    ensureThreadStateOwner(inst, ordinal, measurement, user);
    if (isRomMicroPC(inst->pcState().microPC()))
        return;
    // All hooks observe the last committed micro-op of the FIRST instruction
    // at the audited entry PC. push %rbp/nop/mov %eax leave ABI args intact.
    if (inst->staticInst->isMicroop() && !inst->staticInst->isLastMicroop()) return;
    if (!user && emitTaskClockCut(inst, ordinal, measurement)) return;
    if (!user && pc == 0xffffffff81517740ULL) {
        // Reset at every __schedule invocation, including no-switch returns.
        thread_state_schedule_pointer_ = currentStateTask(tc, false);
        thread_state_schedule_seen_ = true;
        thread_state_schedule_state_ = 0;
        thread_state_dequeue_sleep_ = false;
        return;
    }
    if (!user && pc == 0xffffffff81517803ULL) {
        if (thread_state_schedule_seen_ &&
            thread_state_schedule_pointer_ == tc->getReg(X86ISA::int_reg::Rbx))
            thread_state_schedule_state_ = tc->getReg(X86ISA::int_reg::Rax);
        return;
    }
    if (!user && pc == 0xffffffff81517851ULL) {
        // The unique fallthrough from deactivate_task(..., 9) proves the
        // sleep decision even when a later remote wake changes task->state.
        if (thread_state_schedule_seen_ && thread_state_schedule_state_ &&
            thread_state_schedule_pointer_ == tc->getReg(X86ISA::int_reg::Rbx)) {
            thread_state_dequeue_sleep_ = true;
            ++thread_state_dequeue_sleeps_;
        }
        return;
    }
    if (!user && (pc == 0xffffffff810a021aULL || pc == 0xffffffff8109f97bULL)) {
        const uint64_t pointer = tc->getReg(X86ISA::int_reg::Rbp);
        registerStateTask(tc, pointer);
        const int32_t pid = session->tasks.at(pointer).pid;
        auto wait = session->pendingWaits.find(pid);
        if (wait != session->pendingWaits.end()) {
            const uint64_t queue = tc->getReg(X86ISA::int_reg::Rbx);
            if (pc == 0xffffffff810a021aULL) {
                // q has actually joined the plist, under its bucket lock.
                // A retry within this syscall starts a new queue incarnation.
                wait->second.queue_pointer = queue;
                wait->second.kernel_selected = false;
                ++thread_state_futex_enqueues_;
            } else if (wait->second.queue_pointer == queue) {
                wait->second.kernel_selected = true;
                ++thread_state_futex_selected_;
            }
        }
        return;
    }
    if (pc == thread_state_marker_pc_) {
        if (!user) throw std::runtime_error("thread-state runtime marker is not user-side");
        const uint64_t kind = tc->getReg(X86ISA::int_reg::Rdi);
        const uint64_t runtime = tc->getReg(X86ISA::int_reg::Rsi);
        const uint64_t tid = tc->getReg(X86ISA::int_reg::Rdx);
        const uint64_t request = tc->getReg(X86ISA::int_reg::Rcx);
        const uint64_t object = tc->getReg(X86ISA::int_reg::R8);
        const uint64_t detail = tc->getReg(X86ISA::int_reg::R9);
        if (kind < 1 || kind > 5 || !runtime || !tid || tid > INT32_MAX ||
            (kind != 1 && (!request || !object)))
            throw std::runtime_error("invalid thread-state runtime marker ABI");
        const uint64_t pointer = currentStateTask(tc, true);
        StateTask &task = session->tasks.at(pointer);
        if (thread_state_owner_pointer_ != pointer)
            throw std::runtime_error("runtime current task differs from recorded owner");
        if (uint64_t(task.pid) != tid ||
            (task.runtime_id && task.runtime_id != runtime) ||
            (session->tasksByRuntimeId.count(runtime) && session->tasksByRuntimeId.at(runtime) != pointer)) {
            ++thread_state_identity_failures_;
            throw std::runtime_error("runtime TID differs from actual kernel task or identity recycled");
        }
        if (kind == 1) {
            if (!detail || detail > INT32_MAX || (task.tgid && task.tgid != detail))
                throw std::runtime_error("invalid or changed OS TGID identity marker");
            task.runtime_id = runtime;
            task.tgid = detail;
            session->tasksByRuntimeId[runtime] = pointer;
        } else if (!task.runtime_id || !task.tgid) {
            throw std::runtime_error("wait marker lacks initial OS/runtime identity mapping");
        }
        const char *names[] = {"", "identity", "wait_attempt", "wait_return", "wake_attempt", "wake_return"};
        const std::string id = eventId();
        const bool wait = kind == 2 || kind == 3;
        auto &pending = wait ? session->pendingWaits : session->pendingWakes;
        if (kind == 2 || kind == 4) {
            if (pending.count(task.pid)) throw std::runtime_error("overlapping runtime request unsupported");
            pending[task.pid] = StateRequest{request, object, id};
        } else if (kind == 3 || kind == 5) {
            const auto found = pending.find(task.pid);
            if (found == pending.end() || found->second.request_id != request || found->second.object != object)
                throw std::runtime_error("request return lacks matching attempt");
        }
        auto text = row(names[kind], "after_record");
        text << ",\"task_id\":" << task.task_id << ",\"runtime_thread_id\":" << runtime
             << ",\"os_tid\":" << tid << ",\"os_tgid\":" << task.tgid
             << ",\"address_space_id\":" << asid << ",\"request_id\":" << request
             << ",\"sync_object_id\":" << object << ",\"detail\":";
        if (kind == 3 || kind == 5) text << int64_t(detail);
        else text << detail;
        if (kind == 3 || kind == 5) {
            text << ",\"attempt_event_id\":\"" << pending.at(task.pid).event_id << "\"";
            pending.erase(task.pid);
        }
        text << "}";
        writeThreadStateRow(text.str(), id, ordinal, names[kind]);
    } else if (!user && pc == scheduler_switch_pc_) {
        const uint64_t prev = tc->getReg(X86ISA::int_reg::Rdi);
        const uint64_t next = tc->getReg(X86ISA::int_reg::Rsi);
        const uint64_t prev_id = registerStateTask(tc, prev);
        const uint64_t next_id = registerStateTask(tc, next);
        uint64_t raw_state = 0;
        readThreadStateMemory(tc, prev + scheduler_state_offset_, &raw_state, sizeof(raw_state));
        if (thread_state_owner_pointer_ != prev)
            throw std::runtime_error("switch previous task differs from recorded owner");
        const uint64_t preempt = uint32_t(tc->getReg(X86ISA::int_reg::R15));
        if (preempt > 1) throw std::runtime_error("invalid audited switch preempt register");
        // A wake may already have returned a dequeued task to TASK_RUNNING
        // by the switch hook. An observed zero must not arm a new block.
        const bool blocked = !preempt && raw_state &&
            thread_state_schedule_seen_ &&
            thread_state_schedule_pointer_ == prev && thread_state_dequeue_sleep_;
        if (blocked) raw_state = thread_state_schedule_state_;
        auto &prev_task = session->tasks.at(prev);
        auto &next_task = session->tasks.at(next);
        const auto id = eventId();
        auto text = row("sched_switch", "after_record");
        text << ",\"prev_pid\":" << prev_task.pid
             << ",\"next_pid\":" << next_task.pid
             << ",\"prev_task_id\":" << prev_id << ",\"next_task_id\":" << next_id
             << ",\"preempt\":" << (preempt ? "true" : "false")
             << ",\"raw_state\":" << raw_state << ",\"state_status\":\""
             << (blocked ? "verified-dequeue-sleep" : "state-at-switch-hook")
             << "\",\"state_can_race_wakeup\":" << (blocked ? "false" : "true")
             << ",\"scope_status\":\"task-oncpu-switch-entry-v1\"}";
        writeThreadStateRow(text.str(), id, ordinal, "sched_switch");
        next_task.blockedSwitchEvent.clear();
        if (blocked && prev != next && prev_task.pid > 0)
            prev_task.blockedSwitchEvent = id;
        thread_state_owner_pointer_ = next;
        thread_state_schedule_seen_ = false;
        thread_state_dequeue_sleep_ = false;
    } else if (!user && pc == scheduler_wakeup_pc_) {
        const uint64_t pointer = tc->getReg(X86ISA::int_reg::Rdi);
        const uint64_t target_id = registerStateTask(tc, pointer);
        auto &target = session->tasks.at(pointer);
        const int32_t target_pid = target.pid;
        const uint64_t source_pointer = currentStateTask(tc, false);
        const StateTask source = session->tasks.at(source_pointer);
        auto text = row("wakeup", "after_record");
        text << ",\"target_pid\":" << target_pid << ",\"target_task_id\":" << target_id
             << ",\"source_pid\":" << source.pid << ",\"source_task_id\":" << source.task_id;
        const auto waiting = session->pendingWaits.find(target_pid);
        const auto waking = session->pendingWakes.find(source.pid);
        const bool paired = waiting != session->pendingWaits.end();
        const bool queued = paired && waiting->second.queue_pointer;
        const bool cause = paired && waking != session->pendingWakes.end() &&
                           waiting->second.object == waking->second.object;
        if (paired) {
            text << ",\"request_id\":" << waiting->second.request_id
                 << ",\"sync_object_id\":" << waiting->second.object
                 << ",\"wait_attempt_event_id\":\"" << waiting->second.event_id << "\"";
        } else {
            text << ",\"request_id\":null,\"wait_attempt_event_id\":null";
        }
        if (cause) {
            text << ",\"candidate_wake_request_id\":" << waking->second.request_id
                 << ",\"candidate_wake_attempt_event_id\":\"" << waking->second.event_id << "\"";
        }
        // A runtime syscall bracket and matching virtual object do not exclude
        // an interrupt/signal waking the task. Preserve a candidate for audit,
        // but do not promote it into a functional predecessor without an
        // independently verified kernel futex call path.
        ++thread_state_unknown_wake_causes_;
        text << ",\"wake_request_id\":null,\"wake_attempt_event_id\":null,\"cause_status\":\"unknown\"";
        text << ",\"wait_request_association\":\"" << (queued ? "verified-futex-queue" : (paired ? "pending-runtime-attempt" : "unknown")) << "\"";
        text << ",\"kernel_futex_selected\":"
             << (queued && waiting->second.kernel_selected ? "true" : "false");
        // The audited wake path acknowledges TASK_RUNNING. Bind its first
        // non-self acknowledgement to this task lifetime's observed block.
        if (pointer != source_pointer && !target.blockedSwitchEvent.empty()) {
            text << ",\"blocked_switch_event_id\":\""
                 << target.blockedSwitchEvent << "\"";
            target.blockedSwitchEvent.clear();
        }
        text << ",\"kernel_state_after_wake\":0,\"target_state\":\"RUNNING_OR_RUNNABLE\","
             << "\"self_wakeup\":" << (pointer == source_pointer ? "true" : "false")
             << ",\"scope_status\":\"context-boundary-proxy\"}";
        writeThreadStateRow(text.str(), eventId(), ordinal, "wakeup");
    }
}
catch (const std::exception &error)
{
    // An exception escaping the event loop can deadlock GlobalSyncEvent's
    // destructor while other event queues wait on its barrier. Reject capture
    // immediately, preserving the reason and every functional input guard.
    panic("thread-state capture rejected: core=%d ordinal=%" PRIu64
          " pc=%" PRIx64 " reason=%s", fst_core_id_, ordinal,
          inst ? uint64_t(inst->pcState().instAddr()) : uint64_t(0), error.what());
}

void
FstThreadState::finalizeThreadState()
{
    if (!out_thread_state_) return;
    if (std::fflush(out_thread_state_.get()) || std::fflush(session->observation.get()))
        throw std::runtime_error("failed flushing thread-state outputs");
    const std::string path = output_dir_ + "/thread-state-metadata-core" +
                             std::to_string(fst_core_id_) + ".json";
    std::FILE *file = std::fopen(path.c_str(), "w");
    if (!file) throw std::runtime_error("cannot open thread-state metadata");
    const std::string source = sourceName;
    const uint64_t warmup_records = warmupRecords;
    // Certification concerns this named committed switch-entry convention,
    // not perf's earlier scheduler cut. Every retained source stays open to
    // the global target event; no per-core retirement timeout closes a tail.
    const bool complete = measurementStarted && commonEnd &&
        thread_state_initial_owner_ && thread_state_owner_pointer_ &&
        taskClockContinuousCapture();
    const char *certified = complete ? "true" : "false";
    const int written = std::fprintf(file,
        "{\"schema\":\"fastsim-thread-state-metadata-v1\",\"core_id\":%d,"
        "\"source_file\":\"%s\",\"source_record_count\":%" PRIu64 ","
        "\"total_records\":%" PRIu64 ",\"warmup_records\":%" PRIu64 ","
        "\"measurement_records\":%" PRIu64 ","
        "\"event_count\":%" PRIu64 ",\"kernel_profile_id\":\"%s\","
        "\"kernel_sha256\":\"%s\","
        "\"initial_owner\":%s,\"coverage_status\":\"%s\","
        "\"scope_status\":\"task-oncpu-switch-entry-v1\",\"strict_active_scope\":false,"
        "\"accounting_contract\":\"task-oncpu-switch-entry-v1\","
        "\"kernel_stream_complete\":%s,\"common_cut_complete\":%s,"
        "\"owner_continuity_to_common_cut\":%s,"
        "\"common_cut_id\":\"first-core-target-common-end-v1\","
        "\"perf_equivalence\":\"unverified\","
        "\"dequeue_sleep_facts\":%" PRIu64 ",\"futex_enqueue_facts\":%" PRIu64 ","
        "\"futex_selected_facts\":%" PRIu64 ","
        "\"read_failures\":%" PRIu64 ",\"identity_failures\":%" PRIu64 ","
        "\"unretained_hook_events\":%" PRIu64 ","
        "\"unknown_wake_causes\":%" PRIu64 ",\"pending_wait_requests_global\":%zu,"
        "\"capabilities\":[\"os-pid\",\"runtime-tgid\",\"wait-request\",\"switch\",\"actual-wakeup-target\"],"
        "\"limitations\":[\"no-pid-namespace\",\"no-fork-or-tid-reuse\",\"opaque-first-seen-task-incarnation\","
        "\"state-at-switch-can-race-wakeup\",\"kernel-futex-cause-unverified\","
        "\"no-strict-perf-context-cut\"],"
        "\"end_reason\":\"%s\"%s}\n",
        fst_core_id_, source.c_str(), fst_record_count_, fst_record_count_,
        warmup_records, fst_record_count_ - warmup_records, thread_state_events_,
        scheduler_profile_id_.c_str(), scheduler_kernel_sha256_.c_str(),
        thread_state_initial_owner_ ? "true" : "false", complete ? "complete" : "partial",
        certified, certified, certified, thread_state_dequeue_sleeps_,
        thread_state_futex_enqueues_, thread_state_futex_selected_,
        thread_state_read_failures_, thread_state_identity_failures_, uint64_t(0),
        thread_state_unknown_wake_causes_, session->pendingWaits.size(),
        commonEnd ? "first_core_target_common_end" : "simulation_exit",
        taskClockMetadata().c_str());
    const int closed = std::fclose(file);
    if (written < 0 || closed) throw std::runtime_error("failed writing thread-state metadata");
    finalizeTaskClock();
    // Independent clock observation: the public serial measurement marker and
    // common target end delimit elapsed time on every core. No active count is
    // certified by these partial scheduler hooks, and no timestamps enter FST.
    const std::string time_path = output_dir_ + "/oracle/time-accounting-core" +
                                  std::to_string(fst_core_id_) + ".json";
    std::ofstream time_file(time_path);
    if (!time_file) throw std::runtime_error("cannot open thread-state time accounting oracle");
    const auto clock_period = uint64_t(task_clock_cpu_->clockPeriod());
    const bool elapsed_available = measurementStarted && clock_period &&
        commonEnd >= measurementStart;
    time_file.precision(17);
    time_file << "{\"schema\":\"gem5-time-accounting-v1\",\"oracle_only\":true,"
              << "\"core_id\":" << fst_core_id_
              << ",\"accounting_contract\":\"task-oncpu-switch-entry-v1\","
              << "\"kernel_stream_complete\":" << certified
              << ",\"common_cut_complete\":" << certified
              << ",\"owner_continuity_to_common_cut\":" << certified
              << ",\"common_cut_id\":\"first-core-target-common-end-v1\","
              << "\"scope\":\"user-plus-kernel\",\"active_scope\":\"workload-task\","
              << "\"active_status\":\"proxy-scheduler-boundary\",\"active_cycles\":null,"
              << "\"inactive_cycles\":null,\"unknown_cycles\":null,"
              << "\"active_source\":\"kernel-hook-observations\",\"active_cpi\":null,"
              << "\"elapsed_source\":\"external-measurement-and-first-core-target\","
              << "\"common_start_tick\":" << measurementStart
              << ",\"common_end_tick\":" << commonEnd
              << ",\"clock_period_ticks\":" << clock_period
              << ",\"ticks_per_second\":" << uint64_t(sim_clock::Frequency)
              << ",\"elapsed_status\":\"" << (elapsed_available ? "available" : "unavailable")
              << "\",\"elapsed_reference_cycles\":";
    if (elapsed_available) {
        const double ticks = double(commonEnd - measurementStart);
        time_file << ticks / double(clock_period)
                  << ",\"elapsed_time_seconds\":" << ticks / double(sim_clock::Frequency)
                  << ",\"reference_frequency_hz\":" << double(sim_clock::Frequency) / double(clock_period);
    } else {
        time_file << "null,\"elapsed_time_seconds\":null,\"reference_frequency_hz\":null";
    }
    time_file << "}\n";
    time_file.close();
    if (!time_file) throw std::runtime_error("failed writing thread-state time accounting oracle");
    if (std::fclose(out_thread_state_.release()))
        throw std::runtime_error("failed closing thread-state sidecar");
}

} // namespace gem5::o3
