// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_DELIVERY_GROUP_HH__
#define __CPU_O3_DELIVERY_GROUP_HH__

#include <memory>
#include "cpu/inst_seq.hh"

namespace gem5::o3
{
// Decoded delivery grouping is independent of Rename allocation grouping.
struct DeliveryGroup
{
    const InstSeqNum leader;
    const unsigned stride;
    InstSeqNum end;
    DeliveryGroup(InstSeqNum first, InstSeqNum last, unsigned step)
        : leader(first), stride(step), end(last) {}
    void truncate(InstSeqNum through)
    {
        if (leader <= through && through < end)
            end = leader + ((through - leader) / stride) * stride;
    }
};
using DeliveryGroupPtr = std::shared_ptr<DeliveryGroup>;
}
#endif
