/*
 * Copyright (c) 2017, 2020, 2023 Arm Limited
 * Copyright (c) 2022-2023 The University of Edinburgh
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
 * Copyright (c) 2003-2005 The Regents of The University of Michigan
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#ifndef __CPU_STATIC_INST_HH__
#define __CPU_STATIC_INST_HH__

#include <array>
#include <bitset>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "arch/generic/pcstate.hh"
#include "base/logging.hh"
#include "base/refcnt.hh"
#include "cpu/instruction_action.hh"
#include "cpu/op_class.hh"
#include "cpu/ordering.hh"
#include "cpu/int_execution_info.hh"
#include "cpu/zero_idiom_info.hh"
#include "cpu/reg_class.hh"
#include "cpu/static_inst_fwd.hh"
#include "enums/StaticInstFlags.hh"
#include "sim/byteswap.hh"

namespace gem5
{

enum class MacroopKind : uint8_t {
    None, RepCopy, RepStore, CallImmediate, CallRegister, CallMemory,
    CallPcRelative, Return, ReturnImmediate, PushRegister, PushImmediate,
    PopRegister, AddImmediate, SubImmediate, Lea, RegisterMove, MemoryMove
};

enum class NearStackControl : uint8_t {
    None, DirectCall, RegisterCall, MemoryCall, Return, ReturnImmediate
};

enum class MicroopRole : uint8_t {
    None, Add, AddImmediate, SubImmediate, ReadIp, LoadImmediate, Lea,
    RepControl, RepProgress, RepProgressLine, RepProgressPiece
};

// Indices refer to the functional records of one decoded macro-instruction.
// Each range is contiguous in expansion order; records outside a range form
// independent items. Delivery and allocation ranges are independent.
struct StaticMemberGroup
{
    unsigned first;
    unsigned count;
    bool independentBackendEntries = false;
};

struct StaticInstructionGroups
{
    std::vector<StaticMemberGroup> delivery;
    std::vector<StaticMemberGroup> allocation;
};

// Boundary units for one functional member; no dynamic queue occupancy.
struct StaticMemberDemand
{
    // The sequencer and a cached sequence share one backend contract.
    OrderingWork ordered{};
    unsigned deliveryUnits = 1;
    unsigned allocationUnits = 1;
    unsigned robUnits = 1;
    unsigned schedulerUnits = 1;
    unsigned schedulerActions = 1;
    uint16_t servicePorts = 0; // Optional subset of the native service.
    int8_t targetPort = -1; // Joint grant for a folded control transfer.
    unsigned retirementUnits = 1;
    unsigned retirementUops = 1;
    unsigned encodedSlots = 1;
};

struct StaticInternalLoadValue
{
    RegId operand;
    unsigned destination;
};

struct StaticTemporaryDemand
{
    std::optional<unsigned> allocatedDestination;
    std::optional<RegId> lastUse;
};

// forward declarations
class Packet;

class ExecContext;
class ThreadContext;

namespace loader
{
class SymbolTable;
} // namespace loader

namespace trace
{
class InstRecord;
} // namespace trace

/**
 * Base, ISA-independent static instruction class.
 *
 * The main component of this class is the vector of flags and the
 * associated methods for reading them.  Any object that can rely
 * solely on these flags can process instructions without being
 * recompiled for multiple ISAs.
 */
class StaticInst : public RefCounted, public StaticInstFlags
{
  public:
    // Inputs requiring the full integer value at the consuming action.
    uint64_t fullValueInputs = 0;
    std::unique_ptr<const BoundInstructionAction> actionTiming;
    const InstructionActionTiming *nativeServiceTiming = nullptr;
    std::unique_ptr<const StaticInstructionGroups> instructionGroups;
    std::unique_ptr<const StaticMemberDemand> memberDemand;
    // Decode identity is stable. The supplying source still depends on
    // the DSB lookup, ordering service and the current member.
    enum class Microcode : uint8_t { None, Declared, Inferred };
    struct DecodeCost {
        unsigned miteUnits = 1;
        unsigned dsbSlots = 1;
        bool firstDecoder = false;
        Microcode microcode = Microcode::None;
        uint8_t prefixOps = 0;
        uint8_t setupCycles = 0;
        uint8_t returnCycles = 0;
        bool waitForReturn = false;
        OrderingForm ordering = OrderingForm::None;
    } decodeCost;
    // Functional register use, unioned over the members of a macro.
    // The stack offset itself belongs to one execution at rename.
    struct StackOperands {
        bool reads = false;
        bool writes = false;
        bool any() const { return reads || writes; }
    } stackOperands;
    std::unique_ptr<const StaticInternalLoadValue> internalLoadValue;
    std::unique_ptr<const StaticTemporaryDemand> temporaryDemand;

