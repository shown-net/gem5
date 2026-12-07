# Copyright 2021 Google, Inc.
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

from m5.objects.InstDecoder import InstDecoder
from m5.SimObject import SimObject
from m5.params import Param, VectorParam


class X86InstructionAction(SimObject):
    type = "X86InstructionAction"
    cxx_class = "gem5::X86ISA::InstructionAction"
    cxx_header = "arch/x86/instruction_action.hh"
    form = Param.String("XED instruction form")
    action = Param.String("Functional micro-operation mnemonic")
    operandBytes = Param.Unsigned(0, "Effective operand width, zero for all")
    ports = VectorParam.Unsigned("Candidate issue ports")
    unit = Param.Unsigned("Execution unit index")
    shared = Param.Bool(False, "All connected ports feed the same unit")
    nativeService = Param.Bool(False, "Route to the existing FU or LSQ service")
    interval = Param.Unsigned("Cycles between admissions")
    executionCycles = Param.Unsigned(1, "Minimum action computation time after grant")
    readAt = VectorParam.Unsigned([], "Source read stages")
    publishAt = VectorParam.Unsigned("Output publication cycles")
    edgeInputs = VectorParam.String([], "Input role of each latency edge")
    edgeOutputs = VectorParam.String([], "Output role of each latency edge")
    edgeLatencies = VectorParam.Unsigned([], "Latency of each operand edge")
    computations = VectorParam.String([], "Named computations in this grant")
    computationReadAt = VectorParam.Unsigned([], "Computation operand-read stages")
    computationPublishAt = VectorParam.Unsigned([], "Computation result stages")
    computationGrant = VectorParam.Unsigned([], "Grant index for each computation")
    grantPorts = VectorParam.Unsigned([], "Candidate port masks for named grants")
    grantUnits = VectorParam.Unsigned([], "Unit indices for named grants")
    grantShared = VectorParam.Bool([], "Whether each named grant uses a shared unit")
    grantIntervals = VectorParam.Unsigned([], "Named grant admission intervals")
    grantUops = VectorParam.Unsigned([], "Logical execution uop for each grant")


class X86Decoder(InstDecoder):
    type = "X86Decoder"
    cxx_class = "gem5::X86ISA::Decoder"
    cxx_header = "arch/x86/decoder.hh"
    actions = VectorParam.X86InstructionAction([], "Bound instruction timings")
