// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_ORDERING_HH__
#define __CPU_O3_ORDERING_HH__

#include <cstdint>

#include "cpu/o3/stage_demand.hh"

namespace gem5::o3
{

enum class OrderingForm : uint8_t {
    None, Pause, LoadFence, FullFence, StoreFence, Timestamp, TimestampRead,
    Flush, LockedCompareExchange, LockedAdd, LockedArithmetic, Exchange
};

constexpr bool
lockedSequence(OrderingForm form)
{
    return form == OrderingForm::LockedArithmetic ||
        form == OrderingForm::LockedCompareExchange ||
        form == OrderingForm::LockedAdd || form == OrderingForm::Exchange;
}

constexpr bool
sequenced(OrderingForm form)
{
    return form != OrderingForm::None && form != OrderingForm::StoreFence;
}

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

// One architectural instruction can have different counts at delivery,
// allocation and execution. Distribute its slots over functional members,
// keeping each element within the physical MS, rename and retirement widths.
// Source: SPR ordering-service and pause-layout controls in the CPU project.
constexpr StageDemand
orderingDemand(OrderingForm form, bool cached, unsigned member)
{
    StageDemand result;
    unsigned slots = 1, delivered = 1;
    switch (form) {
      case OrderingForm::Pause:
        slots = (cached ? 5 : 3) + member;
        delivered = cached ? 2 : slots;
        break;
      case OrderingForm::LoadFence:
        slots = (cached ? 4 : 2) + member;
        delivered = cached ? 2 : slots;
        break;
      case OrderingForm::FullFence:
        slots = (cached ? 3 : 1) + member;
        delivered = cached ? 2 : slots;
        break;
      case OrderingForm::TimestampRead:
        // Five members. The DSB delivers four units with two extra
        // allocation slots. A sequencer entry delivers 18 units.
        slots = 4 + unsigned(cached && member < 2);
        delivered = cached ? unsigned(member < 4) : 4 - (member >= 3);
        break;
      case OrderingForm::Timestamp:
        // Six functional members. A DSB entry expands four delivered
        // units into 27 slots. The sequencer supplies 23 units directly,
        // with two additional slots for entering the sequence.
        slots = 4 + (member < (cached ? 3u : 1u));
        delivered = cached ? unsigned(member < 4) : 4 - (member == 5);
        break;
      case OrderingForm::Flush:
        slots = delivered = 2;
        break;
      case OrderingForm::LockedCompareExchange:
      case OrderingForm::LockedAdd:
      case OrderingForm::LockedArithmetic:
      case OrderingForm::Exchange:
        // A hot locked sequence delivers four DSB units. Its expansion
        // at allocation consumes another four slots over the MS path.
        slots = 1 + unsigned(member < 3) + unsigned(cached && member < 4);
        delivered = cached ? unsigned(member < 4) : slots;
        break;
      case OrderingForm::StoreFence:
      case OrderingForm::None:
        break;
    }
    result.frontendUnits = result.idqUnits = delivered;
    result.allocationUnits = result.robUnits = slots;
    result.retirementUnits = result.retirementUops = slots;
    return result;
}

} // namespace gem5::o3
#endif
