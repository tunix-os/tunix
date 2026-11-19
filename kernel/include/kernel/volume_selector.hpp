#pragma once
#include <kernel/block_device.hpp>

namespace kernel::storage {
/// A probe result describes a specific table generation. Recheck it under
/// Administration before granting raw I/O or publishing a filesystem.
struct Volume {
    const block::Device* device = nullptr;
    unsigned partition = 0;
    uint64_t generation = 0; ///< Captured inside media admission; slot names cannot retarget.

    unsigned disk = 0;
    uint64_t first = 0, sectors = 0;
    bool gpt = false;

    bool same(const Volume& b) const {
        return device == b.device && partition == b.partition && generation == b.generation;
    }
};

void volume_name(char* out, unsigned disk, unsigned partition);
long resolve_volume(const char* source, Volume& result, const Volume* scope = nullptr);
}
