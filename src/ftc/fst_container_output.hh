// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdio>
#include <string>

namespace gem5::ftc::fst::capture {

// A single online payload per output directory. The capture launcher seals it
// after the functional members and Marker endpoints have been validated.
// Observation profiling keeps the producers and suppresses block output.
void enable(const std::string& directory, unsigned core, bool discard);
FILE* open(const std::string& path);
void finish(const std::string& directory, unsigned core);

} // namespace gem5::ftc::fst::capture