    enum class TimingTrait : uint8_t {
        None, PartialVectorMerge, LegacyFpMultiply
    };
    TimingTrait timingTrait = TimingTrait::None;

  protected:
    ExecutionService executionServiceInfo = ExecutionService::Generic;
    IntExecutionFamily intExecutionFamilyInfo = IntExecutionFamily::None;
    ZeroIdiomKind zeroIdiomInfo = ZeroIdiomKind::None;
    MacroopKind macroopInfo = MacroopKind::None;
    NearStackControl nearStackInfo = NearStackControl::None;
    MicroopRole microopRoleInfo = MicroopRole::None;

  public:
    ExecutionService executionService() const { return executionServiceInfo; }
    uint16_t servicePortMask() const
    { return memberDemand ? memberDemand->servicePorts : 0; }
    int targetPort() const
    { return memberDemand ? memberDemand->targetPort : -1; }
    bool usesFpAddService() const
    {
        return executionServiceInfo == ExecutionService::FpAdd ||
            (executionServiceInfo == ExecutionService::Generic &&
             (opClass() == FloatAddOp || opClass() == SimdFloatAddOp));
    }
    MacroopKind macroopKind() const { return macroopInfo; }
    NearStackControl nearStackControl() const { return nearStackInfo; }
    MicroopRole microopRole() const { return microopRoleInfo; }
    IntExecutionFamily intExecutionFamily() const { return intExecutionFamilyInfo; }
    virtual IntDivideInfo intDivide() const { return {}; }
    bool usesMicrocodeService() const
    { return decodeCost.microcode != Microcode::None; }
    bool inMicrocodeBody(MicroPC upc) const
    { return usesMicrocodeService() && upc >= decodeCost.prefixOps; }
    virtual bool hasLengthChangingPrefix() const { return false; }
    // 0=none, 1=NTA, 2=T0, 3=T1/T2, 4=PREFETCHW.
    virtual unsigned softwarePrefetchKind() const { return 0; }
    // 0=none, 1=scalar double, 2=scalar single, 3=packed double,
    // 4=packed single. Only supported original SSE arithmetic qualifies.
    virtual unsigned sseArithmeticKind() const { return 0; }
    // Supported legacy SSE integer packed add/sub forms observed at retirement.
    virtual bool isSseIntegerAddSub128() const { return false; }
    // Timing-only query on ready functional operands; does not publish state.
    enum class DivideAssist : uint8_t { None, Denormal, Underflow };
    virtual DivideAssist maskedSSEDivideAssist64(ExecContext *) const
    { return DivideAssist::None; }
    // Eligibility to hold a producer precedes checking its actual follower.
    virtual bool canStartMacroFusion() const
    { return intExecutionFamily() == IntExecutionFamily::ALU; }
    virtual bool canMacroFuseWith(const StaticInst &next) const { return false; }
    // Observer-only decoded predicates. Native acceptance does not call these.
    virtual bool coreFusionFactsKnown() const { return false; }
    virtual unsigned coreFusionProducerFamily() const { return 0; }
    virtual unsigned coreFusionAllowedJccMask() const { return 0; }
    virtual unsigned coreFusionJccCondition() const { return 255; }
    ZeroIdiomKind zeroIdiom() const { return zeroIdiomInfo; }
    bool isZeroIdiom() const { return zeroIdiomInfo != ZeroIdiomKind::None; }
    virtual RegVal zeroIdiomResult(RegIndex destination) const { return 0; }
    // ISA-owned computations can be grouped and timed by a CPU model.
    // Ordinary instructions continue to use execute().
    virtual std::vector<FunctionalComputation> functionalComputations() const
    { return {}; }
    virtual std::vector<FunctionalOperandRole> functionalOperandRoles() const
    { return {}; }
    // Edge-timed operations must be safe to evaluate before publication.
    virtual bool edgeActionIsPure() const { return false; }
    // Effects and faults are evaluated only at the common output deadline.
    virtual bool edgeActionDeferred() const { return false; }
    virtual std::string_view executionActionRole() const { return {}; }
    virtual Fault executeComputation(unsigned, ExecContext *,
                                     trace::InstRecord *) const
    { panic("Instruction %s has no such functional computation", getName()); }
    // Bit ranges needed for the defined portion of an integer result. A
    // CPU that does not implement segmented versions continues to use the
    // ordinary operands and execute() path. A zero input mask is valid only
    // when that CPU can preserve untouched destination bits separately.
    virtual uint64_t sourceBitMask(unsigned) const { return ~uint64_t(0); }
    virtual uint64_t destBitMask(unsigned) const { return ~uint64_t(0); }
    // This source also supplies an old destination value. If Rename cannot
    // retain untouched bits separately, a full-width write needs the full
    // source rather than only its normal computation mask.
    virtual bool sourcePreservesDestination(unsigned) const { return false; }
    virtual IntResultRole intResultRole(RegIndex destination) const
    { return IntResultRole::Other; }
    using RegIdArrayPtr = RegId (StaticInst:: *)[];

