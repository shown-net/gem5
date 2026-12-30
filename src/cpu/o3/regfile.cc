/*
 * Copyright (c) 2016-2018, 2025 Arm Limited
 * All rights reserved
 *
 * The license below extends only to copyright in the software and shall
 * not be construed as granting a license to any other intellectual
 * property including but not limited to intellectual property relating
 * to a hardware implementation of the functionality of the software
 * licensed hereunder. You may use the software subject to the license
 * terms below provided that you ensure that this notice is replicated
 * unmodified and in its entirety in all distributions of the software,
 * modified or unmodified, in source code or in binary form.
 *
 * Copyright (c) 2004-2005 The Regents of The University of Michigan
 * Copyright (c) 2013 Advanced Micro Devices, Inc.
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

#include "cpu/o3/regfile.hh"

#include <limits>

#include "cpu/o3/cpu.hh"
#include "cpu/o3/free_list.hh"

namespace gem5
{

namespace o3
{

PhysRegFile::PhysRegFile(CPU *_cpu, unsigned _numPhysicalIntRegs,
                         unsigned _numPhysicalFloatRegs,
                         unsigned _numPhysicalVecRegs,
                         unsigned _numPhysicalVecPredRegs,
                         unsigned _numPhysicalMatRegs,
                         unsigned _numPhysicalCCRegs,
                         const BaseISA::RegClasses &reg_classes)
    : cpu(_cpu),
      intRegFile(*reg_classes.at(IntRegClass), _numPhysicalIntRegs),
      floatRegFile(*reg_classes.at(FloatRegClass), _numPhysicalFloatRegs),
      vectorRegFile(*reg_classes.at(VecRegClass), _numPhysicalVecRegs),
      vectorElemRegFile(*reg_classes.at(VecElemClass),
                        _numPhysicalVecRegs *
                            (reg_classes.at(VecElemClass)->numRegs() /
                             reg_classes.at(VecRegClass)->numRegs())),
      vecPredRegFile(*reg_classes.at(VecPredRegClass),
                     _numPhysicalVecPredRegs),
      matRegFile(*reg_classes.at(MatRegClass), _numPhysicalMatRegs),
      ccRegFile(*reg_classes.at(CCRegClass), _numPhysicalCCRegs),
      numPhysicalIntRegs(_numPhysicalIntRegs),
      numPhysicalFloatRegs(_numPhysicalFloatRegs),
      numPhysicalVecRegs(_numPhysicalVecRegs),
      numPhysicalVecElemRegs(_numPhysicalVecRegs *
                             (reg_classes.at(VecElemClass)->numRegs() /
                              reg_classes.at(VecRegClass)->numRegs())),
      numPhysicalVecPredRegs(_numPhysicalVecPredRegs),
      numPhysicalMatRegs(_numPhysicalMatRegs),
      numPhysicalCCRegs(_numPhysicalCCRegs),
      totalNumRegs(_numPhysicalIntRegs + _numPhysicalFloatRegs +
                   _numPhysicalVecRegs + numPhysicalVecElemRegs +
                   _numPhysicalVecPredRegs + _numPhysicalMatRegs +
                   _numPhysicalCCRegs +
                   reg_classes.at(MiscRegClass)->numRegs())
{
    fatal_if(totalNumRegs >= Unbound, "Physical version index overflow");
    versions.reserve(totalNumRegs + 1);
    auto append = [&](RegClassType cls, unsigned count) {
        fatal_if(count > std::numeric_limits<RegIndex>::max(),
                 "Physical register class index overflow");
        for (unsigned i = 0; i < count; ++i)
            versions.emplace_back(*reg_classes.at(cls), i, versions.size());
    };
    append(IntRegClass, numPhysicalIntRegs);
    append(FloatRegClass, numPhysicalFloatRegs);
    append(VecRegClass, numPhysicalVecRegs);
    append(VecElemClass, numPhysicalVecElemRegs);
    append(VecPredRegClass, numPhysicalVecPredRegs);
    append(MatRegClass, numPhysicalMatRegs);
    append(CCRegClass, numPhysicalCCRegs);
    miscBase = versions.size();
    append(MiscRegClass, reg_classes.at(MiscRegClass)->numRegs());
    assert(versions.size() == totalNumRegs);
    // Invalid operands are bound but never renamed or scored.
    versions.emplace_back(invalidRegClass, RegIndex(-1), totalNumRegs);
}

std::string
PhysRegFile::name() const
{
    return cpu->name() + ".regfile";
}

void
PhysRegFile::initFreeList(UnifiedFreeList *freeList)
{
    freeList->addRegs(versions.begin(), versions.begin() + miscBase);
}

} // namespace o3
} // namespace gem5
