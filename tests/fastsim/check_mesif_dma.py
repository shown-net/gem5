"""Check partial DMA writes and owner recalls on the SPR MESIF hierarchy.

Each MemTest checks a separate byte of the same lines. The two private
ports mix timing and functional accesses. The DMA port uses timing only.
"""

from pathlib import Path
from types import SimpleNamespace

import m5
import yaml
from m5.objects import MemTest

from gem5.components.boards.test_board import TestBoard
from gem5.components.processors.abstract_generator import AbstractGenerator
from gem5.components.processors.abstract_generator_core import AbstractGeneratorCore
from gem5.components.spr import make_cache, ruby_memory


def tester(interval, functional):
    return MemTest(
        size=2048,
        interval=interval,
        percent_reads=50,
        percent_uncacheable=0,
        percent_functional=functional,
        suppress_func_errors=False,
    )


class PrivatePort(AbstractGeneratorCore):
    def __init__(self, interval):
        super().__init__()
        self.tester = tester(interval, 15)

    def connect_dcache(self, port):
        self.tester.port = port

    def requires_send_evicts(self):
        return False


class Sources(AbstractGenerator):
    def start_traffic(self):
        # MemTest schedules its own first access.
        pass


class DmaBoard(TestBoard):
    def _setup_board(self):
        self.dma = tester(100, 0)
        self.dma.max_loads = 1024
        # Exercise a byte-addressed ACK even if this tester is assigned
        # ID zero. MemTest adds each tester's ID to both base addresses.
        self.dma.base_addr_1 = 0x100008
        self.dma.base_addr_2 = 0x400008

    def has_dma_ports(self):
        return True

    def get_dma_ports(self):
        return [self.dma.port]


config = Path(__file__).resolve().parents[2] / "configs/spr/microarchitecture.yaml"
values = yaml.safe_load(config.read_text())
values["system"]["uncore_clock"] = "2.5GHz"
values["cache"].update(l3_size="33280KiB", l3_assoc=5)
params = SimpleNamespace(mem_size="2GiB", **values["system"])
sources = Sources([PrivatePort(24), PrivatePort(25)])
sources.clk_domain.clock = "2.6GHz"
board = DmaBoard(
    clk_freq="2.6GHz",
    generator=sources,
    memory=ruby_memory(params, values["memory"]),
    cache_hierarchy=make_cache(values),
)
root = board._pre_instantiate()
m5.instantiate()
board._post_instantiate()
event = m5.simulate(1_000_000_000)
assert "maximum number of loads reached" in event.getCause(), event.getCause()
print(f"DMA and private ports verified at tick {m5.curTick()}")
