// SPDX-License-Identifier: BSD-3-Clause
#ifndef __CPU_O3_STAGE_PARAMS_HH__
#define __CPU_O3_STAGE_PARAMS_HH__

#include "params/O3BAC.hh"
#include "params/O3Fetch.hh"
#include "params/O3Rename.hh"
#include "params/O3ROB.hh"
#include "params/O3IEW.hh"
#include "params/O3LSQ.hh"
#include "params/O3Commit.hh"
#include "sim/sim_object.hh"

namespace gem5::o3
{

// Native parameter and statistic owners. Timing stays on the CPU edge.
class O3BAC : public SimObject
{
  public:
    PARAMS(O3BAC);
    explicit O3BAC(const Params &p) : SimObject(p) {}
};

class O3Fetch : public SimObject
{
  public:
    PARAMS(O3Fetch);
    explicit O3Fetch(const Params &p) : SimObject(p) {}
};

class O3Rename : public SimObject
{
  public:
    PARAMS(O3Rename);
    explicit O3Rename(const Params &p) : SimObject(p) {}
};

class O3ROB : public SimObject
{
  public:
    PARAMS(O3ROB);
    explicit O3ROB(const Params &p) : SimObject(p) {}
};

class O3IEW : public SimObject
{
  public:
    PARAMS(O3IEW);
    explicit O3IEW(const Params &p) : SimObject(p) {}
};

class O3LSQ : public SimObject
{
  public:
    PARAMS(O3LSQ);
    explicit O3LSQ(const Params &p) : SimObject(p) {}
};

class O3Commit : public SimObject
{
  public:
    PARAMS(O3Commit);
    explicit O3Commit(const Params &p) : SimObject(p) {}
};

} // namespace gem5::o3

#endif
