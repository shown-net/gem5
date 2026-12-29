// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_ORDERING_HH__
#define __CPU_O3_ORDERING_HH__

#include "cpu/ordering.hh"

#include "cpu/o3/stage_demand.hh"

namespace gem5::o3
{

// The 8457C ms-hint and fence-work controls measure these increments
// per completed instruction, including delivery from a cached sequence.
struct OrderingRetirement
{
    unsigned msUnits;
    unsigned memoryUnits;
    bool msFlow;  // A cached sequence can retire a flow without MS delivery.
};

constexpr OrderingRetirement
orderingRetirement(OrderingForm form)
{
    switch (form) {
      case OrderingForm::Pause: return {6, 0, true};
      case OrderingForm::LoadFence: return {4, 0, true};
      case OrderingForm::FullFence: return {2, 1, true};
      case OrderingForm::Timestamp: return {22, 0, true};
      case OrderingForm::TimestampRead: return {17, 0, true};
      case OrderingForm::Flush: return {3, 0, true};
      case OrderingForm::LockedCompareExchange: return {9, 0, true};
      case OrderingForm::LockedAdd: return {8, 0, true};
      case OrderingForm::LockedArithmetic:
      case OrderingForm::Exchange: return {7, 0, true};
      default: return {0, 0, false};
    }
}

constexpr StageDemand
orderingDemand(OrderingWork work)
{
    StageDemand result;
    result.allocationUnits = result.robUnits = work.slots;
    result.retirementUnits = result.retirementUops = work.slots;
    return result;
}

} // namespace gem5::o3
#endif
