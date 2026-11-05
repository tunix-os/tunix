#pragma once

namespace kernel::user::shared_limits {
// Backing bytes remain capped at 64 MiB globally and 16 MiB per real UID.
// Ordinary callers retain 16 objects/UID. The signed network profile needs
// bounded per-queue backing and worker events, including replacement headroom:
// two NICs x 16 groups x (4 queue + 2 data objects), plus up to 17 events.
// Two retained/live network incarnations fit below the 512-object UID ceiling.
constexpr unsigned system_objects = 1024;
constexpr unsigned ordinary_objects = 16;
constexpr unsigned network_objects = 512;
}
