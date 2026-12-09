// SPDX-License-Identifier: BSD-3-Clause
#pragma once

#include <cstdio>
#include <string>

namespace fastsim::fst::capture {

// A single online payload per output directory. The capture launcher seals it
// after the common-end sidecars and replay plans have been validated.
void enable(const std::string& directory, unsigned core, bool mirror);
FILE* open(const std::string& path);
void finish(const std::string& directory, unsigned core);

} // namespace fastsim::fst::capture
