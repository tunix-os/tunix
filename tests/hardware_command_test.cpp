// Use the actual command implementation with deterministic multi-page providers.
#include "../userspace/tools/hardware.cpp"
#include <cassert>

extern "C" int tunix_hardware_query(struct tunix_hardware_query* q) {
    assert(q->version == 1 && q->bytes == sizeof(*q));
    assert(q->cursor <= 2);
    q->generation = 1;
    q->status = TU_HARDWARE_COMPLETE;
    q->total = 2;
    q->count = q->cursor < 2 ? 1 : 0;
    if (!q->count)
        return 0;
    const unsigned id = q->cursor++;
    memset(&q->records, 0, sizeof(q->records));
    if (q->kind == TU_HARDWARE_CPU) {
        auto& r = q->records.cpus[0];
        r.cpu = id;
        r.apic = id * 2;
        r.siblings = 1ull << id;
        r.llc_cpus = 3;
        strcpy(r.vendor, "bad\"\\\n");
        r.enabled = TU_ENABLED_CET;
    } else {
        auto& r = q->records.pci[0];
        r.identity = id + 1;
        r.segment = id;
        r.bus = 4;
        r.slot = 5;
        r.function = 1;
        r.vendor = 0x1234;
        r.device = 0xabcd;
        r.class_revision = 0x01060102;
    }
    return 0;
}

int main(int argc, char** argv) {
    return hardware_main(argc, argv, strstr(argv[0], "cpu") != nullptr);
}
