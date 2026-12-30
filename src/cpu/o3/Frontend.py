# SPDX-License-Identifier: BSD-3-Clause
from m5.params import *
from m5.SimObject import SimObject


class InstructionBytes(SimObject):
    type = "InstructionBytes"
    cxx_class = "gem5::o3::InstructionBytes"
    cxx_header = "cpu/o3/frontend.hh"
    bufferBytes = Param.Unsigned(64, "Bytes in each resident refill block")
    residentBlocks = Param.Unsigned(4, "Bounded resident instruction refill blocks")
    requestDepth = Param.Unsigned(2, "Maximum demand plus predicted refill requests")
    sequentialDepth = Param.Unsigned(
        0, "Fall-through FTQ entries examined before a taken target (0: all)"
    )
    tagLookupOverlap = Param.Unsigned(
        0, "Instruction translation cycles overlapped by initial tag service"
    )
    bytesPerCycle = Param.Unsigned(32, "One aligned byte-service block")


class InstructionDeliveryQueue(SimObject):
    type = "InstructionDeliveryQueue"
    cxx_class = "gem5::o3::InstructionDeliveryQueue"
    cxx_header = "cpu/o3/frontend.hh"
    capacity = Param.Unsigned(144, "Queued plus sent but unaccepted IDQ units")


class MiteService(SimObject):
    type = "MiteService"
    cxx_class = "gem5::o3::MiteService"
    cxx_header = "cpu/o3/frontend.hh"
    decoders = Param.Unsigned(6, "MITE decode positions per cycle, counting a fused pair once")
    uopsPerCycle = Param.Unsigned(6, "Frontend unit delivery budget")
    latency = Param.Cycles(1, "Service completion latency")
    lcpCycles = Param.Cycles(3, "Delay for a length-changing prefix")


class MicrocodeService(SimObject):
    type = "MicrocodeService"
    cxx_class = "gem5::o3::MicrocodeService"
    cxx_header = "cpu/o3/frontend.hh"
    uopsPerCycle = Param.Unsigned(4, "Frontend unit delivery budget")
    latency = Param.Cycles(1, "Service completion latency")


class DsbTemplates(SimObject):
    type = "DsbTemplates"
    cxx_class = "gem5::o3::DsbTemplates"
    cxx_header = "cpu/o3/frontend.hh"
    uopsPerCycle = Param.Unsigned(8, "Frontend unit delivery budget")
    latency = Param.Cycles(1, "Service completion latency")
    numSets = Param.Unsigned(64, "Decoded-template tag sets (64-byte lines)")
    associativity = Param.Unsigned(8, "Distinct code lines per tag set")
    slotsPerEntry = Param.Unsigned(8, "Maximum decoded slots per entry")
    maxRegionEntries = Param.Unsigned(
        5, "Maximum entries along a contiguous path within a code line"
    )
    adjacentDelivery = Param.Bool(
        False, "Allow a ready sequential successor region in one DSB delivery"
    )


class FrontendCoordinator(SimObject):
    type = "FrontendCoordinator"
    cxx_class = "gem5::o3::FrontendCoordinator"
    cxx_header = "cpu/o3/frontend.hh"
    miteRedirectCycles = Param.Cycles(
        0, "Earliest legacy decode output after a speculative clear"
    )
    dsbRedirectCycles = Param.Cycles(
        0, "Earliest decoded-template output after a speculative clear"
    )
    dsbToMiteCycles = Param.Cycles(
        2, "Unavailable delivery cycles on a DSB to MITE transition"
    )
    instructionBytes = Param.InstructionBytes(InstructionBytes(), "Byte service")
    mite = Param.MiteService(MiteService(), "Legacy decode service")
    dsb = Param.DsbTemplates(DsbTemplates(), "Decoded template service")
    ms = Param.MicrocodeService(MicrocodeService(), "Microcode operation service")
    idq = Param.InstructionDeliveryQueue(InstructionDeliveryQueue(), "Ordered IDQ")
