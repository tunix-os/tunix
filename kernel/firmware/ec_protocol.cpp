// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/acpi_ec.hpp>

namespace kernel::acpi {
namespace {
constexpr uint8_t obf = 1, ibf = 2;
constexpr uint64_t timeout = 100000000; // Entire transaction, not each handshake.

struct Transaction {
    EcTransport io;
    uint64_t begin;

    bool start() {
        uint8_t status;
        return wait(ibf, false) && io.read(io.context, true, status) && !(status & obf);
    }

    bool wait(uint8_t mask, bool set) {
        for (;;) {
            const auto now = io.now(io.context);
            uint8_t status;
            if (now < begin || now - begin >= timeout || !io.read(io.context, true, status)) {
                return false;
            }
            if (bool(status & mask) == set) {
                return true;
            }
            io.wait(io.context);
        }
    }

    bool put(bool command, uint8_t value) {
        if (!wait(ibf, false) || !io.write(io.context, command, value)) {
            return false;
        }
        io.wait(io.context);
        return true;
    }

    bool get(uint8_t& value) {
        return wait(obf, true) && io.read(io.context, false, value);
    }
};

bool valid(EcTransport io) {
    return io.read && io.write && io.now && io.wait;
}
}

bool EcProtocol::transfer(EcTransport io, uint64_t address, unsigned bytes, bool write,
                          uint64_t& value) {
    if (failed_ || !valid(io) || !bytes || bytes > 8 || address >= 256 || bytes > 256 - address) {
        return false;
    }
    Transaction transaction{io, io.now(io.context)};
    if (!transaction.start()) {
        failed_ = true;
        return false;
    }
    uint64_t result = 0;
    for (unsigned i = 0; i < bytes; ++i) {
        uint8_t byte = value >> (8 * i);
        if (!transaction.put(true, write ? 0x81 : 0x80) || !transaction.put(false, address + i) ||
            !(write ? transaction.put(false, byte) : transaction.get(byte)) ||
            !transaction.wait(ibf, false)) {
            failed_ = true;
            return false;
        }
        result |= uint64_t(byte) << (8 * i);
    }
    if (!write) {
        value = result;
    }
    return true;
}

bool EcProtocol::query(EcTransport io, uint8_t& value) {
    if (failed_ || !valid(io)) {
        return false;
    }
    Transaction transaction{io, io.now(io.context)};
    if (!transaction.start() || !transaction.put(true, 0x84) || !transaction.get(value)) {
        failed_ = true;
        return false;
    }
    return true;
}
}
