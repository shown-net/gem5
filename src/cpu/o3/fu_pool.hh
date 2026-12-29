/*
 * Copyright (c) 2012-2013, 2025 Arm Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2006 The Regents of The University of Michigan
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef __CPU_O3_FU_POOL_HH__
#define __CPU_O3_FU_POOL_HH__

#include <array>
#include <bitset>
#include <list>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "base/statistics.hh"
#include "cpu/instruction_action.hh"
#include "cpu/op_class.hh"
#include "cpu/o3/int_execution.hh"
#include "params/FUPool.hh"
#include "sim/sim_object.hh"

namespace gem5
{

class FUDesc;
class FuncUnit;
struct InstructionServiceParams;

namespace o3
{
class InstructionQueue;

class InstructionService : public SimObject
{
  public:
    explicit InstructionService(const InstructionServiceParams &p);
    const ExecutionService service;
    uint16_t ports = 0;
    const Cycles latency;
    const Cycles interval;
    const bool pipelined;
};

/**
 * Pool of FU's, specific to the new CPU model. The old FU pool had lists of
 * free units and busy units, and whenever a FU was needed it would iterate
 * through the free units to find a FU that provided the capability. This pool
 * has lists of units specific to each of the capabilities, and whenever a FU
 * is needed, it iterates through that list to find a free unit. The previous
 * FU pool would have to be ticked each cycle to update which units became
 * free. This FU pool lets the IEW stage handle freeing units, which frees
 * them as their scheduled execution events complete. This limits units in this
 * model to retain a non-pipelined unit until completion. Pipelined operations
 * can additionally constrain their initiation interval independently.
 */
class FUPool : public SimObject
{
  private:
    ExecutionPorts *executionPorts = nullptr;
    ResultForwarding *forwarding = nullptr;
    std::array<IntExecutionResource *, 6> integerResources{};
    std::array<IntegerALU *, 12> integerALUs{};
    IntegerDivider *integerDivider = nullptr;
    /** Maximum op execution latencies, per op class. */
    std::array<Cycles, Num_OpClasses> maxOpLatencies;
    /** Whether op is pipelined or not. */
    std::array<bool, Num_OpClasses> pipelined;

    /** Bitvector listing capabilities of this FU pool. */
    std::bitset<Num_OpClasses> capabilityList;

    /** Bitvector listing which FUs are busy. */
    std::vector<bool> unitBusy;
    std::vector<int> pairedUnit;
    std::vector<std::array<Cycles, Num_OpClasses>> issueIntervals;
    std::vector<std::array<Cycles, Num_OpClasses>> nextIssue;
    // Scalar/double and packed/single op classes reach the same FP divider
    // on a port. Their per-class intervals cannot create two dividers.
    std::vector<Cycles> fpDividerNextIssue;
    Cycles x87StoreNextIssue{0};
    const Cycles fpDiv64ActiveCycles;
    const Cycles fpDiv32ActiveCycles;
    const Cycles fpDiv64PowerOfTwoLatency;
    const Cycles fpDiv64PowerOfTwoActiveCycles;
    bool normalPowerOfTwoDivide64(const DynInstPtr &inst) const;
    const Cycles fpSqrt64ActiveCycles;
    const Cycles fpSqrt64ShortLatency;
    const Cycles fpSqrt64ShortActiveCycles;
    const unsigned fpSqrt64ShortPairInterval;
    std::vector<bool> sqrtSecondSlot;
    const Cycles fpDiv64AssistLatency;
    const Cycles fpDiv64AssistInterval;
    const Cycles fpDiv64AssistActiveCycles;
    std::array<uint16_t, Num_OpClasses> capablePorts{};
    std::vector<unsigned> storeDataPorts;
    const std::vector<unsigned> branchPorts;
    // Admission consumes an interval even when the operation is squashed.
    // XED actions and ISA operations sharing a service and port must
    // also share the next acceptable cycle.
    std::vector<std::array<Cycles, 12>> unitLanes;
    struct BoundService
    {
        const InstructionService *config = nullptr;
        unsigned unit = 0;
    };
    std::array<BoundService, unsigned(ExecutionService::Count)> services;
    const BoundService &serviceFor(const DynInstPtr &inst) const;
    void reserveService(const BoundService &service, unsigned port, Cycles cycle);
    Cycles storeDataOpening(unsigned port, Cycles cycle) const;
    void grantStoreData(CPU *cpu, const DynInstPtr &inst, unsigned address_port,
                        unsigned data_port, Cycles cycle);
    Tick actionReadyAt(const DynInstPtr &inst, unsigned port,
                       uint64_t captured) const;
    int grantService(CPU *cpu, const DynInstPtr &inst, Cycles cycle,
                     Cycles &latency, Tick &next_path, Cycles &retry);
    void startFpDivider(CPU *cpu, const DynInstPtr &inst, int port,
                        bool divide64, bool divide32,
                        Cycles &latency, Cycles &next);

    /** List of units to be freed at the end of this cycle. */
    std::vector<int> unitsToBeFreed;

    /**
     * Class that implements a circular queue to hold FU indices. The hope is
     * that FUs that have been just used will be moved to the end of the queue
     * by iterating through it, thus leaving free units at the head of the
     * queue.
     */
    class FUIdxQueue
    {
      public:
        /** Constructs a circular queue of FU indices. */
        FUIdxQueue()
            : idx(0), size(0)
        { }

        /** Adds a FU to the queue. */
        inline void addFU(int fu_idx);

        int count() const { return size; }
        int probe(int offset) const { return funcUnitsIdx[(idx + offset) % size]; }
        void commit(int offset) { idx = (idx + offset + 1) % size; }

