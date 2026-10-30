#include <initializer_list>
#include <kernel/ps2_keys.hpp>
#include <cassert>
#include <cstdio>
using kernel::keyboard::KeyState;
int main() {
    KeyState state;uint8_t bytes[8];
    assert(state.feed(0x1c));state.report(bytes);assert(bytes[2]==4);
    assert(!state.feed(0x1c)); // Hardware typematic is not an extra press.
    assert(state.feed(0x12));state.report(bytes);assert(bytes[0]==2);
    assert(!state.feed(0xf0)&&state.feed(0x1c));state.report(bytes);assert(bytes[2]==0);
    assert(!state.feed(0xe0)&&state.feed(0x75));state.report(bytes);assert(bytes[2]==82);
    assert(!state.feed(0xe0)&&!state.feed(0xf0)&&state.feed(0x75));
    state.reset();
    for (auto code : {0x1c,0x32,0x21,0x23,0x24,0x2b,0x34}) assert(state.feed(code));
    state.report(bytes);for(unsigned i=2;i<8;++i) assert(bytes[i]==1);
    assert(!state.feed(0xf0)&&state.feed(0x34));state.report(bytes);assert(bytes[2]==4&&bytes[7]==9);
    state.reset();for(unsigned n=0;n<256;++n) state.feed(n);state.report(bytes);
    puts("PASS: PS/2 normalized key transitions, modifiers, release, typematic suppression and rollover");
}
