// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_EXECUTION_CONTEXT_HH__
#define __CPU_O3_EXECUTION_CONTEXT_HH__

#include "cpu/exec_context.hh"
#include "cpu/o3/dyn_inst.hh"

namespace gem5::o3
{

// A single ISA invocation. An action may sample a subset of operands and
// own a subset of results. None of these bindings survive the invocation.
class ExecutionContext final : public ExecContext
{
    DynInst &progress;
    const std::vector<RegVal> *const inputs;
    const uint64_t outputs;
    const bool capture;

  public:
    explicit ExecutionContext(DynInst &member, bool stage = false,
            const std::vector<RegVal> *sampled = nullptr,
            uint64_t mask = UINT64_MAX)
        : progress(member), inputs(sampled), outputs(mask), capture(stage)
    {}

    RegVal getRegOperand(const StaticInst *op, int index) override
    {
        return inputs ? inputs->at(index) : progress.getRegOperand(op, index);
    }
    void getRegOperand(const StaticInst *op, int i, void *data) override
    { progress.getRegOperand(op, i, data); }
    void *getWritableRegOperand(const StaticInst *op, int i) override
    { return progress.getWritableRegOperand(op, i); }
    void setRegOperand(const StaticInst *op, int i, RegVal value) override
    {
        if (i >= 64 || (outputs & (uint64_t(1) << i)))
            progress.setRegOperand(op, i, value, capture);
    }
    void setRegOperand(const StaticInst *op, int i, const void *v) override
    { progress.setRegOperand(op, i, v); }
    RegVal readMiscRegOperand(const StaticInst *op, int i) override
    { return progress.readMiscRegOperand(op, i); }
    void setMiscRegOperand(const StaticInst *op, int i, RegVal v) override
    { progress.setMiscRegOperand(op, i, v); }
    RegVal readMiscReg(int reg) override { return progress.readMiscReg(reg); }
    void setMiscReg(int reg, RegVal v) override { progress.setMiscReg(reg, v); }
    void orMiscReg(int reg, RegVal v) override { progress.orMiscReg(reg, v); }
    bool readX86FixedCounter(unsigned index, RegVal &v) override
    { return progress.readX86FixedCounter(index, v); }
    const PCStateBase &pcState() const override { return progress.pcState(); }
    void pcState(const PCStateBase &pc) override { progress.pcState(pc); }
    gem5::ThreadContext *tcBase() const override { return progress.tcBase(); }
    bool readPredicate() const override { return progress.readPredicate(); }
    void setPredicate(bool v) override { progress.setPredicate(v); }
    bool readMemAccPredicate() const override
    { return progress.readMemAccPredicate(); }
    void setMemAccPredicate(bool v) override { progress.setMemAccPredicate(v); }

    Fault initiateMemRead(Addr a, unsigned n, Request::Flags f,
            const std::vector<bool> &enabled) override
    { return progress.initiateMemRead(a, n, f, enabled); }
    Fault writeMem(uint8_t *data, unsigned n, Addr a, Request::Flags f,
            uint64_t *result, const std::vector<bool> &enabled) override
    { return progress.writeMem(data, n, a, f, result, enabled); }
    Fault initiateStoreAddress(Addr a, unsigned n, Request::Flags f) override
    { return progress.initiateStoreAddress(a, n, f); }
    Fault writeStoreData(uint8_t *data, unsigned n) override
    { return progress.writeStoreData(data, n); }
    Fault initiateMemAMO(Addr a, unsigned n, Request::Flags f,
                         AtomicOpFunctorPtr op) override
    { return progress.initiateMemAMO(a, n, f, std::move(op)); }
    Fault initiateMemMgmtCmd(Request::Flags f) override
    { return progress.initiateMemMgmtCmd(f); }
    bool canBatchRepCopy(Addr a, unsigned n) const override
    { return progress.canBatchRepCopy(a, n); }
    unsigned readStCondFailures() const override
    { return progress.readStCondFailures(); }
    void setStCondFailures(unsigned n) override { progress.setStCondFailures(n); }
    void demapPage(Addr a, uint64_t asn) override { progress.demapPage(a, asn); }
    void armMonitor(Addr va, Addr pa) override { progress.armMonitor(va, pa); }
    bool mwait(bool interrupt) override { return progress.mwait(interrupt); }
    AddressMonitor *getAddrMonitor() override { return progress.getAddrMonitor(); }
    uint64_t getHtmTransactionUid() const override
    { return progress.getHtmTransactionUid(); }
    uint64_t newHtmTransactionUid() const override
    { return progress.newHtmTransactionUid(); }
    bool inHtmTransactionalState() const override
    { return progress.inHtmTransactionalState(); }
    uint64_t getHtmTransactionalDepth() const override
    { return progress.getHtmTransactionalDepth(); }
};

} // namespace gem5::o3

#endif // __CPU_O3_EXECUTION_CONTEXT_HH__
