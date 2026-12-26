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


#include "mem/ruby/network/garnet/SwitchAllocator.hh"

#include "debug/RubyNetwork.hh"
#include "mem/ruby/network/garnet/GarnetNetwork.hh"
#include "mem/ruby/network/garnet/InputUnit.hh"
#include "mem/ruby/network/garnet/OutputUnit.hh"
#include "mem/ruby/network/garnet/Router.hh"

namespace gem5
{

namespace ruby
{

namespace garnet
{

SwitchAllocator::SwitchAllocator(Router *router)
{
    m_router = router;
    m_num_vcs = m_router->get_num_vcs();
    m_vc_per_vnet = m_router->get_vc_per_vnet();

    m_input_arbiter_activity = 0;
    m_output_arbiter_activity = 0;
}

void
SwitchAllocator::init()
{
    m_num_inports = m_router->get_num_inports();
    m_num_outports = m_router->get_num_outports();
    m_round_robin_inport.assign(m_num_outports, 0);
    m_round_robin_invc.assign(m_num_inports, 0);
    m_requests.assign(m_num_outports, {});
}

/*
 * The router performs two-stage switch allocation. At the end, a free
 * output VC is assigned to the winning flits of each output port.
 * There is no separate VCAllocator stage like the one in garnet1.0.
 * After a grant, ready contenders may need another arbitration edge.
 * A blocked round also retries on the next edge.
 */

void
SwitchAllocator::allocate()
{
    const auto result = arbitrate_inports();
    if (result == Nominations::Empty)
        return; // Later pipeline stages have their own due edges.
    if (result == Nominations::Blocked)
        m_router->get_net_ptr()->switchBlocked();
    if (result == Nominations::Offered)
        arbitrate_outports();
    check_for_wakeup();
}

/*
 * SA-I (or SA-i) loops through all input VCs at every input port,
 * and selects one in a round robin manner.
 *    - For HEAD/HEAD_TAIL flits only selects an input VC whose output port
 *     has at least one free output VC.
 *    - For BODY/TAIL flits, only selects an input VC that has credits
 *      in its output VC.
 * Places a request for the output port from this input VC.
 */

SwitchAllocator::Nominations
SwitchAllocator::arbitrate_inports()
{
    auto result = Nominations::Empty;
    // Select a VC from each input in a round robin manner
    // Independent arbiter at each input port
    for (int inport = m_router->nextBufferedInput(); inport >= 0;
         inport = m_router->nextBufferedInput(inport + 1)) {
        auto *input_unit = m_router->getInputUnit(inport);
        assert(!input_unit->empty());

        const int sole = input_unit->soleVC();
        int invc = sole >= 0 ? sole : m_round_robin_invc[inport];
        const int limit = sole >= 0 ? 1 : m_num_vcs;
        for (int invc_iter = 0; invc_iter < limit; ++invc_iter) {
            if (input_unit->need_stage(invc, SA_, curTick())) {
                if (result == Nominations::Empty)
                    result = Nominations::Blocked;

                int outport = input_unit->get_outport(invc);
                int outvc = input_unit->get_outvc(invc);

                // check if the flit in this InputVC is allowed to be sent
                // send_allowed conditions described in that function.
                bool make_request =
                    send_allowed(inport, invc, outport, outvc);

                if (make_request) {
                    result = Nominations::Offered;
                    m_input_arbiter_activity++;
                    m_requests[outport].consider(
                        inport, invc, m_round_robin_inport[outport]);

                    break; // got one vc winner for this port
                }
            }

            invc++;
            if (invc >= m_num_vcs)
                invc = 0;
        }
    }
    return result;
}

/*
 * SA-II (or SA-o) loops through all output ports,
 * and selects one input VC (that placed a request during SA-I)
 * as the winner for this output port in a round robin manner.
 *      - For HEAD/HEAD_TAIL flits, performs simplified outvc allocation.
 *        (i.e., select a free VC from the output port).
 *      - For BODY/TAIL flits, decrement a credit in the output vc.
 * The winning flit is read out from the input VC and sent to the
 * CrossbarSwitch.
 * An increment_credit signal is sent from the InputUnit
 * to the upstream router. For HEAD_TAIL/TAIL flits, is_free_signal in the
 * credit is set to true.
 */

void
SwitchAllocator::arbitrate_outports()
{
    // SA-I gathered the winning request for each output. Keep grants,
    // credits and cursor updates in the original SA-II output order.
    for (int outport = 0; outport < m_num_outports; ++outport) {
        const auto [inport, invc] = m_requests[outport];
        if (inport < 0)
            continue;
        m_requests[outport] = {};
        auto output_unit = m_router->getOutputUnit(outport);
        auto input_unit = m_router->getInputUnit(inport);

        int outvc = input_unit->get_outvc(invc);
        if (outvc == -1) {
            // VC Allocation - select any free VC from outport
            outvc = vc_allocate(outport, inport, invc);
        }

        // remove flit from Input VC
        flit *t_flit = input_unit->getTopFlit(invc);

        DPRINTF(RubyNetwork, "Router %d granted VC %d on %s to "
                "VC %d on %s for flit %s at cycle %lld\n",
                m_router->get_id(), outvc,
                m_router->getPortDirectionName(output_unit->get_direction()),
                invc,
                m_router->getPortDirectionName(input_unit->get_direction()),
                *t_flit, m_router->curCycle());

        // Route computation set the VC's port. The crossbar consumes
        // the port and downstream VC carried by the granted flit.
        t_flit->set_outport(outport);
        t_flit->set_vc(outvc);
        output_unit->decrement_credit(outvc);
        t_flit->advance_stage(ST_, curTick());
        m_router->grant_switch(inport, t_flit);
        m_router->get_net_ptr()->switchGrant();
        m_output_arbiter_activity++;

        const bool tail = t_flit->get_type() == TAIL_ ||
                          t_flit->get_type() == HEAD_TAIL_;
        if (tail) {
            assert(!input_unit->isReady(invc, curTick()));
            input_unit->closePacket(invc);
        }
        // Input and output each have one winner. Both links launch on
        // the next edge, but use their own latency and VC number.
        input_unit->increment_credit(invc, tail, *t_flit);

        // Advance both cursors only after the switch grant.
        m_round_robin_inport[outport] =
            inport + 1 == m_num_inports ? 0 : inport + 1;
        m_round_robin_invc[inport] =
            invc + 1 == m_num_vcs ? 0 : invc + 1;
    }
}

/*
 * A flit can be sent only if
 * (1) there is at least one free output VC at the
 *     output port (for HEAD/HEAD_TAIL),
 *  or
 * (2) if there is at least one credit (i.e., buffer slot)
 *     within the VC for BODY/TAIL flits of multi-flit packets.
 * and
 * (3) pt-to-pt ordering is not violated in ordered vnets, i.e.,
 *     there should be no other flit in this input port
 *     within an ordered vnet
 *     that arrived before this flit and is requesting the same output port.
 */

bool
SwitchAllocator::send_allowed(int inport, int invc, int outport, int outvc)
{
    // Check if outvc needed
    // Check if credit needed (for multi-flit packet)
    // Check if ordering violated (in ordered vnet)

    int vnet = get_vnet(invc);
    bool has_outvc = (outvc != -1);
    bool has_credit = false;

    auto output_unit = m_router->getOutputUnit(outport);
    if (!has_outvc) {

        // needs outvc
        // this is only true for HEAD and HEAD_TAIL flits.

        if (output_unit->has_free_vc(vnet)) {

            has_outvc = true;

            // each VC has at least one buffer,
            // so no need for additional credit check
            has_credit = true;
        }
    } else {
        has_credit = output_unit->has_credit(outvc);
    }

    // cannot send if no outvc or no credit.
    if (!has_outvc || !has_credit)
        return false;


    // Only a different VC can hold an older flit for this output.
    auto *input_unit = m_router->getInputUnit(inport);
    if (input_unit->soleVC() < 0 &&
        m_router->get_net_ptr()->isVNetOrdered(vnet)) {

        // enqueue time of this flit
        Tick t_enqueue_time = input_unit->get_enqueue_time(invc);

        // check if any other flit is ready for SA and for same output port
        // and was enqueued before this flit
        int vc_base = vnet*m_vc_per_vnet;
        for (int vc_offset = 0; vc_offset < m_vc_per_vnet; vc_offset++) {
            int temp_vc = vc_base + vc_offset;
            if (input_unit->need_stage(temp_vc, SA_, curTick()) &&
               (input_unit->get_outport(temp_vc) == outport) &&
               (input_unit->get_enqueue_time(temp_vc) < t_enqueue_time)) {
                return false;
            }
        }
    }

    return true;
}

// Assign a free VC to the winner of the output port.
int
SwitchAllocator::vc_allocate(int outport, int inport, int invc)
{
    // Select a free VC from the output port
    int outvc =
        m_router->getOutputUnit(outport)->select_free_vc(get_vnet(invc));

    // has to get a valid VC since it checked before performing SA
    assert(outvc != -1);
    m_router->getInputUnit(inport)->grant_outvc(invc, outvc);
    return outvc;
}

// Wakeup the router next cycle to perform SA again
// if there are flits ready.
void
SwitchAllocator::check_for_wakeup()
{
    Tick nextCycle = m_router->clockEdge(Cycles(1));

    if (m_router->alreadyScheduled(nextCycle)) {
        return;
    }

    for (int i = m_router->nextBufferedInput(); i >= 0;
         i = m_router->nextBufferedInput(i + 1)) {
        auto *input = m_router->getInputUnit(i);
        assert(!input->empty());
        const int sole = input->soleVC();
        const int end = sole >= 0 ? sole + 1 : m_num_vcs;
        for (int j = sole >= 0 ? sole : 0; j < end; ++j) {
            if (input->need_stage(j, SA_, nextCycle)) {
                m_router->schedule_wakeup(Cycles(1));
                return;
            }
        }
    }
}

int
SwitchAllocator::get_vnet(int invc)
{
    int vnet = invc/m_vc_per_vnet;
    assert(vnet < m_router->get_num_vnets());
    return vnet;
}


void
SwitchAllocator::resetStats()
{
    m_input_arbiter_activity = 0;
    m_output_arbiter_activity = 0;
}

} // namespace garnet
} // namespace ruby
} // namespace gem5
