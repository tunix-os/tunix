#include <kernel/usb/xhci_protocol.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;

struct Model {
    uint32_t words[256]{};

    Model() {
        words[8] = 0x02000402;
        words[9] = 0x20425355;
        words[10] = 0x0405;
        words[12] = 0x03000002;
        words[13] = 0x20425355;
        words[14] = 0x0401;
    }

    device::ControllerReader io() {
        return {this, sizeof(words), [](void* p, uint32_t at, uint32_t& value) {
                    assert(at < sizeof(words) && !(at & 3));
                    value = static_cast<Model*>(p)->words[at / 4];
                    return true;
                }};
    }
};

int main() {
    usb::xhci::Capability c;
    c.ports = 8;
    c.extended = 0x20;
    usb::xhci::Protocols p;
    Model m;
    assert(protocols(m.io(), c, p));
    for (unsigned i = 0; i < 8; ++i)
        assert(p.ports[i].major == (i < 4 ? 3 : 2));
    m.words[14] = 0x0402; // Overlapping ownership.
    assert(!protocols(m.io(), c, p) && !p.ports[0].major);
    m.words[14] = 0x0301; // Missing port.
    assert(!protocols(m.io(), c, p));
    m.words[14] = 0x0401;
    m.words[8] = 0x02000302; // Next overlaps the mandatory slot-type dword.
    assert(!protocols(m.io(), c, p));
    m.words[8] = 0x02000402;
    m.words[10] |= 1u << 28; // PSI overlaps next capability.
    assert(!protocols(m.io(), c, p));
    m.words[10] &= ~(1u << 28);
    auto short_io = m.io();
    short_io.bytes = 0x3c;
    assert(!protocols(short_io, c, p));
    m.words[12] = 0x030001fe; // Unknown capability followed by truncated chain.
    assert(!protocols(m.io(), c, p));
    puts("PASS: xHCI protocol port ownership, chain extents and incomplete publication");
}
