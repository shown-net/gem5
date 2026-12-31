// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_L1_DATA_ACCESS_HH__
#define __MEM_L1_DATA_ACCESS_HH__

#include <array>
#include <cassert>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

#include "base/extensible.hh"
#include "base/types.hh"

namespace gem5
{

class Request;

// The LSQ may request a line before a load is allowed to consume
// bytes. Only its detached packet carries this observation tag.
class DetachedLineRead : public Extension<Request, DetachedLineRead>
{
  public:
    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<DetachedLineRead>(*this);
    }
};

// All MOVS fragments share an instruction, including the scalar
// head and tail where REP_BULK would change the access and fault rules.
class RepCopyAccess : public Extension<Request, RepCopyAccess>
{
  public:
    const uint64_t instance;
    const uint64_t grant;
    RepCopyAccess(uint64_t id, uint64_t cycle) : instance(id), grant(cycle) {}

    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<RepCopyAccess>(*this);
    }
};

// T1/T2 may fill the private L2 without choosing an L1 victim.
class L2PrefetchTarget : public Extension<Request, L2PrefetchTarget>
{
  public:
    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<L2PrefetchTarget>(*this);
    }
};

// Per-fragment, page-offset-only index preparation.
class L1IndexPreparation : public Extension<Request, L1IndexPreparation>
{
  public:
    L1IndexPreparation(Tick ready, Addr index) : readyTick(ready), index(index) {}
    Tick readyTick;
    Addr index;
    bool consumed = false;
    // A VIPT read consumes array service at launch. Keep the observed
    // versions until translation selects a way and the protocol grants
    // read permission. Bytes are latched at that observation point.
    bool speculative = false;
    // Only an STLB hit may carry a probe across a data TLB miss, and only
    // the confirmed readable line may use it.
    bool retainedAcrossStlbHit = false;
    unsigned accessBytes = 0;
    const void *owner = nullptr;
    uint64_t generation = 0;
    void invalidate()
    {
        speculative = false;
        retainedAcrossStlbHit = false;
        consumed = true;
    }

    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<L1IndexPreparation>(*this);
    }
};

// Synchronous request-side query for L1 data service. Unlike tryTiming, a
// failed query does not register a retry or block the port. beginLookup()
// charges the array when its lookup starts, independently of packet send.
class L1DataAccessResource
{
  public:
    virtual ~L1DataAccessResource() = default;
    virtual bool bankAvailable(Addr address, uint64_t epoch) const = 0;
    virtual void noteBankAccess(Addr address, uint64_t epoch) = 0;
    virtual bool widthAvailable(bool is_load, unsigned bytes,
                                uint64_t epoch, uint64_t cycle) const = 0;
    virtual void noteWidthAccess(bool is_load, unsigned bytes,
                                 uint64_t epoch, uint64_t cycle) = 0;
    virtual bool speculativeLookupEnabled() const = 0;
    virtual std::shared_ptr<L1IndexPreparation> beginLookup(
        Addr address, Tick ready, uint64_t cycle, unsigned access_bytes,
        unsigned fragment_bytes, uint64_t operation, bool instruction) = 0;
    virtual bool readServiceAvailable(unsigned bytes, uint64_t cycle) const = 0;
    virtual void noteReadService(unsigned bytes, uint64_t cycle) = 0;
};

// Shared implementation of the existing SPR request-side budget. The Ruby
// L1D owns one; other timing ports use it locally in LSQ when selected.
class L1DataAccessBudget : public L1DataAccessResource
{
  private:
    std::array<unsigned, 16> bankUses{};
    uint64_t bankEpoch = uint64_t(-1);
    unsigned loadWidthUsed = 0;
    unsigned storeWidthUsed = 0;
    uint64_t widthEpoch = uint64_t(-1);
    // An admitted load packet and its later miss response can each use
    // one operation slot. The LSQ's reset epoch is *not* a clock: only a
    // core cycle can align it with a response arriving from Ruby.
    unsigned requestReturnWidth = 0;
    unsigned operationsUsed = 0;
    uint64_t operationCycle = uint64_t(-1);
    bool operationAvailable(uint64_t cycle) const
    {
        return !requestReturnWidth || operationCycle != cycle ||
            operationsUsed < requestReturnWidth;
    }
    void noteOperation(uint64_t cycle)
    {
        if (!requestReturnWidth) return;
        assert(operationAvailable(cycle));
        if (operationCycle != cycle) {
            operationCycle = cycle;
            operationsUsed = 0;
        }
        ++operationsUsed;
    }
    struct WideOperation
    {
        uint64_t id = 0;
        bool instruction = false;
    };
    std::array<WideOperation, 2> wideOperations{};
    unsigned wideUses = 0;
    uint64_t wideEpoch = uint64_t(-1);
    // Engineering initial value: four 32-byte array-read units per core
    // cycle, shared by load lookups and data-supplying snoops. This is
    // separate from the LSU issue budget and is not a measured port count.
    unsigned readServiceUsed = 0;
    uint64_t readServiceEpoch = uint64_t(-1);
    std::function<std::shared_ptr<L1IndexPreparation>(Addr, Tick, unsigned)>
        lookup;

