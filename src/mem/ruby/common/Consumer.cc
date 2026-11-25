/*
 * Copyright (c) 2020-2021 ARM Limited
 * All rights reserved.
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder.  You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2012 Mark D. Hill and David A. Wood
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

#include "mem/ruby/common/Consumer.hh"

#include <cassert>

#include "base/logging.hh"

namespace gem5
{

namespace ruby
{

Consumer::Consumer(ClockedObject *_em, Event::Priority ev_prio)
    : m_wakeup_event([this]{ processCurrentEvent(); },
                    "Consumer Event", false, ev_prio),
      em(_em)
{ }

void
Consumer::scheduleEvent(Cycles time_delta)
{
    scheduleWakeupTick(em->clockEdge(time_delta));
}

void
Consumer::scheduleEventAbsolute(Tick evt_time)
{
    scheduleWakeupTick(divCeil(evt_time, em->clockPeriod()) *
                       em->clockPeriod());
}

void
Consumer::scheduleWakeupTick(Tick when)
{
    assert(em->eventQueue() == curEventQueue());
    gem5_assert(when >= em->clockEdge(),
                "Cannot schedule wakeups in the past");
    invalidateEmptyInputs();
    if (m_wakeup_event.scheduled()) {
        if (m_wakeup_event.when() == when)
            return;
        if (m_wakeup_event.when() <= when) {
            m_wakeup_ticks.insert(when);
            return;
        }
        m_wakeup_ticks.insert(m_wakeup_event.when());
        em->reschedule(m_wakeup_event, when, true);
        return;
    }
    if (m_wakeup_ticks.empty() || when < *m_wakeup_ticks.begin()) {
        em->schedule(m_wakeup_event, when);
    } else {
        m_wakeup_ticks.insert(when);
        scheduleNextWakeup();
    }
}

void
Consumer::scheduleNextWakeup()
{
    // look for the next tick in the future to schedule
    auto it = m_wakeup_ticks.lower_bound(em->clockEdge());
    if (it != m_wakeup_ticks.end()) {
        Tick when = *it;
        if (m_wakeup_event.scheduled() && (when < m_wakeup_event.when())) {
            m_wakeup_ticks.erase(it);
            m_wakeup_ticks.insert(m_wakeup_event.when());
            em->reschedule(m_wakeup_event, when, true);
        } else if (!m_wakeup_event.scheduled()) {
            m_wakeup_ticks.erase(it);
            em->schedule(m_wakeup_event, when);
        }
    }
}

void
Consumer::processCurrentEvent()
{
    assert(em->clockEdge() == m_wakeup_event.when());
    wakeup();
    scheduleNextWakeup();
}

} // namespace ruby
} // namespace gem5
