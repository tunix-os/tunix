#pragma once

namespace kernel::keyboard {
// Called by the BSP bootstrap process after clocks/scheduler/IRQ tests. Absence
// or command failure leaves a diagnostic and a masked source, not a boot hang.
bool initialize();
}
