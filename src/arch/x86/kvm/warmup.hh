// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "base/types.hh"

namespace gem5
{

class ThreadContext;

// Tied to the worker vCPU, never to a workload symbol or a host PID.
class KvmWarmup
{
  public:
    // Only the breakpoint coordinates are needed for a cold START.
    const Addr start, cr3;
    KvmWarmup(ThreadContext &tc, Addr start, const std::string &executable,
              const std::vector<uint64_t> &layout);
    ~KvmWarmup();
    std::string save(ThreadContext &tc, Addr end, const std::string &path,
                     const std::string &identity);

  private:
    friend class X86KvmCPU;
    struct History;
    std::unique_ptr<History> history;
};

} // namespace gem5