      private:
        /** Circular queue index. */
        int idx;

        /** Size of the queue. */
        int size;

        /** Queue of FU indices. */
        std::vector<int> funcUnitsIdx;
    };

    /** Per op class queues of FUs that provide that capability. */
    FUIdxQueue fuPerCapList[Num_OpClasses];

    /** Number of FUs. */
    int numFU;

    /** Functional units. */
    std::vector<FuncUnit *> funcUnits;

    struct PoolStats : public statistics::Group
    {
        PoolStats(FUPool *pool, const std::vector<std::string> &instruction_units);
        statistics::Vector issuedByUnit;
        std::unique_ptr<statistics::Vector> instructionGrants;
        statistics::Scalar fpDiv64PowerOfTwoIssued;
        statistics::Scalar fpSqrt64ShortIssued;
        statistics::Scalar fpDiv64AssistIssued;
    } stats;

  public:
    typedef FUPoolParams Params;
    /** Constructs a FU pool. */
    FUPool(const Params &p);
    void bindIntegerResources(ExecutionPorts *ports, ResultForwarding *results);
    // Explicit operand timings take precedence except for fused pairs.
    // The divider owns all of its follow-on port actions.
    enum class Route { Explicit, Integer, Divide, Unit };
    static bool explicitAction(const DynInstPtr &inst);
    Route route(const DynInstPtr &inst) const;
    bool usesIntegerResources(const DynInstPtr &inst) const
    {
        const auto kind = route(inst);
        return kind == Route::Integer || kind == Route::Divide;
    }
    struct IntegerMatch
    {
        IntExecutionResource *resource = nullptr;
        unsigned port = 0;
        bool serviceBusy = false;
    };
    IntegerMatch matchInteger(CPU *cpu, const DynInstPtr &inst,
                              Tick &next_path, RegIndex predicted_source);
    void grantInteger(CPU *cpu, const DynInstPtr &inst, InstructionQueue *queue,
                      IntegerMatch match);
    int grantDivide(CPU *cpu, const DynInstPtr &inst, InstructionQueue *queue,
                    unsigned iq_index, Cycles &retry);
    int grantDividerPort(CPU *cpu, const DynInstPtr &inst,
                         ExecutionService kind, Cycles &retry);
    bool portAvailable(unsigned port, Tick now) const
    { return executionPorts && !unitBusy.at(port) && executionPorts->get(port)->available(now); }
    int grantInternalAlu(CPU *cpu, uint16_t allowed = 0);
    bool grantForwardRead(CPU *cpu, const DynInstPtr &inst);
    bool hasInternalAlu() const
    {
        return executionPorts && services[unsigned(
            ExecutionService::IntegerAlu)].config;
    }
    ExecutionPorts *sharedPorts() const { return executionPorts; }
    PortBinding reservePort(const DynInstPtr &inst);
    uint16_t portMask(const DynInstPtr &inst) const;
    static bool inputsReady(const DynInstPtr &inst, uint64_t mask);
    // Return any extra result delay for this grant, in core cycles.
    unsigned grantAction(CPU *cpu, const DynInstPtr &inst, unsigned port);
    int matchAction(CPU *cpu, const DynInstPtr &inst, uint64_t captured,
                    Tick &next);
    ~FUPool();

    /**
     * Named constants to differentiate cases where an
     * instruction asked the FUPool for a free FU
     * but did not get one
     */

    /**
     * Instruction asked for a FU but does not actually
     * need any (e.g., NOP)
     */
    static constexpr auto NoNeedFU = -3;

    /**
     * Instruction asked for a FU but this FUPool does
     * not have a FU for this instruction op type
     */
    static constexpr auto NoCapableFU = -2;

    /**
     * Instruction asked for a FU but all FU for
     * this op type have already been allocated to
     * other instructions this cycle
     */
    static constexpr auto NoFreeFU = -1;

    // No connected lane could admit this named service, independent
    // of operand availability. A ready queue may share this refusal
    // only if every entry uses the same service and candidate mask.
    static constexpr auto ServiceBusy = -4;

    /** Returns true if the FU has the required capability */
    bool isCapable(const DynInstPtr &inst) const;
    bool needsUnit(const DynInstPtr &inst) const;

    /**
     * Gets a FU providing the requested capability. Will mark the
     * unit as busy, but leaves the freeing of the unit up to the IEW
     * stage.
     *
     * @return Returns NoCapableFU if the FU pool does not have the
     * capability, ServiceBusy when all lanes of a named service are
     * busy, NoFreeFU on an individual refusal, and the FU's index on
     * success. On ServiceBusy, retry is a lower bound in core cycles.
     */
    int getUnit(CPU *cpu, const DynInstPtr &inst, Cycles cycle,
                Cycles &op_latency, Tick &next_path, Cycles &retry,
                bool store = false, bool branch = false);

    /** Frees a FU at the end of this cycle. */
    void freeUnitNextCycle(int fu_idx);

    /** Frees all FUs on the list. */
    void processFreeUnits();

    /** Returns the total number of FUs. */
    int size() { return numFU; }

    /** Debugging function used to dump FU information. */
    void dump();

    /** Returns the operation execution latency of the given capability. */
    Cycles getOpLatency(const DynInstPtr &inst) const;

    /** Returns the issue latency of the given capability. */
    bool isPipelined(const DynInstPtr &inst) const;

    /** Have all the FUs drained? */
    bool isDrained() const;

    /** Takes over from another CPU's thread. */
    void takeOverFrom();
};

} // namespace o3
} // namespace gem5

#endif // __CPU_O3_FU_POOL_HH__
