// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/smp.hpp>
#include <kernel/dmar_handoff.hpp>
#include <new>

namespace kernel::nvme::detail {
namespace {
void split(Controller& c, uint32_t offset, uint64_t value) {
    write(c, offset, uint32_t(value));
    write(c, offset + 4, uint32_t(value >> 32));
}

bool ready(Controller& c, bool expected) {
    const auto end = clock::now() + c.capability.transition_ns;
    do {
        const auto status = read(c, 0x1c);
        if (failed(c) || (status & 2))
            return false;
        if (bool(status & 1) == expected)
            return true;
        thread::sleep_until(clock::now() + 100000);
    } while (clock::now() < end);
    return false;
}

bool identify(Controller& c, uint32_t nsid, unsigned kind) {
    Command cmd;
    cmd.words[0] = 6;
    cmd.words[1] = nsid;
    cmd.words[6] = uint32_t(c.identify_iova);
    cmd.words[7] = uint32_t(c.identify_iova >> 32);
    cmd.words[10] = kind;
    return admin(c, cmd);
}

void interrupt(void* p) {
    auto& q = *static_cast<Queue*>(p);
    // MSI-X completion notification is edge-triggered. CQ consumption/doorbells
    // belong to the worker; the IRQ only advances a sticky activity sequence.
    if (x86::current_cpu().id.value != q.cpu)
        __atomic_store_n(&q.misrouted, true, __ATOMIC_RELEASE);
    __atomic_add_fetch(&q.interrupts, uint64_t(1), __ATOMIC_RELEASE);
    __atomic_add_fetch(&q.sequence, uint64_t(1), __ATOMIC_RELEASE);
    q.event.wake_one();
}
}

bool admin(Controller& c, Command& cmd, uint32_t* result) {
    auto& q = c.admin;
    uint16_t at;
    if (c.live || failed(c) || !q.ring.reserve(0, at))
        return false;
    auto* sq = static_cast<Command*>(q.dma.base);
    cmd.words[0] &= 0xffff; // Sole bootstrap command has CID zero.
    sq[at] = cmd;
    asm volatile("sfence" ::: "memory");
    write(c, 0x1000, q.ring.tail());
    const auto end = clock::now() + command_timeout;
    auto* cq = reinterpret_cast<volatile Completion*>(uintptr_t(q.dma.base) + 4096);
    for (;;) {
        if (failed(c) || (read(c, 0x1c) & 2) || clock::now() >= end) {
            KLOG(error, "nvme",
                 "admin wait stopped opcode=%x head=%u tail=%u CQ-status=%x CSTS=%x fault=%u",
                 uint64_t(cmd.words[0]), uint64_t(q.ring.head()), uint64_t(q.ring.tail()),
                 uint64_t(cq[q.ring.head()].status), uint64_t(read(c, 0x1c)), uint64_t(failed(c)));
            return false;
        }
        const auto& entry = cq[q.ring.head()];
        if (bool(entry.status & 1) == q.ring.phase()) {
            asm volatile("lfence" ::: "memory");
            Completion copy{entry.result, entry.reserved, entry.sq_head,
                            entry.sq_id,  entry.cid,      entry.status};
            if (!q.ring.complete(copy)) {
                KLOG(error, "nvme", "admin CQ rejected opcode=%x SQHD=%u SQID=%u CID=%u status=%x",
                     uint64_t(cmd.words[0]), uint64_t(copy.sq_head), uint64_t(copy.sq_id),
                     uint64_t(copy.cid), uint64_t(copy.status));
                return false;
            }
            write(c, 0x1000 + c.capability.doorbell_stride, q.ring.head());
            while (c.engine->fault_pending() || c.engine->fault_intake_active()) {
                if (failed(c) || clock::now() >= end)
                    return false;
                thread::sleep_until(clock::now() + 100000);
            }
            if (failed(c) || (copy.status & 0xfffe)) {
                KLOG(error, "nvme", "admin opcode=%x nsid=%u status=%x", uint64_t(cmd.words[0]),
                     uint64_t(cmd.words[1]), uint64_t(copy.status));
                return false;
            }
            if (result)
                *result = copy.result;
            return true;
        }
        thread::sleep_until(clock::now() + 100000);
    }
}

bool initialize(Controller& c) {
    const auto& f = pci::platform_inventory().functions[c.index];
    auto* config = static_cast<volatile uint8_t*>(c.config.base);
    auto* command = reinterpret_cast<volatile uint16_t*>(config + 4);
    auto* msix = reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msix] + 2);
    if ((*command & 4) || (read(c, 0x14) & 1) || (read(c, 0x1c) & 3))
        return false;
    *msix = (*msix | 0x4000) & ~0x8000;
    if (!(*msix & 0x4000) || (*msix & 0x8000))
        return false;
    if (!c.lifetime.enroll(c.setup, device::Work::setup) || !c.lifetime.publish_hardware(c.setup))
        return false;
    iommu::Engine::Completion prepared;
    bool submitted;
    {
        Lock lock(c.engine->submission_mutex());
        submitted = c.engine->prepare(c.domain, &prepared);
    }
    if (!submitted || !c.engine->wait(prepared) || !dma(c, 2, c.admin.dma, c.admin.iova) ||
        !dma(c, 1, c.identify, c.identify_iova))
        return false;
    c.admin.controller = &c;
    const auto depth = c.capability.queue_entries < page_bytes / sizeof(Command)
                           ? c.capability.queue_entries
                           : page_bytes / sizeof(Command);
    if (!c.admin.ring.initialize(depth, 0))
        return false;
    write(c, 0x24, (depth - 1) | ((depth - 1) << 16));
    split(c, 0x28, c.admin.iova);
    split(c, 0x30, c.admin.iova + 4096);
    if (c.physical_readonly) {
        Lock lock(c.engine->submission_mutex());
        if (!iommu::dmar::enable_nvme_upstream(c.index, *c.engine, c.domain))
            return false;
    }
    {
        LockedIrq guard(c.state);
        if (failed(c))
            return false;
        *command = *command | 6u | 0x400u;
        if ((*command & 0x406) != 0x406)
            return false;
        write(c, 0x14, 1 | (6u << 16) | (4u << 20));
    }
    if (!ready(c, true) || !identify(c, 0, 1))
        return false;
    if (!identify_controller(static_cast<uint8_t*>(c.identify.base), 4096, c.identity)) {
        const auto* p = static_cast<const uint8_t*>(c.identify.base);
        KLOG(error, "nvme", "Identify Controller refused SQES=%x CQES=%x NN=%x MDTS=%u",
             uint64_t(p[512]), uint64_t(p[513]),
             uint64_t(*reinterpret_cast<const uint32_t*>(p + 516)), uint64_t(p[77]));
        return false;
    }
    c.slot_pages = list_pages(c.identity.transfer_bytes) + c.identity.transfer_bytes / page_bytes;
    KLOG(info, "nvme", "identified controller namespaces=%u transfer=%u",
         uint64_t(c.identity.namespaces), uint64_t(c.identity.transfer_bytes));

    // Identify commands reuse the same DMA page. Copy each list page before
    // probing its IDs, and fund permanent queue owners only for usable media.
    struct Media {
        uint32_t id;
        NamespaceIdentity identity;
    };

    OwnedArray<Media> media;
    OwnedArray<uint32_t> page_ids;
    if (!page_ids.allocate(namespace_ids_per_page))
        return false;
    unsigned scanned = 0, admitted = 0;
    uint32_t after = 0;
    for (;;) {
        size_t returned = 0;
        if (!identify(c, after, 2) ||
            !namespace_list(static_cast<uint8_t*>(c.identify.base), 4096, after, page_ids.data,
                            namespace_ids_per_page, returned) ||
            returned > c.identity.namespaces - scanned)
            return false;
        scanned += returned;
        for (size_t i = 0; i < returned; ++i) {
            after = page_ids[i];
            if (!identify(c, after, 0))
                return false;
            const auto* p = static_cast<const uint8_t*>(c.identify.base);
            NamespaceIdentity identity;
            if (!identify_namespace(p, page_bytes, c.identity, identity)) {
                KLOG(warning, "nvme", "namespace=%u refused NLBAF=%u FLBAS=%x DPS=%x NMIC=%x",
                     uint64_t(after), uint64_t(p[25]), uint64_t(p[26]), uint64_t(p[29]),
                     uint64_t(p[30]));
                continue;
            }
            if (!media.ensure(size_t(admitted) + 1))
                return false;
            media[admitted++] = {after, identity};
        }
        if (returned != namespace_ids_per_page || scanned == c.identity.namespaces)
            break;
    }
    if (!admitted)
        return false;
    auto* storage = static_cast<Namespace*>(
        memory::allocate(size_t(admitted) * sizeof(Namespace), alignof(Namespace)));
    if (!storage)
        return false;
    for (unsigned n = 0; n < admitted; ++n) {
        auto& ns = *new (&storage[n]) Namespace{};
        ns.controller = &c;
        ns.id = media[n].id;
        ns.identity = media[n].identity;
        if (c.physical_readonly && !TUNIX_NVME_PERSIST_TEST)
            ns.identity.geometry.writable = false;
    }
    c.namespaces = storage;
    __atomic_store_n(&c.namespace_count, admitted, __ATOMIC_RELEASE);
    return true;
}

