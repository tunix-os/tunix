#pragma once

namespace kernel::user::shared_limits {
// Backing bytes remain capped at 64 MiB globally and 16 MiB per real UID.
// Ordinary callers retain 16 objects/UID. The signed network profile needs
// queue objects, initial packet banks and worker events across live/replacing
// instances. Extra packet banks draw on the remaining object and byte budgets.
constexpr unsigned system_objects = 1024;
constexpr unsigned ordinary_objects = 16;
constexpr unsigned network_objects = 512;
}
