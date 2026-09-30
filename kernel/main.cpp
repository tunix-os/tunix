#include <kernel/console.hpp>
#include <stdint.h>

extern "C" [[noreturn]] void kernel_main(uint32_t magic, uintptr_t boot_info) {
    kernel::console::initialize();
    if (magic != 0x36d76289 || boot_info == 0) {
        kernel::console::write("tunix: invalid Multiboot2 handoff\n");
    } else {
        kernel::console::write("Hello world from tunix (x86_64 kernel)!\n");
    }
    // TODO: parse boot information, initialize memory and interrupts.
    for (;;) {
        asm volatile("cli; hlt");
    }
}
