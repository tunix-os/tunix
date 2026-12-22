// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/usb/descriptor.hpp>

namespace kernel::usb {
struct EndpointDescription {
    uint8_t address = 0, attributes = 0, interval = 0;
    uint16_t packet = 0;
    uint8_t companion = 0; ///< SuperSpeed bMaxBurst plus one; zero when absent.
};

struct AlternateDescription {
    uint8_t number = 0, alternate = 0, device_class = 0, subclass = 0, protocol = 0;
    bool initial = false; ///< Effective setting after SET_CONFIGURATION.
    uint8_t endpoint_count = 0;
    uint16_t report_bytes = 0;
    EndpointDescription* endpoints = nullptr; ///< Slice owned by the configuration snapshot.

    const EndpointDescription* find_endpoint(unsigned transfer_type, bool input) const {
        for (unsigned i = 0; i < endpoint_count; ++i) {
            const auto& ep = endpoints[i];
            if ((ep.attributes & 3) == transfer_type && bool(ep.address & 128) == input)
                return &ep;
        }
        return nullptr;
    }

    const EndpointDescription* interrupt_endpoint(bool input) const {
        return find_endpoint(3, input);
    }

    // Transparent SCSI over Bulk-Only Transport needs one pipe in each
    // direction. An additional endpoint has no bearing on those pipes.
    bool bulk_only_pipes(const EndpointDescription*& out, const EndpointDescription*& in) const {
        if (!initial || device_class != 8 || subclass != 6 || protocol != 0x50)
            return false;
        out = find_endpoint(2, false);
        in = find_endpoint(2, true);
        return out && in;
    }
};

struct Configuration {
    Configuration() = default;
    ~Configuration();
    Configuration(const Configuration&) = delete;
    Configuration& operator=(const Configuration&) = delete;

    uint8_t value = 0;
    unsigned interfaces = 0; ///< Distinct interface numbers in the descriptor stream.
    size_t alternate_count = 0;
    // Owned snapshot: class probes can reuse the controller's DMA staging page.
    AlternateDescription* alternates = nullptr;
};

// Validate the complete configuration before publishing any interface. Unknown
// class descriptors remain opaque; parsing never authorizes a class driver.
bool configuration(const uint8_t*, size_t, Configuration&);
}
