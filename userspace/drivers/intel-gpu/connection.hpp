// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

namespace tunix::intel_display {

/** Debounce DDC failures for a previously discovered sink. Firmware-only
 * outputs start usable and remain so until the driver has a real identity
 * to reprobe. The caller serializes changes with timing publication. */
class SinkPresence {
    bool connected_ = true;
    bool missed_{};

public:
    bool connected() const {
        return connected_;
    }

    bool missing(bool identified) {
        if (!identified || !connected_)
            return false;
        if (!missed_) {
            missed_ = true;
            return false;
        }
        connected_ = false;
        return true;
    }

    bool found() {
        missed_ = false;
        const bool changed = !connected_;
        connected_ = true;
        return changed;
    }

    void detach() {
        missed_ = false;
        connected_ = false;
    }
};

}
