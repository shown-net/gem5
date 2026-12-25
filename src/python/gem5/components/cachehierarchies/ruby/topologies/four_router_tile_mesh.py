"""Tiled Garnet mesh with four routers in each tile."""
from m5.objects import (
    GarnetNetwork, GarnetRouter, GarnetNetworkInterface,
    GarnetExtLink, GarnetIntLink, NetworkBridge,
)


class FourRouterTileMesh(GarnetNetwork):
    def __init__(self, ruby_system, parameters):
        super().__init__()
        self.ruby_system = ruby_system
        self.clk_domain = ruby_system.clk_domain
        self.number_of_virtual_networks = ruby_system.number_of_virtual_networks
        self.protocol_vnets = 3
        self._network_parameters = dict(parameters)
        self._tile_rows = int(parameters["tile_rows"])
        self._tile_cols = int(parameters["tile_columns"])
        self._router_rows = int(parameters["routers_per_tile_column"])
        self._router_cols = int(parameters["routers_per_tile_row"])
        if self._router_rows != 2 or self._router_cols != 2:
            raise ValueError("each tile requires a 2 x 2 router array")
        self._rows = self._tile_rows * self._router_rows
        self._cols = self._tile_cols * self._router_cols
        self.num_rows = self._rows
        for name in ("ni_flit_size", "vcs_per_vnet", "buffers_per_data_vc",
                     "buffers_per_ctrl_vc", "routing_algorithm"):
            setattr(self, name, parameters[name])
        self.enable_fault_model = False

    def _router_for_stop(self, stop):
        area = self._router_rows * self._router_cols
        tile, local = divmod(int(stop), area)
        if stop < 0 or tile >= self._tile_rows * self._tile_cols:
            raise ValueError("mesh stop outside the selected tile geometry")
        row = (tile // self._tile_cols) * self._router_rows + local // self._router_cols
        col = (tile % self._tile_cols) * self._router_cols + local % self._router_cols
        return row * self._cols + col

    def _imc_stops(self):
        if self._network_parameters["imc_stops"]:
            return list(self._network_parameters["imc_stops"])
        # Preserve the four left/right edge attachment coordinates used by
        # the earlier grid while numbering stops within each 2 x 2 tile.
        def stop_at(row, col):
            tile = (row // self._router_rows) * self._tile_cols + col // self._router_cols
            local = (row % self._router_rows) * self._router_cols + col % self._router_cols
            return tile * self._router_rows * self._router_cols + local
        rows = (self._router_rows - 1, self._rows - self._router_rows)
        return [stop_at(row, col) for row in rows for col in (0, self._cols - 1)]

    def _bridge(self, link, direction, clock):
        return NetworkBridge(link=link, vtype=direction,
                             width=self.ni_flit_size,
                             cdc_latency=self._network_parameters["cdc_latency"],
                             clk_domain=clock)

    def _external_link(self, index, controller, stop, vnets):
        endpoint = controller.clk_domain
        crossing = endpoint is not self.clk_domain
        link = GarnetExtLink(
            link_id=index,
            ext_node=controller,
            int_node=self.routers[self._router_for_stop(stop)],
            latency=self._network_parameters["link_latency"],
            width=self.ni_flit_size,
            supported_vnets=vnets,
            ext_cdc=crossing,
        )
        for channel in (*link.network_links, *link.credit_links):
            channel.clk_domain = self.clk_domain
        # Only the endpoint can cross clocks, even at zero CDC delay.
        if crossing:
            link.ext_net_bridge = [
                self._bridge(link.network_links[0], "OBJECT_LINK", endpoint),
                self._bridge(link.network_links[1], "LINK_OBJECT", endpoint),
            ]
            link.ext_cred_bridge = [
                self._bridge(link.credit_links[0], "LINK_OBJECT", endpoint),
                self._bridge(link.credit_links[1], "OBJECT_LINK", endpoint),
            ]
        return link

    def connectControllers(self, private_groups, homes, directories, dma, *, channels):
        core_count = len(private_groups[0])
        if any(len(group) != core_count for group in private_groups):
            raise ValueError("private controller groups must cover the same cores")
        controllers = [ctrl for group in private_groups for ctrl in group]
        controllers += list(homes) + list(directories) + list(dma)
        active = [i for i in range(self._rows * self._cols)
                  if int(self._network_parameters["cha_mask"]) & (1 << i)]
        if len(active) != len(homes):
            raise ValueError("CHA mask and LLC bank count disagree")
        core_stops = list(self._network_parameters["core_stops"])
        if not core_stops:
            # CPU0 is housekeeping, CPU1 is the first business core. This
            # seed is a candidate mapping, not a recovered APIC/CHA map.
            core_stops = ([active[1], active[0]] + active[2:])[:core_count]
        if len(core_stops) != core_count:
            raise ValueError("one explicit physical stop is required per guest core")
        imcs = self._imc_stops()
        if len(imcs) != 4 or channels % 4:
            raise ValueError("four IMC endpoints must divide the subchannels evenly")
        stops = core_stops * len(private_groups) + active
        stops += [imcs[((i % channels) * 4) // channels]
                  for i in range(len(directories))]
        stops += [imcs[0]] * len(dma)
        for controller in dma:
            controller.clk_domain = self.clk_domain
        self.routers = [GarnetRouter(router_id=i,
                                    latency=self._network_parameters["router_latency"],
                                    clk_domain=self.clk_domain)
                        for i in range(self._rows * self._cols)]
        ext = []
        interfaces = []
        # One NI per controller, with independent injection, hops and
        # credit returns for control and cache-line traffic.
        planes = ([0, 1, 2], [3, 4, 5])
        for index, (controller, stop) in enumerate(zip(controllers, stops)):
            interfaces.append(GarnetNetworkInterface(
                id=index, clk_domain=controller.clk_domain))
            for vnets in planes:
                ext.append(self._external_link(len(ext), controller, stop, vnets))
        self.ext_links = ext
        self.netifs = interfaces
        links = []
        directions = ((0, 1, "East", "West", 1),
                      (0, -1, "West", "East", 1),
                      (1, 0, "North", "South", 2),
                      (-1, 0, "South", "North", 2))
        for row in range(self._rows):
            for col in range(self._cols):
                for dr, dc, outport, inport, weight in directions:
                    target_row, target_col = row + dr, col + dc
                    if not (0 <= target_row < self._rows and 0 <= target_col < self._cols):
                        continue
                    cross_tile = (row // self._router_rows != target_row // self._router_rows or
                                  col // self._router_cols != target_col // self._router_cols)
                    delay = "inter_tile_latency" if cross_tile else "link_latency"
                    src = row * self._cols + col
                    dst = target_row * self._cols + target_col
                    for vnets in planes:
                        link = GarnetIntLink(
                            link_id=len(ext) + len(links),
                            src_node=self.routers[src],
                            dst_node=self.routers[dst],
                            src_outport=outport,
                            dst_inport=inport,
                            weight=weight,
                            latency=self._network_parameters[delay],
                            width=self.ni_flit_size,
                            supported_vnets=vnets,
                        )
                        link.network_link.clk_domain = self.clk_domain
                        link.credit_link.clk_domain = self.clk_domain
                        links.append(link)
        self.int_links = links

    def setup_buffers(self):
        # Garnet buffers are owned by VCs; there are no SimpleNetwork link
        # MessageBuffers or a second packet-level buffering implementation.
        pass
