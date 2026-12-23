// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_OPERAND_PROGRESS_HH__
#define __CPU_O3_SML_OPERAND_PROGRESS_HH__

#include "base/sml/phase.hh"

namespace gem5::o3
{

// One instance per dynamic operation. Events only carry facts; the owner
// applies the accepted transition synchronously at its observation point.
struct OperandProgressTable
{
    struct Waiting {};
    struct Predicted {};
    struct Candidate {};
    struct Reading {};
    struct WaitReal {};
    struct Executing {};
    struct Completed {};
    struct Hint {};
    struct HintExpired {};
    struct InputsReady {};
    struct PathDelayed {};
    struct ReserveRead {};
    struct Launch {};
    struct ReadHit {};
    struct ReadMiss {};
    struct Finish {};
    struct Cancel {};

    constexpr auto operator()() const
    {
        using namespace sml::dsl;
        return make_transition_table(
            *state<Waiting> + event<Hint> = state<Predicted>,
            state<Predicted> + event<HintExpired> = state<Waiting>,
            state<Waiting> + event<InputsReady> = state<Candidate>,
            state<WaitReal> + event<InputsReady> = state<Candidate>,
            state<Candidate> + event<PathDelayed> = state<WaitReal>,
            state<Predicted> + event<ReserveRead> = state<Reading>,
            state<Candidate> + event<ReserveRead> = state<Reading>,
            state<Candidate> + event<Launch> = state<Executing>,
            state<Reading> + event<ReadHit> = state<Executing>,
            state<Reading> + event<ReadMiss> = state<WaitReal>,
            state<Executing> + event<Finish> = state<Completed>,
            state<Waiting> + event<Cancel> = X,
            state<Predicted> + event<Cancel> = X,
            state<Candidate> + event<Cancel> = X,
            state<Reading> + event<Cancel> = X,
            state<WaitReal> + event<Cancel> = X,
            state<Executing> + event<Cancel> = X
        );
    }
};

class OperandProgress : private sml::PhaseMachine<OperandProgressTable>
{
  public:
    bool fresh() const { return is<Waiting>(); }
    bool predicted() const { return is<Predicted>(); }
    bool waiting() const { return is<WaitReal>(); }
    bool candidate() const { return is<Candidate>(); }
    bool reading() const { return is<Reading>(); }
    bool executing() const { return is<Executing>(); }
    bool completed() const { return is<Completed>(); }
    bool cancelled() const { return finished(); }

    // Competing producer hints and repeated source wakes are normal.
    bool hint() { return tryAdvance(Hint{}); }
    void expire() { advance<HintExpired>(); }
    bool inputsReady() { return tryAdvance(InputsReady{}); }
    void delay() { advance<PathDelayed>(); }
    void reserveRead() { advance<ReserveRead>(); }
    void launch() { advance<Launch>(); }
    void readDue(bool readable)
    {
        if (readable)
            advance<ReadHit>();
        else
            advance<ReadMiss>();
    }
    // Independent named effects may mature during another input's retry.
    void resultDue() const
    {
        panic_if(!waiting() && !candidate() && !executing(),
                 "Result due outside a granted operation or retry");
    }
    void complete() { advance<Finish>(); }
    void cancel() { advance<Cancel>(); }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_OPERAND_PROGRESS_HH__
