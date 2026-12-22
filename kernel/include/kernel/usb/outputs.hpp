// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/reports.hpp>

namespace kernel::usb::runtime {
struct Output {
    Handle interface;
    OutputRoute route{}; ///< Stamped by the kernel from the live interface.
    uint64_t ticket = 0;
    uint16_t bytes = 0;
    uint8_t report_id = 0;
    const uint8_t* data = nullptr; ///< Borrowed from the running ticket's persistent Slot.
};

// Externally serialized copied request ledger. Retiring a consumer drops queued
// requests, but a running request retains its slot until the controller finishes.
class Outputs {
public:
    struct Slot {
        Output output;
        uint64_t owner = 0;
        long result = 0;

        enum { queued, running, done } state = queued;

        ObjectNode ticket_node, queue_node;
        Slot* retired_next = nullptr;
    };

    // The submitter supplies storage. Retired slots are returned to the caller
    // for destruction after releasing its IRQ lock.
    bool submit(uint64_t owner, Slot&, uint64_t& ticket);
    bool take(unsigned controller, Output&);
    bool complete(uint64_t ticket, long result, Slot*& retired);
    Slot* collect(uint64_t owner, uint64_t ticket, long& result);
    Slot* retire(uint64_t owner);
    void withdraw(Handle, long result);

private:
    ObjectIndex tickets_, queued_;
    uint64_t generation_ = 0;
};
}
