// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_STAGE_CLAIM_HH__
#define __CPU_O3_STAGE_CLAIM_HH__

#include <cassert>
#include <cstdint>

#include "base/logging.hh"

namespace gem5::o3
{

// Admission and arrival have separate deadlines. A squash can withdraw only
// an in-flight reservation. The stage releases resident work explicitly,
// including the IQ's suspension and later re-admission of a replay.
class StageClaim
{
    enum class State : uint8_t { Vacant, Reserved, Resident };
    State state = State::Vacant;
    unsigned charge = 0;

  public:
    bool reserved() const { return state == State::Reserved; }
    bool resident() const { return state == State::Resident; }
    bool held() const { return state != State::Vacant; }
    unsigned slots() const { return charge; }

    void reserve(unsigned slots)
    {
        panic_if(held(), "Duplicate allocation");
        charge = slots;
        state = State::Reserved;
    }
    void arrive()
    {
        panic_if(!reserved(), "Arriving without a reservation");
        state = State::Resident;
    }
    void withdraw()
    {
        panic_if(!reserved(), "Withdrawing a non-reserved entry");
        state = State::Vacant;
    }
    void release()
    {
        panic_if(!resident(), "Releasing a non-resident entry");
        state = State::Vacant;
    }

    // A compound operation releases one physical slot per action.
    unsigned
    releaseOne()
    {
        assert(resident() && charge);
        return --charge;
    }
};

} // namespace gem5::o3

#endif // __CPU_O3_STAGE_CLAIM_HH__
