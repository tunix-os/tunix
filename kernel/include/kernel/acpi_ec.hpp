// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::acpi {
// Serialized by the caller. Transport callbacks must report failed accesses;
// wait() yields ordinary thread context and now() is a monotonic nanosecond clock.
// An incomplete transaction loses framing: retain the controller and reject
// further commands until a separately qualified reset, rather than guessing.
struct EcTransport {
    void* context;
    bool (*read)(void*, bool status, uint8_t&);
    bool (*write)(void*, bool command, uint8_t);
    uint64_t (*now)(void*);
    void (*wait)(void*);
};

class EcProtocol {
public:
    bool transfer(EcTransport, uint64_t address, unsigned bytes, bool write, uint64_t&);
    bool query(EcTransport, uint8_t&);

    bool healthy() const {
        return !failed_;
    }

private:
    bool failed_ = false;
};

bool initialize_early_ec();
bool initialize_namespace_ec();
}