  public:
    void setRequestReturnWidth(unsigned width) { requestReturnWidth = width; }
    bool hasRequestReturnLimit() const { return requestReturnWidth != 0; }
    bool fillReturnAvailable(uint64_t cycle) const
    { return operationAvailable(cycle); }
    void noteFillReturn(uint64_t cycle) { noteOperation(cycle); }
    void setLookup(std::function<std::shared_ptr<L1IndexPreparation>(
                       Addr, Tick, unsigned)> fn)
    { lookup = std::move(fn); }
    bool speculativeLookupEnabled() const override { return bool(lookup); }
    std::shared_ptr<L1IndexPreparation> beginLookup(
        Addr address, Tick ready, uint64_t cycle, unsigned access_bytes,
        unsigned fragment_bytes, uint64_t operation, bool instruction) override
    {
        if (!lookup) return nullptr;
        const bool wide = access_bytes >= 64;
        bool existing_wide = false;
        if (wide && wideEpoch == cycle) {
            for (unsigned i = 0; i < wideUses; ++i)
                existing_wide |= wideOperations[i].id == operation &&
                    wideOperations[i].instruction == instruction;
        }
        if (!readServiceAvailable(fragment_bytes, cycle) ||
            (wide && wideEpoch == cycle && !existing_wide && wideUses == 2) ||
            (!wide && !bankAvailable(address, cycle)))
            return nullptr;
        auto result = lookup(address, ready, fragment_bytes);
        if (result && wide) {
            if (wideEpoch != cycle) {
                wideEpoch = cycle;
                wideUses = 0;
            }
            if (!existing_wide)
                wideOperations[wideUses++] = {operation, instruction};
        } else if (result) {
            noteBankAccess(address, cycle);
        }
        if (result) noteReadService(fragment_bytes, cycle);
        return result;
    }
    bool readServiceAvailable(unsigned bytes, uint64_t cycle) const override
    {
        const unsigned used = readServiceEpoch == cycle ? readServiceUsed : 0;
        return used + (bytes + 31) / 32 <= 4;
    }
    void noteReadService(unsigned bytes, uint64_t cycle) override
    {
        if (readServiceEpoch != cycle) {
            readServiceUsed = 0;
            readServiceEpoch = cycle;
        }
        assert(readServiceAvailable(bytes, cycle));
        readServiceUsed += (bytes + 31) / 32;
    }
    bool bankAvailable(Addr address, uint64_t epoch) const override
    {
        return bankEpoch != epoch || bankUses[(address >> 2) & 15] < 2;
    }
    void noteBankAccess(Addr address, uint64_t epoch) override
    {
        if (bankEpoch != epoch) {
            bankUses.fill(0);
            bankEpoch = epoch;
        }
        auto &uses = bankUses[(address >> 2) & 15];
        assert(uses < 2);
        ++uses;
    }
    bool widthAvailable(bool is_load, unsigned bytes,
                        uint64_t epoch, uint64_t cycle) const override
    {
        const unsigned units = (bytes + 31) / 32;
        const unsigned used = widthEpoch == epoch ?
            (is_load ? loadWidthUsed : storeWidthUsed) : 0;
        return used + units <= (is_load ? 4 : 2) &&
            (!is_load || operationAvailable(cycle));
    }
    void noteWidthAccess(bool is_load, unsigned bytes,
                         uint64_t epoch, uint64_t cycle) override
    {
        if (widthEpoch != epoch) {
            loadWidthUsed = storeWidthUsed = 0;
            widthEpoch = epoch;
        }
        assert(widthAvailable(is_load, bytes, epoch, cycle));
        (is_load ? loadWidthUsed : storeWidthUsed) += (bytes + 31) / 32;
        if (is_load) noteOperation(cycle);
    }
};

class L1DataAccessPort
{
  public:
    virtual ~L1DataAccessPort() = default;
    virtual L1DataAccessResource *l1DataAccess() = 0;
    // A disposable read must not register a retry on the RMW line
    // whose paired write is waiting for the same request port.
    virtual bool isBlockedLine(Addr address) const { return false; }
    virtual void prepareInstructionLookup(const std::shared_ptr<Request> &) {}
};

} // namespace gem5
#endif