bool start_io(Controller& c) {
    const auto& f = pci::platform_inventory().functions[c.index];
    auto* config = static_cast<volatile uint8_t*>(c.config.base);
    auto* msix = reinterpret_cast<volatile uint16_t*>(config + f.capabilities[pci::msix] + 2);
    const uint32_t table =
        *reinterpret_cast<volatile uint32_t*>(config + f.capabilities[pci::msix] + 4);
    const uint32_t pba =
        *reinterpret_cast<volatile uint32_t*>(config + f.capabilities[pci::msix] + 8);
    const unsigned vectors = (*msix & 0x7ff) + 1;
    const uint64_t table_begin = table & ~7u, table_end = table_begin + vectors * 16;
    const uint64_t pba_begin = pba & ~7u, pba_end = pba_begin + ((vectors + 63) / 64) * 8;
    if ((table & 7) || (pba & 7) || vectors < 2 || table_end > c.bar_bytes ||
        pba_end > c.bar_bytes || (table_begin < pba_end && pba_begin < table_end))
        return false; // The reviewed controller keeps MSI-X inside BAR0.
    // Both MSI-X structures must follow the doorbells actually in use.
    auto registers = c.capability;
    if (!capability(read(c, 0) | (uint64_t(read(c, 4)) << 32), read(c, 8),
                    table_begin < pba_begin ? table_begin : pba_begin, registers))
        return false;
    unsigned wanted = smp::online_count();
    if (wanted >= vectors)
        wanted = vectors - 1;
    if (wanted > registers.io_doorbell_pairs)
        wanted = registers.io_doorbell_pairs;
    // Fund at least two entries per queue before requesting the count. Excess
    // queue pairs must not cause a controller with viable geometry to fail.
    const uint64_t arena_pages =
        4 + uint64_t(smp::online_count()) * queue_budget_pages(c.slot_pages);
    const auto funded = arena_pages > 4 ? (arena_pages - 4) / (2 + 2 * c.slot_pages) : 0;
    if (wanted > funded)
        wanted = unsigned(funded);
    if (!wanted)
        return false;
    Command features;
    features.words[0] = 9;
    features.words[10] = 7;
    features.words[11] = (wanted - 1) | ((wanted - 1) << 16);
    uint32_t result;
    if (!admin(c, features, &result))
        return false;
    if ((result & 65535) + 1 < wanted)
        wanted = (result & 65535) + 1;
    if ((result >> 16) + 1 < wanted)
        wanted = (result >> 16) + 1;
    auto* queues = memory::allocate_zeroed(wanted, sizeof(Queue), alignof(Queue));
    if (!queues)
        return false;
    c.io = new (queues) Queue[wanted]{};
    for (unsigned n = 0; n < c.namespace_count; ++n) {
        auto* lanes = memory::allocate_zeroed(wanted, sizeof(Lane), alignof(Lane));
        if (!lanes)
            return false;
        c.namespaces[n].lanes = new (lanes) Lane[wanted]{};
    }
    __atomic_store_n(&c.queue_count, wanted, __ATOMIC_RELEASE);
    // All vectors, including unused/admin entries, stay masked until configured.
    for (unsigned v = 0; v < vectors; ++v)
        write(c, (table & ~7u) + v * 16 + 12, 1);
    // Nonzero CQ vector indices require MSI-X mode already enabled. Keep the
    // function and every entry masked until routing and queue setup finish.
    *msix = *msix | 0xc000;
    if ((*msix & 0xc000) != 0xc000)
        return false;
    // Divide the explicit DMA arena among queues after MDTS negotiation. The
    // guard, admin queues and Identify page cannot become payload credits.
    const auto layout =
        queue_layout(c.capability.queue_entries, c.slot_pages, (arena_pages - 4) / c.queue_count);
    const unsigned depth = layout.depth;
    if (depth < 2)
        return false;
    KLOG(info, "nvme", "I/O queue depth=%u SQ pages=%u CQ pages=%u", uint64_t(depth),
         uint64_t(layout.cq_page), uint64_t(layout.staging_page - layout.cq_page));
    for (unsigned n = 0; n < c.namespace_count; ++n)
        for (unsigned i = 0; i < c.queue_count; ++i) {
            auto& ns = c.namespaces[n];
            auto& lane = ns.lanes[i];
            // One hardware entry stays empty. Keep four software requests for
            // very shallow rings (Linux BLKDEV_MIN_RQ) and separate writeback credits.
            ns.identity.geometry.queue_depth = depth - 1;
            const unsigned ordinary = depth > 4 ? depth - 1 : 4;
            const unsigned slots = ordinary + block::Queue::reserve;
            if (uint64_t(slots) * c.queue_count > uint64_t(UINT32_MAX) + 1 ||
                !lane.slots.allocate(slots) || !lane.pending.allocate(slots))
                return false;
            auto* backing = memory::allocate(sizeof(block::Queue), alignof(block::Queue));
            if (!backing)
                return false;
            lane.ledger =
                new (backing) block::Queue(ns.identity.geometry, depth - 1, lane.slots.data, slots);
            for (auto& buffer : lane.reserve) {
                buffer = memory::allocate_pages(block::Queue::reserve_bytes / 4096);
                if (!buffer.base)
                    return false;
            }
        }
    for (unsigned n = 0; n < c.queue_count; ++n) {
        auto& q = c.io[n];
        q.controller = &c;
        q.id = n + 1;
        q.layout = layout;
        q.cpu = n % smp::online_count();
        if (!c.engine->reserve_message_slot(c.source.requester, q.remap_slot))
            return false;
        q.table_offset = (table & ~7u) + q.id * 16;
        if (!q.flights.allocate(depth) || !q.ring.initialize(depth, q.id) ||
            !dma(c, layout.pages, q.dma, q.iova) ||
            !irq::create_message(q.irq, interrupt, &q, {q.cpu}))
            return false;
#if TUNIX_NVME_TEST
        // The source is still masked: retire/reuse on the target CPU, and reject
        // migration of a reserved vector to another CPU's unrelated table.
        if (!irq::retire_message(q.irq) || (q.cpu && irq::create_message(q.irq, interrupt, &q)) ||
            !irq::create_message(q.irq, interrupt, &q, {q.cpu}))
            return false;
#endif
        iommu::Engine::Completion token;
        bool submitted;
        {
            Lock lock(c.engine->submission_mutex());
            submitted = c.engine->interrupt(
                q.remap_slot, c.source, x86::cpu_at({q.cpu}).apic_id.value, q.irq.vector, &token);
        }
        if (!submitted || !c.engine->wait(token))
            return false;
        write(c, q.table_offset, c.engine->message_address(q.remap_slot));
        write(c, q.table_offset + 4, 0);
        write(c, q.table_offset + 8, c.engine->message_data(q.remap_slot));
        if (read(c, q.table_offset) != c.engine->message_address(q.remap_slot) ||
            read(c, q.table_offset + 4) ||
            read(c, q.table_offset + 8) != c.engine->message_data(q.remap_slot) ||
            !(read(c, q.table_offset + 12) & 1))
            return false;
        Command create;
        create.words[0] = 5; // Create I/O CQ, contiguous, interrupts enabled.
        const uint64_t cq = q.iova + layout.cq_page * page_bytes;
        create.words[6] = uint32_t(cq);
        create.words[7] = uint32_t(cq >> 32);
        create.words[10] = q.id | ((depth - 1) << 16);
        create.words[11] = 3 | (uint32_t(q.id) << 16);
        if (!admin(c, create))
            return false;
        create = {};
        create.words[0] = 1; // Create I/O SQ associated with its own CQ.
        create.words[6] = uint32_t(q.iova);
        create.words[7] = uint32_t(q.iova >> 32);
        create.words[10] = q.id | ((depth - 1) << 16);
        create.words[11] = 1 | (uint32_t(q.id) << 16);
        if (!admin(c, create))
            return false;
    }
    {
        LockedIrq guard(c.state);
        device::Stamp stamp;
        if (failed(c) || !c.lifetime.finish(c.setup) || !c.lifetime.begin_activation(stamp) ||
            !c.lifetime.activate(stamp, device::activation_required))
            return false;
        for (unsigned n = 0; n < c.queue_count; ++n)
            write(c, c.io[n].table_offset + 12, 0);
        *msix = (*msix | 0x8000) & ~0x4000;
        if ((*msix & 0xc000) != 0x8000)
            return false;
        c.live = true;
    }
    for (unsigned n = 0; n < c.queue_count; ++n)
        if (!thread::create(worker, &c.io[n]))
            return false;
    return true;
}
}
