// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <unordered_map>

#include "base/types.hh"

namespace gem5::ruby
{

class RubySystem;

// Tag evidence for firstReads. A private owner may hold newer data.
bool snapshotSprHome(RubySystem &ruby, std::unordered_map<Addr, uint8_t> &tags);

} // namespace gem5::ruby