  private:
    /// See srcRegIdx().
    RegIdArrayPtr _srcRegIdxPtr = nullptr;

    /// See destRegIdx().
    RegIdArrayPtr _destRegIdxPtr = nullptr;

  protected:

    /// Flag values for this instruction.
    std::bitset<Num_Flags> flags;

    /// See opClass().
    OpClass _opClass;

    /// See numSrcRegs().
    uint8_t _numSrcRegs = 0;

    /// See numDestRegs().
    uint8_t _numDestRegs = 0;

    std::array<uint8_t, MiscRegClass + 1> _numTypedDestRegs = {};

  public:

    /// @name Register information.
    /// The sum of the different numDestRegs([type])-s equals numDestRegs().
    /// The per-type function is used to track physical register usage.
    //@{
    /// Number of source registers.
    uint8_t numSrcRegs()  const { return _numSrcRegs; }
    /// Number of destination registers.
    uint8_t numDestRegs() const { return _numDestRegs; }
    /// Number of destination registers of a particular type.
    uint8_t
    numDestRegs(RegClassType type) const
    {
        return _numTypedDestRegs[type];
    }
    //@}

    /// @name Flag accessors.
    /// These functions are used to access the values of the various
    /// instruction property flags.  See StaticInst::Flags for descriptions
    /// of the individual flags.
    //@{

    bool isNop()          const { return flags[IsNop]; }

    bool
    isMemRef() const
    {
        return flags[IsLoad] || flags[IsStore] || flags[IsAtomic];
    }
    bool isLoad()         const { return flags[IsLoad]; }
    bool isStore()        const { return flags[IsStore]; }
    bool isStoreAddress() const { return flags[IsStoreAddress]; }
    bool isStoreData()    const { return flags[IsStoreData]; }
    bool isAtomic()       const { return flags[IsAtomic]; }
    bool isStoreConditional()     const { return flags[IsStoreConditional]; }
    bool isInstPrefetch() const { return flags[IsInstPrefetch]; }
    bool isDataPrefetch() const { return flags[IsDataPrefetch]; }
    bool isPrefetch()     const { return isInstPrefetch() ||
                                         isDataPrefetch(); }

    bool isInteger()      const { return flags[IsInteger]; }
    bool isFloating()     const { return flags[IsFloating]; }
    bool isVector()       const { return flags[IsVector]; }
    bool isMatrix()       const { return flags[IsMatrix]; }

    bool isControl()      const { return flags[IsControl]; }
    bool isCall()         const { return flags[IsCall]; }
    bool isReturn()       const { return flags[IsReturn]; }
    bool isDirectCtrl()   const { return flags[IsDirectControl]; }
    bool isIndirectCtrl() const { return flags[IsIndirectControl]; }
    bool isCondCtrl()     const { return flags[IsCondControl]; }
    bool isUncondCtrl()   const { return flags[IsUncondControl]; }

    virtual bool isRasCall() const { return isCall(); }
    virtual bool isRasReturn() const { return isReturn(); }
    virtual bool isArchitecturalBranch() const { return isControl(); }
    virtual bool isArchitecturalConditionalBranch() const { return isCondCtrl(); }
    virtual bool isArchitecturalNearCall() const { return isCall(); }
    virtual bool isDirectCallToNextInstruction() const { return false; }
    virtual bool isArchitecturalNearReturn() const { return isReturn(); }
    virtual bool isArchitecturalNearIndirectBranch() const
    { return isIndirectCtrl() && !isReturn(); }
    virtual bool isArchitecturalFarBranch() const { return false; }
    virtual bool isArchitecturalNop() const { return isNop(); }
    virtual bool isArchitecturalLfence() const { return false; }
    virtual bool isArchitecturalPause() const { return false; }
    /** Consulted at retirement before publishing the new flags. */
    virtual bool opensInterruptShadow(ThreadContext *) const { return false; }
    virtual bool isArchitecturalX87() const { return false; }
    virtual bool isNearIndirectBranch() const
    { return isIndirectCtrl() && !isReturn(); }

