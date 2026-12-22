// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

namespace kernel::user {
/** Foreground-job generation and selected physical VT revision. */
struct SeatEpoch {
    uint64_t foreground = 0;
    uint64_t selection = 0;
    bool operator==(const SeatEpoch&) const = default;
};

/** One outstanding physical-seat invitation per process. The process image
 * lock serializes issuance and redemption. A fresh process starts empty.
 * Serial numbers distinguish successive invitations within the same image. */
struct SeatOffer {
    uint64_t serial = 0, image = 0;
    SeatEpoch terminal_generation{};
    uint64_t supervisor = 0, admitted_image = 0;

    bool issue(uint64_t epoch, SeatEpoch foreground) {
        if (serial == UINT64_MAX)
            return false;
        ++serial;
        supervisor = admitted_image = 0;
        image = epoch;
        terminal_generation = foreground;
        return true;
    }

    bool redeem(uint64_t epoch, SeatEpoch foreground, uint64_t ticket, uint64_t controller) {
        if (!image || image != epoch || terminal_generation != foreground || serial != ticket)
            return false;
        supervisor = controller;
        admitted_image = image;
        image = 0;
        return true;
    }
};
}
