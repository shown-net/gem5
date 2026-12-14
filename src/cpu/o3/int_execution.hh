// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_INT_EXECUTION_HH__
#define __CPU_O3_INT_EXECUTION_HH__

#include <array>
#include <limits>
#include <functional>
#include <list>
#include <memory>
#include <unordered_map>
#include <variant>
#include <vector>

#include "base/sml/service_wait.hh"
#include "base/statistics.hh"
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

enum class OperandRead { Ready, Fixed, PredictedLoad };

class CPU;
class FUPool;
class InstructionQueue;
class IntExecutionResource;
class ResultForwarding;

struct OperandReadEndpoint
{
    DynInstPtr inst;
    IntExecutionResource *resource;
    CPU *cpu;
    ResultForwarding *forwarding;
    InstructionQueue *queue;
    unsigned port;
    Tick start;
    Cycles latency;
    OperandRead read;
    void process();
};

// The three endpoints have distinct EventQueue priorities. Adjacent
// entries may share a callback, never a value or completion credit.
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
    std::unordered_map<unsigned, unsigned> cursors;
    struct Stats : statistics::Group
    {
        statistics::Vector accepted;
        statistics::Vector2d acceptedByFamily;
        Stats(statistics::Group *parent);
    } stats;

  public:
    ExecutionPorts(const ExecutionPortsParams &p);
    unsigned rotationStart(IntExecutionFamily family, uint16_t candidates) const;
    int probe(IntExecutionFamily family, uint16_t candidates, Tick now,
              uint16_t eligible = 0xfff) const;
    void commit(IntExecutionFamily family, uint16_t candidates,
                unsigned port, Tick now);
    ExecutionPort *get(unsigned number) const { return ports.at(number); }
};

class ResultForwarding : public SimObject
{
  public:
    enum class VectorDomain { None, Simd01, Fma, Mul, FastAdder,
                              Simd5, Shuffle, V2I, I2V };
    struct VectorResultState
    {
        bool ready = false;
        bool cancelled = false;
        Tick readyAt = 0;
        Tick nominalAt = 0;
        VectorDomain domain = VectorDomain::None;
    };

    struct Reference
    {
        DynInstPtr producer;
        std::shared_ptr<VectorResultState> vectorResult;
        RegIndex destination = 0;
        IntExecutionFamily family = IntExecutionFamily::None;
        unsigned port = 12;
        IntResultRole role = IntResultRole::Other;
        Tick nominal = 0;
        uint64_t version = 0;
        bool tracked = false;
    };

    struct LiveIntegerSource
    {
        DynInstPtr producer;
        RegIndex destination;
    };

    struct WrittenIntegerSource
    {
        Tick nominal;
        uint8_t port;
        IntExecutionFamily family;
        IntResultRole role;
    };

    using Source = std::variant<std::monostate, LiveIntegerSource,
                                std::shared_ptr<VectorResultState>,
                                WrittenIntegerSource>;

  private:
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
    Source source(PhysRegIdPtr reg) const;
    bool qualifies(const DynInstPtr &inst, unsigned consumer_port, Tick now) const;
    Tick availableAt(const DynInstPtr &inst, unsigned consumer_port,
                     bool *port_independent = nullptr,
                     RegIndex pending_source = std::numeric_limits<RegIndex>::max(),
                     uint64_t sources_to_read = UINT64_MAX,
                     bool include_scheduled = false,
                     const BoundInstructionAction::Computation *computation = nullptr) const;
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
    friend struct OperandReadEndpoint;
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
                        InstructionQueue *queue, Tick launch, Cycles latency,
                        OperandRead read = OperandRead::Ready);

  public:
    IntExecutionResource(const IntExecutionResourceParams &p);
    virtual bool accepts(IntExecutionFamily requested, unsigned port, Tick now) const;
    void admit(CPU *cpu, ResultForwarding *forwarding, const DynInstPtr &inst,
               unsigned port, InstructionQueue *queue, Cycles latency,
               OperandRead read = OperandRead::Ready);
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
        sml::ServiceWait launch;
        Tick arithmeticEnd = 0;
        bool arithmeticActive = false;
        unsigned internalStages = 0, transferred = 0;
    };
    CPU *cpu = nullptr;
    Tick nextLaunch = 0;
    std::array<std::array<unsigned, 3>, 2> latency32, latency64;
    std::list<std::shared_ptr<Operation>> operations;
    Tick deadline = MaxTick;
    struct Stats : statistics::Group
    {
        statistics::Scalar admitted, evaluated, cancelled, dividerServices;
        statistics::Vector actions;
        Stats(statistics::Group *parent);
    } stats;
    void service();
    void arm(Tick due);
    void finish(const std::shared_ptr<Operation> &operation);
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
    bool issue(CPU *owner, ResultForwarding *forwarding, FUPool *pool,
        const DynInstPtr &inst, InstructionQueue *queue, unsigned iq_index);
    DrainState drain() override;
};

} // namespace gem5::o3
#endif
