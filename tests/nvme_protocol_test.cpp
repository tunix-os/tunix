#include <kernel/nvme_protocol.hpp>
#include <assert.h>
#include <string.h>
#include <stdio.h>
using namespace kernel;

static void put(uint8_t* p, uint64_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        p[i] = uint8_t(value >> (i * 8));
}

int main() {
    nvme::Capability limits;
    const uint64_t cap = 63 | (1ull << 37) | (3ull << 24);
    assert(nvme::capability(cap, 0x10400, 16384, limits));
    assert(limits.queue_entries == 64 && limits.doorbell_stride == 4);
    assert(limits.transition_ns == 2000000000ull);
    assert(nvme::capability(cap, 0x10400, 0x1010, limits) && limits.io_doorbell_pairs == 1);
    assert(!nvme::capability(cap, 0x10400, 0x100f, limits));
    assert(nvme::capability(cap | (3ull << 32), 0x10400, 0x1064, limits) &&
           limits.io_doorbell_pairs == 1);
    assert(!nvme::capability(cap | (1ull << 48), 0x10400, 16384, limits));
    assert(!nvme::capability(cap & ~(1ull << 37), 0x10400, 16384, limits));
    assert(!nvme::capability(cap | (15ull << 32), 0x10400, 16384, limits));
    uint8_t bytes[4096]{};
    memset(bytes + 4, ' ', 60);
    memcpy(bytes + 4, "SERIAL", 6);
    memcpy(bytes + 24, "MODEL\x1b", 6);
    bytes[512] = 0x66;
    bytes[513] = 0x44;
    bytes[77] = 1;
    bytes[525] = 1;
    put(bytes + 516, 17, 4);
    nvme::ControllerIdentity controller;
    assert(nvme::identify_controller(bytes, sizeof(bytes), controller));
    assert(!strcmp(controller.serial, "SERIAL") && !strcmp(controller.model, "MODEL?"));
    assert(controller.transfer_bytes == 8192 && controller.volatile_cache);
    for (unsigned mdts = 4; mdts <= 7; ++mdts) {
        bytes[77] = mdts;
        assert(nvme::identify_controller(bytes, sizeof(bytes), controller));
        assert(controller.transfer_bytes == (mdts < 6 ? 4096u << mdts : nvme::max_transfer));
    }
    bytes[77] = 255; // Saturation must not shift by untrusted input.
    assert(nvme::identify_controller(bytes, sizeof(bytes), controller));
    assert(controller.transfer_bytes == nvme::max_transfer);
    bytes[512] = 0x55;
    assert(!nvme::identify_controller(bytes, sizeof(bytes), controller));
    memset(bytes, 0, sizeof(bytes));
    put(bytes, 10000, 8);
    put(bytes + 8, 9000, 8);
    bytes[130] = 9;
    nvme::NamespaceIdentity ns;
    assert(nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    assert(ns.geometry.sector_bytes == 512 && ns.geometry.max_sectors == nvme::max_transfer / 512);
    bytes[130] = 12;
    bytes[99] = 1;
    assert(nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    assert(ns.geometry.sector_bytes == 4096 && !ns.geometry.writable);
    bytes[30] = 1;
    assert(!nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    bytes[30] = 0;
    bytes[128] = 8;
    assert(!nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    bytes[128] = 0;
    put(bytes, UINT64_MAX, 8);
    assert(!nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    memset(bytes, 0, sizeof(bytes));
    put(bytes, 3, 4);
    put(bytes + 4, 91, 4);
    uint32_t ids[16]{};
    size_t count = 7;
    assert(nvme::namespace_list(bytes, sizeof(bytes), 1, ids, 16, count));
    assert(count == 2 && ids[0] == 3 && ids[1] == 91);
    put(bytes + 12, 92, 4); // Nonzero ID after the terminating zero is malformed.
    assert(!nvme::namespace_list(bytes, sizeof(bytes), 1, ids, 16, count));
    assert(count == 2 && ids[1] == 91);
    put(bytes + 12, 0, 4);
    assert(!nvme::namespace_list(bytes, sizeof(bytes), 1, ids, 1, count));
    assert(!nvme::namespace_list(bytes, sizeof(bytes), 3, ids, 16, count));

    uint32_t full_page[nvme::namespace_ids_per_page]{};
    for (unsigned i = 0; i < nvme::namespace_ids_per_page; ++i)
        put(bytes + i * 4, 2 * (i + 1), 4);
    assert(nvme::namespace_list(bytes, sizeof(bytes), 0, full_page,
                                nvme::namespace_ids_per_page, count));
    assert(count == nvme::namespace_ids_per_page && full_page[count - 1] == 2048);
    put(bytes + sizeof(bytes) - 4, 2046, 4);
    full_page[0] = 91;
    assert(!nvme::namespace_list(bytes, sizeof(bytes), 0, full_page,
                                 nvme::namespace_ids_per_page, count));
    assert(count == nvme::namespace_ids_per_page && full_page[0] == 91);

    uint64_t pages[nvme::max_transfer / 4096];
    for (unsigned i = 0; i < nvme::max_transfer / 4096; ++i)
        pages[i] = 0x100000000ull + i * 8192;
    nvme::Prps data;
    assert(nvme::prps(pages, 1, 512, 0, data) && !data.second);
    assert(nvme::prps(pages, 2, 8192, 0, data) && data.second == pages[1]);
    assert(nvme::prps(pages, 64, nvme::max_transfer, 0x1000, data));
    assert(data.list[62] == pages[63] && !data.list[63]);
    assert(!nvme::prps(pages, 65, nvme::max_transfer + 4096, 0x1000, data));
    assert(nvme::prps(pages, 16, 65536, 0x1000, data));
    assert(data.second == 0x1000 && data.list[14] == pages[15] && !data.list[15]);
    assert(!nvme::prps(pages, 16, 65536, pages[7], data));
    assert(!nvme::prps(pages, 16, UINT32_MAX, 0x1000, data));
    nvme::Command cmd;
    block::Geometry geometry{1ull << 40, 512, 128, true, true};
    assert(nvme::encode_io(91, 0x1234, geometry,
                           {block::Operation::write, 0x123456789ull, 128, 65536}, data, cmd));
    assert(cmd.words[0] == 0x12340001 && cmd.words[1] == 91);
    assert(cmd.words[6] == 0 && cmd.words[7] == 1 && cmd.words[8] == 0x1000);
    assert(cmd.words[10] == 0x23456789 && cmd.words[11] == 1 && cmd.words[12] == 127);
    assert(!nvme::encode_io(UINT32_MAX, 1, geometry, {block::Operation::flush, 0, 0, 0}, {}, cmd));
    assert(nvme::encode_io(91, 1, geometry, {block::Operation::flush, 0, 0, 0}, {}, cmd));
    assert(cmd.words[0] == 0x10000 && !cmd.words[6] && !cmd.words[10] && !cmd.words[12]);
    nvme::QueueState queue;
    uint16_t at = 99;
    assert(!queue.initialize(1, 3) && queue.initialize(4, 3));
    assert(!queue.initialize(4, 3));
    assert(queue.reserve(0, at) && at == 0);
    assert(queue.reserve(1, at) && at == 1);
    assert(queue.reserve(2, at) && at == 2);
    assert(!queue.reserve(3, at));
    assert(!queue.complete({0, 0, 3, 3, 1, 0}) && !queue.failed());
    assert(queue.complete({0, 0, 3, 3, 1, 1})); // Out of order, all SQEs consumed.
    assert(!queue.reserve(0, at));              // Consumed SQE does not retire its CID.
    assert(queue.reserve(3, at) && at == 3);
    assert(queue.complete({0, 0, 0, 3, 0, 1}));
    assert(queue.complete({0, 0, 0, 3, 2, 1}));
    assert(queue.complete({0, 0, 0, 3, 3, 1}));
    assert(queue.head() == 0 && !queue.phase() && !queue.outstanding());
    assert(queue.reserve(0, at) && at == 0);
    assert(queue.complete({0, 0, 1, 3, 0, 0}));
    assert(!queue.complete({0, 0, 1, 3, 0, 0}) && queue.failed());
    assert(!queue.reserve(1, at));
    nvme::QueueState unconsumed;
    assert(unconsumed.initialize(4, 1) && unconsumed.reserve(0, at));
    assert(!unconsumed.complete({0, 0, 0, 1, 0, 1}) && unconsumed.failed());
    puts("PASS: NVMe bounds, Identify, sparse namespaces, PRPs and NVM command bytes");
}
