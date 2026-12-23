// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_INT_EXECUTION_HH__
#define __CPU_O3_INT_EXECUTION_HH__

#include <array>
#include <cassert>
#include <functional>
#include <limits>
#include <list>
#include <unordered_map>
#include <variant>
#include <vector>

#include "base/bitfield.hh"
#include "base/statistics.hh"
#include "cpu/inst_seq.hh"
#include "cpu/instruction_action.hh"
#include "cpu/int_execution_info.hh"
#include "cpu/o3/dyn_inst_ptr.hh"
#include "cpu/reg_class.hh"
#include "params/ExecutionPorts.hh"
#include "params/ExecutionPort.hh"
#include "params/IntExecutionResource.hh"
#include "params/IntegerALU.hh"
#include "params/IntegerDivider.hh"
#include "params/ResultForwarding.hh"
#include "params/ResultPathRule.hh"
#include "sim/eventq.hh"
#include "sim/sim_object.hh"

namespace gem5::o3
{

class CPU;
class FUPool;
class InstructionQueue;
class IntExecutionResource;
class ResultForwarding;

struct OperandReadEndpoint
{
    DynInstPtr inst;
    IntExecutionResource *resource;
    ResultForwarding *forwarding;
    unsigned port;
    Tick start;
    Cycles latency;
};

// Value bypass, completion and PRF write are ordered by the IQ at the
// delivery point. Only the last endpoint owns the completion credit.
struct IntegerEndpoint
{
    enum class Kind { Value, Completion, Writeback };
    Kind kind;
    IntExecutionResource *resource;
    CPU *cpu;
    DynInstPtr inst;
    InstructionQueue *queue;
    bool notify;
    bool sameTick;
    std::vector<RegVal> inputs;
    void process();
};

class ResultPathRule : public SimObject
{
  public:
    const bool anyProducer, anyConsumer;
    const IntExecutionFamily producer, consumer;
    const int producerPort, consumerPort, sourceIndex, delay;
    const IntResultRole result;
    ResultPathRule(const ResultPathRuleParams &p);
    bool matchesProducer(IntExecutionFamily family, unsigned port,
                         IntResultRole role) const;
    bool matchesConsumer(IntExecutionFamily family, unsigned port,
                         RegIndex source) const;
};

class ExecutionPort : public SimObject
{
    Tick acceptedAt;
    struct Stats : statistics::Group
    {
        statistics::Scalar accepted;
        Stats(statistics::Group *parent);
    } stats;

  public:
    const unsigned number;
    ExecutionPort(const ExecutionPortParams &p);
    bool available(Tick now) const { return acceptedAt != now; }
    void accept(Tick now);
};

class ExecutionPorts : public SimObject
{
    std::array<ExecutionPort *, 12> ports{};
    std::array<unsigned, 12> pending{};
    std::array<unsigned, 12> opening{};
    Tick assignedAt = MaxTick;
    unsigned assignmentStart = 0;
    std::unordered_map<unsigned, unsigned> cursors;
    struct Stats : statistics::Group
    {
        statistics::Vector accepted;
        statistics::Vector2d acceptedByFamily;
        Stats(statistics::Group *parent);
    } stats;

  public:
    PARAMS(ExecutionPorts);
    ExecutionPorts(const ExecutionPortsParams &p);
    const bool balancePending;
    uint16_t assign(uint16_t candidates);
    void release(uint16_t assigned);
    bool hasPending() const;
    unsigned rotationStart(IntExecutionFamily family, uint16_t candidates) const;
    // First eligible port at or after start, wrapping once. Only commit()
    // advances the cursor, so a rejected attempt never changes priority.
    static unsigned
    firstPort(uint16_t eligible, unsigned start)
    {
        assert(eligible && start < 12);
        const unsigned tail = eligible & (~0u << start);
        return findLsbSet(tail ? tail : eligible);
    }
    unsigned choose(IntExecutionFamily family, uint16_t candidates,
                    uint16_t eligible) const;
    void commit(IntExecutionFamily family, uint16_t candidates,
                unsigned port, Tick now);
    ExecutionPort *get(unsigned number) const { return ports.at(number); }
};

class ResultForwarding : public SimObject
{
  public:
    enum class VectorDomain { None, Simd01, Fma, Mul, FastAdder,
                              Simd5, Shuffle, V2I, I2V };
    // A consumer keeps the original choice even after PRF writeback.
    // TimedRegister reads the PRF but still observes a bypass constraint.
    enum class Binding : uint8_t { Register, Bypass, TimedRegister };

    struct Read
    {
        unsigned port;
        RegIndex predicted = std::numeric_limits<RegIndex>::max();
        uint64_t inputs = UINT64_MAX;
        const BoundInstructionAction::Computation *computation = nullptr;
    };

  private:
    // Physical register reclamation follows the last older consumer.
    // Keep a result here until the physical slot is assigned again.
    struct IntegerResult
    {
        DynInstPtr producer;
        Tick nominal = 0;
        RegVal value = 0;
        RegIndex destination = 0;
        IntExecutionFamily family = IntExecutionFamily::None;
        IntResultRole role = IntResultRole::Other;
        uint8_t port = 12;
        bool hasValue = false;
    };
    struct VectorResult
    {
        Tick readyAt = MaxTick;
        Tick nominalAt = 0;
        VectorDomain domain = VectorDomain::None;
    };
    struct Reference
    {
        InstSeqNum version = 0;
        std::variant<std::monostate, IntegerResult, VectorResult> result;
    };

