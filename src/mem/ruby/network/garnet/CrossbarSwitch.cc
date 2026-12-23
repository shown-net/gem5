/*
 * Copyright (c) 2020 Inria
 * Copyright (c) 2016 Georgia Institute of Technology
 * Copyright (c) 2008 Princeton University
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are
 * met: redistributions of source code must retain the above copyright
 * notice, this list of conditions and the following disclaimer;
 * redistributions in binary form must reproduce the above copyright
 * notice, this list of conditions and the following disclaimer in the
 * documentation and/or other materials provided with the distribution;
 * neither the name of the copyright holders nor the names of its
 * contributors may be used to endorse or promote products derived from
 * this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
 * "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
 * LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
 * A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
 * OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
 * SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
 * LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */


#include "mem/ruby/network/garnet/CrossbarSwitch.hh"

#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/garnet/OutputUnit.hh"
#include "mem/ruby/network/garnet/Router.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

CrossbarSwitch::CrossbarSwitch(Router *router)
  : m_router(router), m_crossbar_activity(0)
{
}

void
CrossbarSwitch::init()
{
    winners.resize(m_router->get_num_inports());
}

/*
 * The crossbar loops through all input ports,
 * and sends the winning flit (from SA) out of its output port on to the
 * output link. The output link is scheduled for wakeup in the next cycle.
 */

void
CrossbarSwitch::traverse()
{
    DPRINTF(RubyNetwork, "Crossbar transfer at Router %d "
            "at time: %lld\n",
            m_router->get_id(), m_router->curCycle());

    const Tick launch = m_router->clockEdge(Cycles(1));
    for (auto &winner : winners) {
        if (!winner)
            continue;
        assert(winner->is_stage(ST_, curTick()));
        winner->advance_stage(LT_, launch);
        winner->set_time(launch);
        m_router->getOutputUnit(winner->get_outport())->insert_flit(winner);
        winner = nullptr;
        ++m_crossbar_activity;
    }
}

bool
CrossbarSwitch::functionalRead(Packet *pkt, WriteMask &mask)
{
    bool read = false;
    for (auto *winner : winners) {
        if (winner && winner->functionalRead(pkt, mask))
            read = true;
    }
    return read;
}

uint32_t
CrossbarSwitch::functionalWrite(Packet *pkt)
{
    uint32_t writes = 0;
    for (auto *winner : winners) {
        if (winner && winner->functionalWrite(pkt))
            ++writes;
    }
    return writes;
}

void
CrossbarSwitch::resetStats()
{
    m_crossbar_activity = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
