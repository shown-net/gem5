// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "arch/x86/pcstate.hh"
#include "cpu/static_inst.hh"
#include "ftc/fst_memory_requests.hh"
#include "mem/functional_translation.hh"
#include "mem/request.hh"

namespace gem5::ftc
{

// Only one member is in flight. Atomic reuses its requests even between
// pieces of the same access. Freeze the fields we actually publish.
struct Instruction
{
    StaticInstPtr staticInst, macroop;
    X86ISA::PCState pc;
    std::vector<RegId> registers;
    std::vector<TranslationFragment> translations;
    using Facts = fst::RequestFacts;
    Facts request;
    uint32_t size = 0;
    bool fromUser = false, syscall = false, htm = false;
    Addr addressSpace = 0;
    bool complete = false, local = false;
    RegVal rax = 0;

    Addr physicalAddress() const { return translations.front().physical_address; }
    Addr virtualAddress() const { return translations.front().virtual_address; }

    void
    observe(const RequestPtr &req)
    {
        auto &r = request;
        const auto flags = req->getFlags();
        const auto &mask = req->getByteEnable();
        const auto bytes = req->getSize();
        const bool first = translations.empty();
        if (first) {
            r = {};
            size = 0;
            r.flags = flags;
            r.context = req->hasContextId() ? req->contextId() : 0;
            r.requestor = req->requestorId();
            complete = true;
            local = req->isLocalAccess();
        } else {
            r.attributes |= Facts::Split;
            complete &= !local && !req->isLocalAccess() &&
                translations.size() == 1 && r.flags == flags &&
                r.requestor == req->requestorId() &&
                req->getVaddr() == virtualAddress() + size;
        }
        complete &= req->hasContextId() && r.context == req->contextId() &&
            bytes && bytes <= 64 && size <= 64 - bytes && mask.size() == bytes;
        if (complete) {
            for (unsigned i = 0; i < bytes; ++i) {
                if (mask[i])
                    r.byteEnable |= uint64_t{1} << (i + size);
                else
                    r.attributes |= Facts::Masked;
            }
        }
        if (req->isAtomic() || req->isLLSC())
            r.attributes |= Facts::Atomic;
        if (req->isSecure())
            r.attributes |= Facts::Secure;
        if (req->isUncacheable())
            r.attributes |= Facts::Uncacheable;
        if (req->isStrictlyOrdered())
            r.attributes |= Facts::StrictlyOrdered;
        if (req->hasNoAddr() || req->isLLSC() || req->isAtomic() ||
            req->isReadModifyWrite() || req->isSwap() || req->isMemMgmt() ||
            req->isRelease() || req->isLocalAccess() ||
            req->isCacheMaintenance() ||
            (flags & (Request::STORE_NO_DATA | Request::STASH_ONCE |
                      Request::STASH_ONCE_UNIQUE | Request::HAS_NO_ADDR |
                      Request::STORE_PREPARE | Request::REP_BULK)))
            r.attributes |= Facts::Special;
        size += bytes;
        appendFunctionalTranslation(req, translations);
        const auto &piece = translations.back();
        fatal_if(piece.virtual_address != req->getVaddr() ||
                 piece.physical_address != req->getPaddr() ||
                 piece.size != bytes, "Stale Atomic translation");
    }
};

} // namespace gem5::ftc