    bool isSerializing()  const { return flags[IsSerializing] ||
                                      flags[IsSerializeBefore] ||
                                      flags[IsSerializeAfter]; }
    bool isSerializeBefore() const { return flags[IsSerializeBefore]; }
    bool isSerializeAfter() const { return flags[IsSerializeAfter]; }
    bool isSquashAfter() const { return flags[IsSquashAfter]; }
    bool
    isFullMemBarrier() const
    {
        return flags[IsReadBarrier] && flags[IsWriteBarrier];
    }
    bool isReadBarrier() const { return flags[IsReadBarrier]; }
    bool isWriteBarrier() const { return flags[IsWriteBarrier]; }
    bool isNonSpeculative() const { return flags[IsNonSpeculative]; }
    bool isQuiesce() const { return flags[IsQuiesce]; }
    bool isUnverifiable() const { return flags[IsUnverifiable]; }
    bool isPseudo() const { return flags[IsPseudo]; }
    bool isSyscall() const { return flags[IsSyscall]; }
    bool isMacroop() const { return flags[IsMacroop]; }
    bool isMicroop() const { return flags[IsMicroop]; }
    bool isMicrocodeControl() const { return flags[IsMicrocodeControl]; }
    bool isMicroFusedMemory() const { return flags[IsMicroFusedMemory]; }
    bool isStackRegAllocation() const { return flags[IsStackRegAllocation]; }
    virtual unsigned functionalMicroops() const { return 1; }
    virtual bool nonTemporalStore() const { return false; }
    virtual bool isArchitecturalPortIO() const { return false; }
    virtual bool isArchitecturalLockedMemory() const { return isAtomic(); }
    virtual bool isFullGprMove() const { return false; }
    virtual bool isZeroExtendingGprMove() const { return false; }
    virtual bool isFullXmmMove() const { return false; }
    /// Two FP data fragments produced as one XMM value, including temporaries.
    virtual bool isFullXmmWrite() const { return false; }
    /// Instruction-specific costs in the shared SPR execution-port pool.
    /// Zero keeps the configured OpClass ports or latency.
    unsigned
    numFloatDestEntries() const
    {
        return isFullXmmWrite() ? 1 : numDestRegs(FloatRegClass);
    }
    bool isDelayedCommit() const { return flags[IsDelayedCommit]; }
    bool isLastMicroop() const { return flags[IsLastMicroop]; }
    bool isFirstMicroop() const { return flags[IsFirstMicroop]; }
    // hardware transactional memory
    // HtmCmds must be identified as such in order
    // to provide them with necessary memory ordering semantics.
    bool isHtmStart() const { return flags[IsHtmStart]; }
    bool isHtmStop() const { return flags[IsHtmStop]; }
    bool isHtmCancel() const { return flags[IsHtmCancel]; }

    bool isInvalid() const { return flags[IsInvalid]; }

    bool
    isHtmCmd() const
    {
        return isHtmStart() || isHtmStop() || isHtmCancel();
    }
    //@}

    void setFirstMicroop() { flags[IsFirstMicroop] = true; }
    void setLastMicroop() { flags[IsLastMicroop] = true; }
    void setDelayedCommit() { flags[IsDelayedCommit] = true; }
    void setFlag(Flags f) { flags[f] = true; }

    /// Operation class.  Used to select appropriate function unit in issue.
    OpClass opClass() const { return _opClass; }


    /// Return logical index (architectural reg num) of i'th destination reg.
    /// Only the entries from 0 through numDestRegs()-1 are valid.
    const RegId &destRegIdx(int i) const { return (this->*_destRegIdxPtr)[i]; }

    void
    setDestRegIdx(int i, const RegId &val)
    {
        (this->*_destRegIdxPtr)[i] = val;
    }

    /// Return logical index (architectural reg num) of i'th source reg.
    /// Only the entries from 0 through numSrcRegs()-1 are valid.
    const RegId &srcRegIdx(int i) const { return (this->*_srcRegIdxPtr)[i]; }

    void
    setSrcRegIdx(int i, const RegId &val)
    {
        (this->*_srcRegIdxPtr)[i] = val;
    }

    /// Pointer to a statically allocated "null" instruction object.
    static StaticInstPtr nullStaticInstPtr;

    virtual uint64_t getEMI() const { return 0; }

  protected:

    /**
     * Set the pointers which point to the arrays of source and destination
     * register indices. These will be defined in derived classes which know
     * what size they need to be, and installed here so they can be accessed
     * with the base class accessors.
     */
    void
    setRegIdxArrays(RegIdArrayPtr src, RegIdArrayPtr dest)
    {
        _srcRegIdxPtr = src;
        _destRegIdxPtr = dest;
    }

