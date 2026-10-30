#include <kernel/usb/configuration.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
using namespace kernel::usb;

std::vector<uint8_t> keyboard() {
    return {9, 2, 34,   0,    1, 1, 0, 128,  50, 9, 4, 0, 0,    1, 3, 1, 1,
            0, 9, 0x21, 0x11, 1, 0, 1, 0x22, 60, 0, 7, 5, 0x81, 3, 8, 0, 4};
}

int main() {
    Configuration out;
    auto b = keyboard();
    assert(configuration(b.data(), b.size(), out));
    assert(out.interfaces == 1 && out.alternate_count == 1);
    assert(out.alternates[0].report_bytes == 60 && out.alternates[0].endpoint_count == 1);
    assert(out.alternates[0].endpoints[0].address == 0x81);
    for (size_t size = 0; size < b.size(); ++size)
        assert(!configuration(b.data(), size, out) && !out.value);
    for (unsigned at : {0u, 1u, 2u, 4u, 5u, 7u, 9u, 13u, 18u, 23u, 25u, 27u, 29u, 30u, 31u}) {
        auto broken = b;
        broken[at] = 0;
        assert(!configuration(broken.data(), broken.size(), out));
    }
    auto duplicate = b;
    duplicate.insert(duplicate.end(), b.begin() + 9, b.end());
    duplicate[2] = duplicate.size();
    assert(!configuration(duplicate.data(), duplicate.size(), out));
    duplicate[4] = 2;
    duplicate[36] = 1; // Second interface has a distinct number but same endpoint.
    assert(!configuration(duplicate.data(), duplicate.size(), out));
    duplicate[54] = 0x82;
    assert(configuration(duplicate.data(), duplicate.size(), out) && out.interfaces == 2);
    auto alt = b;
    alt.insert(alt.end(), b.begin() + 9, b.end());
    alt[2] = alt.size();
    alt[37] = 1;
    assert(configuration(alt.data(), alt.size(), out) && out.alternate_count == 2);
    b[11] = 6; // Interface numbers need not be densely numbered.
    assert(configuration(b.data(), b.size(), out));
    b[12] = 1; // But every interface needs an alternate zero.
    assert(!configuration(b.data(), b.size(), out));
    auto iso = keyboard();
    iso[14] = 0xe0; // Unclaimed Bluetooth-style interface, no HID contract.
    iso[30] = 1; iso[31] = 0; // Zero-bandwidth alternate-zero isochronous EP.
    assert(configuration(iso.data(), iso.size(), out));
    iso[30] = 2; // Zero-sized bulk endpoint remains invalid.
    assert(!configuration(iso.data(), iso.size(), out));
    puts("PASS: USB complete configurations, HID bounds, alternate and endpoint ownership");
}
