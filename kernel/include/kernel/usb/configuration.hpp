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
    uint8_t endpoint_count = 0;
    uint16_t report_bytes = 0;
    EndpointDescription endpoints[16]{};
};

struct Configuration {
    static constexpr unsigned max_alternates = 32;
    uint8_t value = 0, interfaces = 0, alternate_count = 0;
    AlternateDescription alternates[max_alternates]{};
};

// Validate the complete configuration before publishing any interface. Unknown
// class descriptors remain opaque; parsing never authorizes a class driver.
bool configuration(const uint8_t*, size_t, Configuration&);
}
