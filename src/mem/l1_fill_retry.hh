// SPDX-License-Identifier: BSD-3-Clause
#ifndef __MEM_L1_FILL_RETRY_HH__
#define __MEM_L1_FILL_RETRY_HH__

#include "mem/packet.hh"

namespace gem5
{

// Optional notification on the original packet's sender chain. No packet
// or callback survives a response. The demand remains with the cache.
class L1ReadSender : public Packet::SenderState
{
  public:
    virtual void fillBlocked(const RequestPtr &request) = 0;
};

} // namespace gem5

#endif // __MEM_L1_FILL_RETRY_HH__