    /**
     * Instruction size in bytes. Necessary for dynamic instruction sizes
     */
    size_t _size = 0;

    /**
     * Base mnemonic (e.g., "add").  Used by generateDisassembly()
     * methods.  Also useful to readily identify instructions from
     * within the debugger when #cachedDisassembly has not been
     * initialized.
     */
    const char *mnemonic;

    /**
     * String representation of disassembly (lazily evaluated via
     * disassemble()).
     */
    mutable std::unique_ptr<std::string> cachedDisassembly;

    /**
     * Internal function to generate disassembly string.
     */
    virtual std::string generateDisassembly(
            Addr pc, const loader::SymbolTable *symtab) const = 0;

    /// Constructor.
    /// It's important to initialize everything here to a sane
    /// default, since the decoder generally only overrides
    /// the fields that are meaningful for the particular
    /// instruction.
    StaticInst(const char *_mnemonic, OpClass op_class)
        : _opClass(op_class), mnemonic(_mnemonic)
    {}

  public:
    virtual uint8_t functionalRomKind() const { return 0; }

    virtual ~StaticInst() {};

    virtual Fault execute(ExecContext *xc,
            trace::InstRecord *traceData) const = 0;

    virtual Fault
    initiateAcc(ExecContext *xc, trace::InstRecord *traceData) const
    {
        panic("initiateAcc not defined!");
    }

    virtual Fault
    completeAcc(Packet *pkt, ExecContext *xc,
            trace::InstRecord *trace_data) const
    {
        panic("completeAcc not defined!");
    }

    virtual void advancePC(PCStateBase &pc_state) const = 0;
    virtual void advancePC(ThreadContext *tc) const;

    virtual std::unique_ptr<PCStateBase>
    buildRetPC(const PCStateBase &cur_pc, const PCStateBase &call_pc) const
    {
        panic("buildRetPC not defined!");
    }

    size_t size() const
    {
        if (_size == 0) fatal(
            "Instruction size for this instruction not set! It's size is "
            "required for the decoupled front-end. Either use the standard "
            "front-end or this ISA needs to be extended with the instruction "
            "size. Refer to the X86, Arm or RiscV decoders for an example.");
        return _size;
    }
    virtual void size(size_t newSize) { _size = newSize; }

    /**
     * Return the microop that goes with a particular micropc. This should
     * only be defined/used in macroops which will contain microops
     */
    virtual StaticInstPtr fetchMicroop(MicroPC upc) const;

    /**
     * Return the target address for a PC-relative branch.
     * Invalid if not a PC-relative branch (i.e. isDirectCtrl()
     * should be true).
     */
    virtual std::unique_ptr<PCStateBase> branchTarget(
            const PCStateBase &pc) const;

    /**
     * Return the target address for an indirect branch (jump).  The
     * register value is read from the supplied thread context, so
     * the result is valid only if the thread context is about to
     * execute the branch in question.  Invalid if not an indirect
     * branch (i.e. isIndirectCtrl() should be true).
     */
    virtual std::unique_ptr<PCStateBase> branchTarget(
            ThreadContext *tc) const;

    /**
     * Return string representation of disassembled instruction.
     * The default version of this function will call the internal
     * virtual generateDisassembly() function to get the string,
     * then cache it in #cachedDisassembly.  If the disassembly
     * should not be cached, this function should be overridden directly.
     */
    virtual const std::string &disassemble(Addr pc,
        const loader::SymbolTable *symtab=nullptr) const;

    /**
     * Print a separator separated list of this instruction's set flag
     * names on the given stream.
     */
    void printFlags(std::ostream &outs, const std::string &separator) const;

    /// Return name of machine instruction
    std::string getName() const { return mnemonic; }

  protected:
    template<typename T>
    size_t
    simpleAsBytes(void *buf, size_t max_size, const T &t)
    {
        size_t size = sizeof(T);
        if (size <= max_size)
            *reinterpret_cast<T *>(buf) = htole<T>(t);
        return size;
    }

  public:
    /**
     * Instruction classes can override this function to return a
     * a representation of themselves as a blob of bytes, generally assumed to
     * be that instructions ExtMachInst.
     *
     * buf is a buffer to hold the bytes.
     * max_size is the size allocated for that buffer by the caller.
     * The return value is how much data was actually put into the buffer,
     * zero if no data was put in the buffer, or the necessary size of the
     * buffer if there wasn't enough space.
     */
    virtual size_t asBytes(void *buf, size_t max_size) { return 0; }
};

} // namespace gem5

#endif // __CPU_STATIC_INST_HH__
