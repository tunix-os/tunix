#pragma once
#include <kernel/pci.hpp>

namespace kernel::device {
// Read-only state capture used to qualify the reviewed physical provider.
void survey_n100_controller(const pci::Function&, pci::Config);
}
