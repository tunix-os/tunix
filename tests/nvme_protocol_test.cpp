// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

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
    assert(nvme::capability(cap, 0x30000, 16384, limits));
    assert(!nvme::capability(cap, UINT32_MAX, 16384, limits));
    assert(!nvme::capability(cap, 0x10000, 16384, limits));
    assert(limits.queue_entries == 64 && limits.doorbell_stride == 4);
    assert(nvme::capability(cap | 65535, 0x10400, 16384, limits));
    assert(limits.queue_entries == 65536);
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
        assert(controller.transfer_bytes == (4096u << mdts));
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
    assert(ns.geometry.persistence == block::WritePersistence::fua);
    controller.volatile_cache = false;
    assert(nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    assert(ns.geometry.persistence == block::WritePersistence::nonvolatile);
    for (unsigned shift = 10; shift <= 11; ++shift) {
        bytes[130] = shift;
        assert(nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
        assert(ns.geometry.sector_bytes == (1u << shift));
    }
    bytes[130] = 12;
    bytes[99] = 1;
    assert(nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    assert(ns.geometry.sector_bytes == 4096 && !ns.geometry.writable);
    bytes[25] = 63;
    bytes[26] = 0x6f;
    bytes[130 + 63 * 4] = 10;
    assert(nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    assert(ns.geometry.sector_bytes == 1024);
    bytes[25] = 62;
    assert(!nvme::identify_namespace(bytes, sizeof(bytes), controller, ns));
    bytes[25] = bytes[26] = 0;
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
    assert(nvme::namespace_list(bytes, sizeof(bytes), 0, full_page, nvme::namespace_ids_per_page,
                                count));
    assert(count == nvme::namespace_ids_per_page && full_page[count - 1] == 2048);
    put(bytes + sizeof(bytes) - 4, 2046, 4);
    full_page[0] = 91;
    assert(!nvme::namespace_list(bytes, sizeof(bytes), 0, full_page, nvme::namespace_ids_per_page,
                                 count));
    assert(count == nvme::namespace_ids_per_page && full_page[0] == 91);

    static_assert(nvme::list_pages(2 * 4096) == 0);
    static_assert(nvme::list_pages(2 * 4096 + 1) == 1);
    static_assert(nvme::list_pages(513 * 4096) == 1);
    static_assert(nvme::list_pages(513 * 4096 + 1) == 2);
    constexpr auto window = 0x100000000ull;
    uint64_t lists[nvme::list_pages(nvme::max_transfer) * 512]{};
    nvme::Prps data;
    assert(nvme::prps(window, nullptr, 8192, 512, data) && !data.second);
    assert(nvme::prps(window, nullptr, 8192, 8192, data) && data.second == window + 4096);
    assert(nvme::prps(window, lists, nvme::max_transfer, nvme::max_transfer, data));
    assert(data.second == window && data.first == window + sizeof(lists));
    unsigned page = 1;
    for (unsigned i = 0; i < sizeof(lists) / sizeof(*lists) && page < nvme::max_transfer / 4096;
         ++i) {
        if (i % 512 == 511 && page + 1 < nvme::max_transfer / 4096)
            assert(lists[i] == window + (i / 512 + 1) * 4096);
        else {
            assert(lists[i] == data.first + page * 4096);
            ++page;
        }
    }
    assert(page == nvme::max_transfer / 4096);
    assert(!nvme::prps(window, lists, nvme::max_transfer, nvme::max_transfer + 1, data));
    assert(!nvme::prps(UINT64_MAX - 4095, lists, 8192, 8192, data));
    assert(nvme::prps(window, lists, 65536, 65536, data));
    nvme::Command cmd;
    block::Geometry geometry{1ull << 40, 512, 128, true, true};
    assert(nvme::encode_io(91, 0x1234, geometry,
                           {block::Operation::write, 0x123456789ull, 128, 65536}, data, cmd));
    assert(cmd.words[0] == 0x12340001 && cmd.words[1] == 91);
    assert(cmd.words[6] == 4096 && cmd.words[7] == 1 && cmd.words[8] == 0 && cmd.words[9] == 1);
    assert(cmd.words[10] == 0x23456789 && cmd.words[11] == 1 && cmd.words[12] == 127);
    block::Request sealed{block::Operation::write, 0, 128, 65536, block::Service::writeback, true};
    assert(block::validate(geometry, sealed) == block::Error::unsupported);
    geometry.persistence = block::WritePersistence::fua;
    assert(nvme::encode_io(91, 1, geometry, sealed, data, cmd));
    assert(cmd.words[12] == ((1u << 30) | 127u));
    sealed.operation = block::Operation::read;
    assert(!nvme::encode_io(91, 1, geometry, sealed, data, cmd));
    assert(block::validate(geometry, {block::Operation::flush, 0, 0, 0, block::Service::ordinary,
                                      true}) == block::Error::invalid);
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
    // At depth 257 the SQ needs five pages and the CQ needs two.
    const auto layout = nvme::queue_layout(65536, 2, 521);
    assert(layout.depth == 257 && layout.cq_page == 5 && layout.staging_page == 7 &&
           layout.pages == 521);
    assert(nvme::queue_layout(65536, 2, 520).depth == 256);
    assert(nvme::queue_layout(64, 2, 521).depth == 64);
    nvme::QueueState large;
    assert(!large.initialize(65537, 1) && large.initialize(65536, 1));
    assert(large.reserve(UINT16_MAX, at) && large.complete({0, 0, 1, 1, UINT16_MAX, 1}));
    nvme::QueueState unconsumed;
    assert(unconsumed.initialize(4, 1) && unconsumed.reserve(0, at));
    assert(!unconsumed.complete({0, 0, 0, 1, 0, 1}) && unconsumed.failed());
    puts("PASS: NVMe bounds, Identify, sparse namespaces, PRPs and NVM command bytes");
}
