// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_SML_OPERAND_PROGRESS_HH__
#define __CPU_O3_SML_OPERAND_PROGRESS_HH__

#include "base/sml/machine.hh"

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
    struct Hint { bool eligible; };
    struct HintExpired {};
    struct InputsReady {};
    struct PathDelayed {};
    struct PortGranted { bool validate; };
    struct ReadDue { bool readable; };
    struct ResultDue {};
    struct Finish {};
    struct Cancel {};

    auto operator()() const
    {
        using namespace boost::sml;
        auto canPredict = [](const Hint &e) { return e.eligible; };
        auto validate = [](const PortGranted &e) { return e.validate; };
        auto readable = [](const ReadDue &e) { return e.readable; };
        return make_transition_table(
            *state<Waiting> + event<Hint> [canPredict] = state<Predicted>,
            state<Predicted> + event<HintExpired> = state<Waiting>,
            state<Waiting> + event<InputsReady> = state<Candidate>,
            state<WaitReal> + event<InputsReady> = state<Candidate>,
            state<Candidate> + event<PathDelayed> = state<WaitReal>,
            state<Predicted> + event<PortGranted> = state<Reading>,
            state<Candidate> + event<PortGranted> [validate] = state<Reading>,
            state<Candidate> + event<PortGranted> = state<Executing>,
            state<Reading> + event<ReadDue> [readable] = state<Executing>,
            state<Reading> + event<ReadDue> = state<WaitReal>,
            // Independent named effects may mature during another input's retry.
            state<WaitReal> + event<ResultDue>,
            state<Candidate> + event<ResultDue>,
            state<Executing> + event<ResultDue>,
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

class OperandProgress : private sml::Machine<OperandProgressTable>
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
    bool hint(bool eligible) { return tryAdvance(Hint{eligible}); }
    void expire() { advance<HintExpired>(); }
    bool inputsReady() { return tryAdvance(InputsReady{}); }
    void delay() { advance<PathDelayed>(); }
    void grant(bool validate) { advance(PortGranted{validate}); }
    void readDue(bool readable) { advance(ReadDue{readable}); }
    void resultDue() { advance<ResultDue>(); }
    void complete() { advance<Finish>(); }
    void cancel() { advance<Cancel>(); }
};

} // namespace gem5::o3

#endif // __CPU_O3_SML_OPERAND_PROGRESS_HH__
