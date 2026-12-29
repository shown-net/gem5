// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <array>
#include <functional>
#include <unordered_map>
#include <vector>

#include "arch/x86/warmup.hh"
#include "base/types.hh"

namespace gem5
{

class ThreadContext;

namespace X86ISA::warmup
{

// resolve returns only resident RAM. input supplies an unmodified
// initial line from VMA evidence, never an assumed physical mapping.
using Resolve = std::function<const uint8_t *(Addr)>;
using Input = std::function<const uint8_t *(Addr, Addr, unsigned, bool)>;
using Emit = std::function<void(Kind, Addr, unsigned, uint64_t)>;

uint64_t executeUntil(ThreadContext &tc, Addr stop, const Resolve &resolve,
                      const Input &input, const Emit &emit, bool preview);

} // namespace X86ISA::warmup
} // namespace gem5
