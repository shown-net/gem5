// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_PROBE_FST_THREAD_STATE_HH__
#define __CPU_O3_PROBE_FST_THREAD_STATE_HH__

#include <cstdio>
#include <memory>
#include <string>
#include <unordered_map>

#include "base/types.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/o3/probe/native_task_clock.hh"

namespace gem5
{

struct FstCaptureParams;
class ThreadContext;

namespace o3
{

class CPU;

class FstThreadState
{
    struct StateTask
    {
        uint64_t task_id = 0;
        int32_t pid = -1;
        uint64_t runtime_id = 0;
        uint64_t tgid = 0;
        std::string blockedSwitchEvent;
    };

    struct StateRequest
    {
        uint64_t request_id = 0;
        uint64_t object = 0;
        std::string event_id;
        uint64_t queue_pointer = 0;
        bool kernel_selected = false;
    };

  public:
    struct Group
    {
        explicit Group(const std::string &directory);
        std::unique_ptr<std::FILE, decltype(&std::fclose)>
            observation{nullptr, &std::fclose};
        uint64_t taskSequence = 0;
        std::unordered_map<uint64_t, StateTask> tasks;
        std::unordered_map<int32_t, uint64_t> tasksByPid;
        std::unordered_map<uint64_t, uint64_t> tasksByRuntimeId;
        std::unordered_map<int32_t, StateRequest> pendingWaits;
        std::unordered_map<int32_t, StateRequest> pendingWakes;
    };

    FstThreadState(const FstCaptureParams &params, CPU *cpu);
    void open(std::shared_ptr<Group> group);
    std::shared_ptr<Group> group() const { return session; }

    void onTaskClockActive(uint64_t delta);
    void onTaskClockSleeping(bool sleeping);
    void onTaskClockCycles(uint64_t delta);
    void begin(uint64_t records);
    void observe(const DynInstPtr &inst, uint64_t ordinal, bool measurement,
                 bool user, bool completes_macro, bool hardware_entry);
    void finish(uint64_t records, uint64_t stream_hash, Tick common_end);
    uint64_t retirementOwner(const DynInstPtr &inst, uint64_t ordinal,
                             bool measurement, bool user);
    bool initialOwner() const { return thread_state_initial_owner_; }
    bool ownershipComplete() const {
        return initialOwner() && thread_state_owner_pointer_ &&
            !readFailures() && !identityFailures() &&
            taskClockContinuousCapture();
    }
    uint64_t readFailures() const { return thread_state_read_failures_; }
    uint64_t identityFailures() const { return thread_state_identity_failures_; }

  private:
    void ensureTaskClockCounter();
    bool taskClockContinuousCapture() const;
    std::string taskClockInitialResolution() const;
    bool emitTaskClockCut(const DynInstPtr &inst, uint64_t ordinal,
                          bool measurement);
    void closeTaskClock();
    void observeTaskClockRetirement(uint64_t record_ordinal);
    void finalizeTaskClock();
    std::string taskClockMetadata() const;

    bool isThreadStateHook(uint64_t pc) const;
    void emitThreadState(const DynInstPtr &inst, uint64_t ordinal,
                         bool measurement, bool user);
    void ensureThreadStateOwner(const DynInstPtr &inst, uint64_t ordinal,
                                bool measurement, bool user);
    void writeThreadStateRow(const std::string &body,
                             const std::string &event_id, uint64_t ordinal,
                             const char *kind);
    void finalizeThreadState();
    void readThreadStateMemory(ThreadContext *tc, uint64_t address,
                               void *data, size_t size);
    uint64_t currentStateTask(ThreadContext *tc, bool user);
    uint64_t registerStateTask(ThreadContext *tc, uint64_t pointer);

    std::shared_ptr<Group> session;
    const int fst_core_id_;
    const std::string output_dir_;
    const std::string sourceName;
    const bool functional_task_clock_;
    CPU *const task_clock_cpu_;
    const Addr scheduler_account_out_pc_, scheduler_account_in_pc_;
    const Addr thread_state_marker_pc_, scheduler_switch_pc_, scheduler_wakeup_pc_;
    const uint64_t scheduler_pid_offset_, scheduler_state_offset_,
        scheduler_current_task_gs_offset_;
    const std::string scheduler_profile_id_, scheduler_kernel_sha256_;

    task_clock::Ledger native_task_clock_;
    std::unique_ptr<std::FILE, decltype(&std::fclose)>
        out_thread_state_{nullptr, &std::fclose};
    uint64_t thread_state_events_ = 0;
    uint64_t thread_state_read_failures_ = 0;
    uint64_t thread_state_unknown_wake_causes_ = 0;
    uint64_t thread_state_identity_failures_ = 0;
    bool thread_state_initial_owner_ = false;
    uint64_t thread_state_owner_pointer_ = 0;
    uint64_t thread_state_schedule_pointer_ = 0;
    uint64_t thread_state_schedule_state_ = 0;
    bool thread_state_schedule_seen_ = false;
    bool thread_state_dequeue_sleep_ = false;
    uint64_t thread_state_dequeue_sleeps_ = 0;
    uint64_t thread_state_futex_enqueues_ = 0;
    uint64_t thread_state_futex_selected_ = 0;
    uint64_t fst_record_count_ = 0;
    uint64_t fst_memory_request_hash_ = 0;
    uint64_t warmupRecords = 0;
    Tick measurementStart = 0;
    Tick commonEnd = 0;
    bool measurementStarted = false;
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_PROBE_FST_THREAD_STATE_HH__
