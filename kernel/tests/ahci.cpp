// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/ahci.hpp>
#include <kernel/block_device.hpp>
#include <kernel/block_cache.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/heap.hpp>
#include <kernel/fw_cfg.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>

namespace kernel::ahci {
void test() {
    if (!TUNIX_AHCI_TEST)
        return;
    auto require = [](bool okay) {
        if (!okay)
            debug::panic("ahci-test", "storage test failed; disk and DMA evidence retained");
    };
    require(disks() == 2 && block::device_count() == 2);
    const firmware::FwCfg fw{
        nullptr,
        [](void*, uint16_t key) {
            asm volatile("outw %0,%1" : : "a"(key), "Nd"(uint16_t(0x510)) : "memory");
        },
        [](void*) { return x86::in8(0x511); }};
    const auto mode = firmware::ahci_test_mode(fw);
    if (mode == 7 || mode == 8)
        return; // FAT32 VFS qualification runs after namespace initialization.
    if (mode == 6) {
        partition::self_test();
        return;
    }
    auto* buffer = static_cast<uint8_t*>(memory::allocate(65536));
    require(buffer != nullptr);
    for (unsigned disk = 0; disk < disks(); ++disk) {
        block::Geometry g;
        require(geometry(disk, g));
        require(g.sector_bytes == 512u);
        const auto sectors = 65536 / g.sector_bytes;
        block::Io handle;
        const auto& device = *block::device(disk);
        require(block::submit(device, {block::Operation::read, 0, sectors, 65536}, nullptr,
                              handle) == block::Error::none);
        require(block::wait(handle, buffer, 65536) == block::Error::none && block::release(handle));
        for (unsigned i = 0; i < 65536; ++i)
            require(buffer[i] == uint8_t(i * 17 + disk * 31));
        require(block::submit(device, {block::Operation::read, g.sectors, 1, g.sector_bytes},
                              nullptr, handle) == block::Error::range);
        for (unsigned i = 0; i < 65536; ++i)
            buffer[i] = uint8_t(0xa5 ^ i ^ disk);
        block::Io write, flush, read;
#if TUNIX_AHCI_TEST
        if (mode == 3 || mode == 4)
            require(inject_unmapped(disk, mode == 3));
#endif
        if (mode == 5) {
            require(block::submit(device, {block::Operation::write, sectors, sectors, 65536},
                                  buffer, handle) == block::Error::none);
            require(block::wait(handle) == block::Error::none && block::release(handle));
        }
        const auto began = clock::now();
        const auto request = mode == 5
                                 ? block::Request{block::Operation::flush, 0, 0, 0}
                                 : block::Request{block::Operation::write, sectors, sectors, 65536};
        require(block::submit(device, request, buffer, write) == block::Error::none);
        if (mode) {
            block::Io abandoned;
            if (mode == 2) {
                // Observe a genuinely active command before testing cancellation.
                // The backend delays it past the driver's command deadline.
                const auto deadline = clock::now() + 1000000000ull;
                Statistics active;
                do {
                    require(statistics(disk, active) && clock::now() < deadline);
                    if (!active.commands)
                        thread::sleep_until(clock::now() + 1000000);
                } while (!active.commands);
                require(!block::cancel(write));

                block::Io queued[block::InlineQueue::ordinary_capacity - 1];
                for (auto& io : queued)
                    require(block::submit(device, {block::Operation::read, 0, 1, 512}, nullptr,
                                          io) == block::Error::none);
                block::Io extra;
                require(block::submit(device, {block::Operation::read, 0, 1, 512}, nullptr,
                                      extra) == block::Error::none);
                require(block::cancel(extra) && block::release(extra));
                // Leave one queued read for controller containment to cancel.
                abandoned = queued[block::InlineQueue::ordinary_capacity - 2];
                for (unsigned n = 0; n < block::InlineQueue::ordinary_capacity - 2; ++n) {
                    const auto io = queued[n];
                    require(block::cancel(io));
                    require(block::wait(io) == block::Error::cancelled && block::release(io));
                    require(!block::release(io));
                }
                console::write(
                    "ahci-test: queue growth and queued cancellation released staging safely\n");
            }
            require(block::wait(write, nullptr, 0) == block::Error::uncertain);
            require(!block::acquire_read(device)); // Retained mutation forbids a filesystem epoch.
            require(!block::release(write));
            if (mode == 2) {
                require(clock::now() - began >= 1900000000ull);
                require(block::wait(abandoned) == block::Error::cancelled &&
                        block::release(abandoned));
            }
            // Wait beyond the delayed backend completion. It cannot recycle the
            // failed request or make a retained arena look successfully completed.
            thread::sleep_until(clock::now() + 3500000000ull);
            Statistics stats;
            require(statistics(disk, stats) && stats.failed && !stats.bus_master &&
                    stats.retained_pages == 17 && !block::release(write));
            require(block::submit(device, {block::Operation::read, 0, 1, 512}, nullptr, handle) ==
                    block::Error::uncertain);
            if (mode == 1 && disks() >= 2) {
                const auto& peer = *block::device(1);
                const auto& a = device.metadata;
                const auto& b = peer.metadata;
                if (a.segment != b.segment || a.bus != b.bus || a.slot != b.slot ||
                    a.function != b.function) {
                    require(block::submit(peer, {block::Operation::read, 0, 1, 512}, nullptr,
                                          handle) == block::Error::none);
                    require(block::wait(handle, buffer, 512) == block::Error::none &&
                            block::release(handle));
                    for (unsigned i = 0; i < 512; ++i)
                        require(buffer[i] == uint8_t(i * 17 + 31));
                    console::write("ahci-test: peer controller read verified after containment\n");
                }
            }
            console::printf(
                "ahci-test: failure mode=%u retained=%u BME=0 IRQ=%u; late completion cannot recycle\n",
                uint64_t(mode), stats.retained_pages, stats.interrupts);
            require(memory::deallocate(buffer));
            return;
        }
        // Submission snapshots the caller's source; later mutation must not
        // alter the queued write, even if the worker has not run yet.
        for (unsigned i = 0; i < 65536; ++i)
            buffer[i] = 0;
        require(block::submit(device, {block::Operation::flush, 0, 0, 0}, nullptr, flush) ==
                block::Error::none);
        require(block::submit(device, {block::Operation::read, sectors, sectors, 65536}, nullptr,
                              read) == block::Error::none);
        require(block::wait(write, nullptr, 0) == block::Error::none && block::release(write));
        require(block::wait(flush, nullptr, 0) == block::Error::none && block::release(flush));
        require(block::wait(read, buffer, 65536) == block::Error::none && block::release(read));
        for (unsigned i = 0; i < 65536; ++i)
            require(buffer[i] == uint8_t(0xa5 ^ i ^ disk));
    }

    // One thread drives a bounded batch through capture/scan/park, retaining
    // each completion until explicit copyout and release. No per-request waiter.
    for (unsigned disk = 0; disk < disks(); ++disk) {
        const auto& device = *block::device(disk);
        require(device.metadata.transport == block::Transport::ahci && device.metadata.pci_valid &&
                device.metadata.model[0]);
        block::Submission entries[3]{};
        block::Io pending[3]{};
        for (auto& entry : entries)
            entry.request = {block::Operation::read, 0, 1, 512};
        const auto batch = block::submit_batch(device, entries, pending, 3);
        require(batch.accepted == 3 && batch.error == block::Error::none);
        const auto deadline = clock::now() + 5000000000ull;
        for (;;) {
            require(clock::now() < deadline);
            uint64_t epoch;
            require(block::observe(device, epoch) == block::Error::none);
            unsigned done = 0;
            bool contended = false;
            for (auto io : pending) {
                block::Lifecycle::State state;
                block::Error result;
                const auto error = block::poll(io, state, result);
                if (error == block::Error::busy) {
                    contended = true;
                    continue;
                }
                require(error == block::Error::none);
                if (state == block::Lifecycle::State::complete) {
                    require(result == block::Error::none);
                    ++done;
                }
            }
            if (done == 3)
                break;
            if (contended) {
                thread::reschedule();
                continue;
            }
            bool changed;
            require(block::wait_activity(device, epoch, deadline, changed) == block::Error::none &&
                    changed);
        }
        for (auto io : pending) {
            require(block::wait(io, buffer, 512) == block::Error::none && block::release(io));
            for (unsigned i = 0; i < 512; ++i)
                require(buffer[i] == uint8_t(i * 17 + disk * 31));
        }
    }
    console::write("ahci-test: batched requests and capture-scan-park completion passed\n");

    struct Producer {
        unsigned disk;
        bool okay = true;
    } producers[3]{{0}, {0}, {1}};

    thread::Thread* tasks[3]{};
    for (unsigned n = 0; n < 3; ++n) {
        tasks[n] = thread::create(
            [](void* context) {
                auto& producer = *static_cast<Producer*>(context);
                uint8_t buffer[512];
                for (unsigned round = 0; round < 16; ++round) {
                    block::Io io;
                    if (block::submit(*block::device(producer.disk),
                                      {block::Operation::read, 0, 1, 512}, nullptr,
                                      io) != block::Error::none ||
                        block::wait(io, buffer, sizeof(buffer)) != block::Error::none ||
                        !block::release(io)) {
                        producer.okay = false;
                        return;
                    }
                    for (unsigned i = 0; i < sizeof(buffer); ++i)
                        if (buffer[i] != uint8_t(i * 17 + producer.disk * 31))
                            producer.okay = false;
                }
            },
            &producers[n], {1});
        require(tasks[n] != nullptr);
    }
    for (unsigned n = 0; n < 3; ++n) {
        require(thread::join(*tasks[n]) == thread::WaitResult::ready && producers[n].okay);
        require(thread::reap(*tasks[n]));
    }
    console::write("ahci-test: concurrent remote producers and independent port queues passed\n");
    for (unsigned disk = 0; disk < disks(); ++disk) {
        Statistics stats;
        require(statistics(disk, stats) && stats.interrupts >= 4 && !stats.failed &&
                stats.bus_master);
    }
    auto* cached = cache::block_object(*block::device(0));
    auto* alias = cache::block_object(*block::device(0));
    require(cached && alias == cached);

    // Concurrent cold directory lookups used to spend only the emergency
    // credits. Retain every such ticket to reproduce the refusal without
    // depending on which CPU wins a race to submit the next lookup.
    block::Io emergency[block::Queue::reserve];
    const auto& disk = *block::device(0);
    const block::Request prepaid{block::Operation::read, 0, 1, 512, block::Service::writeback};
    for (auto& io : emergency) {
        require(block::submit(disk, prepaid, nullptr, io) == block::Error::none);
        require(block::wait(io, buffer, 512) == block::Error::none);
    }
    block::Io refused;
    require(block::submit(disk, prepaid, nullptr, refused) == block::Error::busy);
    cache::Lease page;
    require(cache::acquire_resident(*cached, 0, page) == -TU_EAGAIN);
    require(!cache::acquire(*cached, 0, page));
    for (unsigned i = 0; i < cache::page_size; ++i)
        require(page.data()[i] == uint8_t(i * 17));
    page.reset();
    for (auto io : emergency)
        require(block::release(io));
    require(!cache::invalidate(*cached, 0, 1));
    console::write("ahci-test: cold metadata read with all progress slots held passed\n");

    block::Io held[block::InlineQueue::ordinary_capacity + 1];
    for (auto& io : held) {
        require(block::submit(*block::device(0), {block::Operation::read, 0, 1, 512}, nullptr,
                              io) == block::Error::none);
        require(block::wait(io, buffer, 65536) == block::Error::none);
    }
#if TUNIX_AHCI_TEST
    deny_staging(0, true);
    require(block::submit(*block::device(0), {block::Operation::read, 0, 1, 512}, nullptr,
                          refused) == block::Error::no_memory);

    // Under allocation pressure, more readers than prepaid tickets must
    // share the progress path. Each misses on an independent physical page.
    constexpr unsigned contenders = block::Queue::reserve + 1;

    struct Miss {
        cache::Object* backing;
        unsigned index;
        bool okay;
    } misses[contenders]{};

    thread::Thread* readers[contenders]{};
    for (unsigned n = 0; n < contenders; ++n) {
        misses[n] = {cached, n, false};
        readers[n] = thread::create(
            [](void* p) {
                auto& miss = *static_cast<Miss*>(p);
                cache::Lease item;
                miss.okay = !cache::acquire(*miss.backing, miss.index, item) &&
                            item.data()[1] == uint8_t(17);
            },
            &misses[n]);
        require(readers[n] != nullptr);
    }
    for (unsigned n = 0; n < contenders; ++n) {
        require(thread::join(*readers[n]) == thread::WaitResult::ready && misses[n].okay);
        require(thread::reap(*readers[n]));
    }
    require(!cache::invalidate(*cached, 0, contenders));
#endif
    for (unsigned i = 16; i < 32; ++i) {
        require(!cache::acquire(*cached, i, page));
        require(page.data()[0] == 0xa5);
        require(page.writable()); // Rewrite the unchanged 64-KiB adjacent run.
        page.reset();
    }
    const auto writes = cache::counters().write_requests;
    require(!cache::flush(*cached) && cache::reclaim() == 16 &&
            cache::counters().write_requests == writes + 1);
#if TUNIX_AHCI_TEST
    deny_staging(0, false);
#endif
    for (auto io : held)
        require(block::release(io));
    console::write(
        "ahci-test: reserved writeback completed with normal slots full and staging allocation denied\n");
    cache::release(alias);
    cache::release(cached);
    console::write("ahci-test: shared metadata cache and real SATA writeback/flush passed\n");
    require(memory::deallocate(buffer));
    console::write("ahci-test: real reads/writes, queued flush, two ports and bounds passed\n");
}
}
