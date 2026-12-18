// Copyright (c) 2026 The gem5 contributors
// SPDX-License-Identifier: BSD-3-Clause

#ifndef __MEM_RUBY_NETWORK_GARNET_SWITCH_REQUEST_HH__
#define __MEM_RUBY_NETWORK_GARNET_SWITCH_REQUEST_HH__

namespace gem5::ruby::garnet
{

// Inputs visit each output in increasing port order. The first request
// wins unless the round-robin scan starts later. In that case the first
// request at or beyond the cursor preempts the wraparound candidate.
struct SwitchRequest
{
    int inport = -1;
    int invc = -1;

    void
    consider(int port, int vc, int first)
    {
        if (inport < 0 || (inport < first && port >= first)) {
            inport = port;
            invc = vc;
        }
    }
};

} // namespace gem5::ruby::garnet

#endif
