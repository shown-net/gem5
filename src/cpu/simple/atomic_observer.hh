// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include "cpu/static_inst.hh"
#include "mem/request.hh"

namespace gem5
{

class SimpleExecContext;

// Atomic execution is synchronous. Request and PC storage may be reused
// immediately after each callback.
class AtomicObserver
{
  public:
    virtual ~AtomicObserver() = default;
    virtual void fetch(const RequestPtr &) = 0;
    virtual void begin(const StaticInstPtr &, const StaticInstPtr &) = 0;
    virtual void memory(const RequestPtr &) = 0;
    virtual void commit(const SimpleExecContext &) = 0;
    virtual void advanced() = 0;
    virtual void beforeFault(const Fault &) = 0;
};

} // namespace gem5
