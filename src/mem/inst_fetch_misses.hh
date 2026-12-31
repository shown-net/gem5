// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_INST_FETCH_MISSES_HH__
#define __MEM_INST_FETCH_MISSES_HH__

#include <cstdint>
#include <memory>

#include "base/extensible.hh"

namespace gem5
{
class Request;

// A validation and its byte fetch share one request. Only the first
// dynamic consumer can take each fact. A DSB hit needs the translation
// but cannot consume a speculative instruction-cache fill.
struct InstFetchMisses : public Extension<Request, InstFetchMisses>
{
    explicit InstFetchMisses(bool user_mode) : user(user_mode) {}

    // A late L2 lookup must use the privilege at request creation.
    const bool user;
    enum : uint8_t { Itlb = 1, Stlb = 2, L1i = 4, L2 = 8 };
    uint8_t bits = 0;

    uint8_t take(bool bytes)
    {
        const uint8_t result = bytes ? bits : bits & (Itlb | Stlb);
        bits &= ~result;
        return result;
    }

    std::unique_ptr<ExtensionBase> clone() const override
    {
        return std::make_unique<InstFetchMisses>(*this);
    }
};
} // namespace gem5
#endif
