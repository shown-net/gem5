"""One DDR5 timing controller per physical subchannel, across RAM holes."""
from m5.objects import SimpleMemory
from m5.params import AddrRange
from .memory import ChanneledMemory
from .dram_interfaces.ddr5 import DDR5_4400_4x8


class DDR5SubchannelMemory(ChanneledMemory):
    def __init__(self, channels=16, interleaving=64, size="2GiB"):
        self._physical_ranges = []
        super().__init__(DDR5_4400_4x8, channels, interleaving, size=size)
        if (self._num_channels, self._intlv_size) != (16, 64):
            raise ValueError("8457C requires 16 subchannels and 64 B lines")

    @staticmethod
    def _selector(channel):
        # RPQ destination = 2 * iMC unit + PCH. Two output bits depend
        # on PA[8]. Eliminate it from bit 2 in both mask and match so
        # AddrRange can remove distinct pivots for a dense local address.
        pch = 1 << 6
        unit0 = (1 << 8) | (1 << 14) | (1 << 22)
        unit1 = (1 << 8) | (1 << 11) | (1 << 17) | (1 << 25)
        unit2 = (1 << 9) | (1 << 12) | (1 << 18) | (1 << 26)
        return dict(
            masks=[pch, unit0, unit1 ^ unit0, unit2],
            intlvMatch=channel ^ ((channel & 2) << 1),
        )

    def set_memory_range(self, ranges):
        ranges = sorted(ranges, key=lambda r: int(r.start))
        if not ranges or sum(r.size() for r in ranges) != self._size:
            raise ValueError("RAM ranges must cover the configured capacity")
        # The highest removed address bit is PA[11].
        if any(r.intlvBits or int(r.start) % 4096 or r.size() % 4096
               for r in ranges):
            raise ValueError("8457C RAM ranges must span whole 4 KiB pages")
        if any(int(a.end) >= int(b.start) for a, b in zip(ranges, ranges[1:])):
            raise ValueError("RAM ranges overlap")
        self._physical_ranges = ranges
        for channel, controller in enumerate(self.mem_ctrl):
            controller.ddr5_pch = channel & 1
            if channel & 1:
                controller.ddr5_first = self.mem_ctrl[channel - 1]
            selector = self._selector(channel)
            parts = [
                AddrRange(start=r.start, size=r.size(), **selector)
                for r in ranges
            ]
            controller.dram.range = parts[0]
            controller.dram.channel_ranges = parts
            # Data backings expose the real physical ranges to KVM and system
            # functional access. They have no connected timing ports: all
            # requests share this controller's queues and DRAM bank state.
            controller.range_backings = [SimpleMemory(range=r) for r in parts[1:]]

    def get_mem_ports(self):
        return [(part, controller.port) for index in range(len(self._physical_ranges))
                for controller in self.mem_ctrl
                for part in [list(controller.dram.channel_ranges)[index]]]

    def get_uninterleaved_range(self):
        return list(self._physical_ranges)
