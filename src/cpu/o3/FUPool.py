# Copyright (c) 2017, 2024-2025 Arm Limited
# All rights reserved
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Copyright (c) 2006-2007 The Regents of The University of Michigan
# All rights reserved.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

from m5.objects.FuncUnit import *
from m5.objects.FuncUnitConfig import *
from m5.params import *
from m5.SimObject import SimObject


class InstructionService(SimObject):
    type = "InstructionService"
    cxx_class = "gem5::o3::InstructionService"
    cxx_header = "cpu/o3/fu_pool.hh"
    service = Param.String("Service named by the ISA")
    ports = VectorParam.Unsigned("Connected execution ports")
    latency = Param.Cycles("Result latency from grant")
    interval = Param.Cycles(1, "Minimum admission interval per port")
    pipelined = Param.Bool(True, "Release the port after grant")


class FUPool(SimObject):
    type = "FUPool"
    cxx_class = "gem5::o3::FUPool"
    cxx_header = "cpu/o3/fu_pool.hh"
    FUList = VectorParam.FUDesc("list of FU's for this pool")
    instructionServices = VectorParam.InstructionService(
        [], "Services bound to executable instruction actions"
    )
    instructionUnits = VectorParam.String([], "Configured instruction execution units")
    branchPorts = VectorParam.Unsigned([], "FU indices eligible for control operations")
    fpDiv64ActiveCycles = Param.Cycles(
        0, "Double FP divide arithmetic-active interval; zero uses result latency"
    )
    fpDiv32ActiveCycles = Param.Cycles(
        0, "Single FP divide arithmetic-active interval; zero uses result latency"
    )
    fpDiv64PowerOfTwoLatency = Param.Cycles(
        0, "Normal SSE double divide by a power of two; zero disables the timing candidate"
    )
    fpDiv64PowerOfTwoActiveCycles = Param.Cycles(
        0, "Arithmetic-active interval for the normal double power-of-two candidate"
    )
    fpSqrt64ActiveCycles = Param.Cycles(
        12, "Divider-active cycles for ordinary scalar SQRTSD"
    )
    fpSqrt64ShortLatency = Param.Cycles(
        13, "SQRTSD result latency for signed zero or a normal power of four, zero disables"
    )
    fpSqrt64ShortActiveCycles = Param.Cycles(
        7, "Divider-active cycles for the short scalar SQRTSD path"
    )
    fpSqrt64ShortPairInterval = Param.Unsigned(
        9, "Cycles for two consecutive short scalar SQRTSD admissions"
    )
    fpDiv64AssistLatency = Param.Cycles(
        0, "Masked legacy SSE double divide assist result delay; zero disables"
    )
    fpDiv64AssistInterval = Param.Cycles(
        0, "Shared divider admission interval for the masked double assist candidate"
    )
    fpDiv64AssistActiveCycles = Param.Cycles(
        0, "Admitted arithmetic activity for the masked double assist candidate"
    )


class DefaultFUPool(FUPool):
    FUList = [
        IntALU(),
        IntMultDiv(),
        FP_ALU(),
        FP_MultDiv(),
        ReadPort(),
        SIMD_Unit(),
        Matrix_Unit(),
        System_Unit(),
        PredALU(),
        WritePort(),
        RdWrPort(),
    ]