    const Reference &boundResult(PhysRegIdPtr reg, InstSeqNum consumer) const;
    Tick vectorReadyAt(const DynInstPtr &inst, const Read &read,
                       const VectorResult &result) const;
    Tick integerReadyAt(const DynInstPtr &inst, const Read &read,
                        RegIndex source, const IntegerResult &result) const;
    std::vector<Reference> producers;
    const std::vector<ResultPathRule *> paths;
    CPU *cpu = nullptr;
    bool collectLateSources = true;
    struct Stats : statistics::Group
    {
        statistics::Scalar deferred, wakeups, cancelled, unissuedCancelled;
        statistics::Vector lateSources;
        Stats(statistics::Group *parent);
    };
    mutable Stats stats;
    void checkDrain();

  public:
    ResultForwarding(const ResultForwardingParams &p);
    void bindCPU(CPU *owner, unsigned num_registers);
    void setCollectLateSources(bool enabled) { collectLateSources = enabled; }
    void track(const DynInstPtr &inst, bool managed);
    void forgetMaterialized(PhysRegIdPtr reg);
    void dispatched(const DynInstPtr &inst, unsigned port, Cycles latency);
    void publishVectorResult(const DynInstPtr &inst, RegIndex destination);
    Binding bind(PhysRegIdPtr reg) const;
    RegVal readValue(PhysRegIdPtr reg, InstSeqNum consumer) const;
    Tick availableAt(const DynInstPtr &inst, const Read &read,
                     bool *port_independent = nullptr) const;
    int earliestAdjustment(const DynInstPtr &inst, unsigned producer_port) const;
    // The IQ owns the deferred consumer and the wakeup event.
    void recordDeferred() { ++stats.deferred; }
    void recordWakeup() { ++stats.wakeups; }
    void release(const DynInstPtr &inst);
    void cancel(const DynInstPtr &inst);
    void reset();
    bool empty() const;
    DrainState drain() override;
};

class IntExecutionResource : public SimObject
{
    friend struct IntegerEndpoint;
    friend class InstructionQueue;
    const IntExecutionFamily family;
    const Cycles issueInterval;
    const Cycles completionDelay;
    const Cycles prfDelay;
    std::array<Tick, 12> nextAcceptance{};
    unsigned inFlight = 0;
    struct Stats : statistics::Group
    {
        statistics::Scalar admitted, values, completed, written;
        Stats(statistics::Group *parent);
    } stats;
    void finishOperation();
    void startExecution(CPU *cpu, ResultForwarding *forwarding,
                        const DynInstPtr &inst, unsigned port,
                        InstructionQueue *queue, Tick launch, Cycles latency);

  public:
    IntExecutionResource(const IntExecutionResourceParams &p);
    virtual bool accepts(IntExecutionFamily requested, unsigned port, Tick now) const;
    // Internal ALU work consumes the same interval without producing a value.
    void reserveLane(CPU *cpu, IntExecutionFamily requested, unsigned port);
    void admit(CPU *cpu, ResultForwarding *forwarding, const DynInstPtr &inst,
               unsigned port, InstructionQueue *queue, Cycles latency);
    bool empty() const { return inFlight == 0; }
    DrainState drain() override;
};

class IntegerALU : public IntExecutionResource
{
    ExecutionPort *const port;

  public:
    IntegerALU(const IntegerALUParams &p);
    ExecutionPort *connection() const { return port; }
    bool accepts(IntExecutionFamily requested, unsigned number, Tick now) const override;
};

class IntegerDivider : public SimObject
{
    struct Operation
    {
        DynInstPtr inst;
        FUPool *pool;
        ResultForwarding *forwarding;
        InstructionQueue *queue;
        unsigned iqIndex;
        Tick admitted;
        std::array<Tick, 3> inputs;
        std::array<Tick, 2> outputs{};
        Tick arithmeticEnd = 0;
        bool arithmeticActive = false;
        unsigned internalStages = 0, transferred = 0;
    };
    CPU *cpu = nullptr;
    Tick nextLaunch = 0;
    std::array<std::array<unsigned, 3>, 2> latency32, latency64;
    std::list<Operation> operations;
    // Launch order can differ from age order when an operand is late.
    unsigned launched = 0;
    bool inspectWaiters = false;
    Tick deadline = MaxTick;
    struct Stats : statistics::Group
    {
        statistics::Scalar admitted, evaluated, cancelled, dividerServices;
        statistics::Vector actions;
        Stats(statistics::Group *parent);
    } stats;
    void service();
    void arm(Tick due);
    void launch(Operation &op, unsigned port, Tick now, Tick period);
    Tick transfer(Operation &op, Tick now);
    void finish(std::list<Operation>::iterator current);
    void releaseAction(const DynInstPtr &inst);

  public:
    IntegerDivider(const IntegerDividerParams &p);
    void noticeSquash();
    Tick nextDeadline() const { return deadline; }
    void deliver(Tick now)
    {
        if (deadline <= now) {
            deadline = MaxTick;
            service();
        }
    }
    void issue(CPU *owner, ResultForwarding *forwarding, FUPool *pool,
        const DynInstPtr &inst, InstructionQueue *queue, unsigned iq_index);
    DrainState drain() override;
};

} // namespace gem5::o3
#endif
