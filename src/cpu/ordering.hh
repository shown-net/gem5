// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_ORDERING_HH__
#define __CPU_ORDERING_HH__

#include <cstdint>

namespace gem5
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

// Work per logical member. A cached sequence can have a compact delivery
// representation. Allocation, ROB and retirement all use the same slots.
struct OrderingWork
{
    unsigned slots;
    unsigned uncached;
    unsigned cached;
};

constexpr OrderingWork
orderingWork(OrderingForm form, unsigned member)
{
    switch (form) {
      case OrderingForm::Pause:
        return {3 + member, 3 + member, 2};
      case OrderingForm::LoadFence:
        return {2 + member, 2 + member, 2};
      case OrderingForm::FullFence:
        return {1 + member, 1 + member, 2};
      case OrderingForm::TimestampRead:
        return {4, 4u - (member >= 3), unsigned(member < 4)};
      case OrderingForm::Timestamp:
        return {4u + (member == 0), 4u - (member == 5), unsigned(member < 4)};
      case OrderingForm::Flush:
        return {2, 2, 2};
      case OrderingForm::LockedCompareExchange:
      case OrderingForm::LockedAdd:
      case OrderingForm::LockedArithmetic:
      case OrderingForm::Exchange:
        // Locked RMWs allocate the four entry uops as well as the
        // sequenced work. Delivery still uses the compact DSB form.
        return {1u + (member < 3) + (member < 4),
                1u + (member < 3), unsigned(member < 4)};
      default:
        return {1, 1, 1};
    }
}

} // namespace gem5
#endif
