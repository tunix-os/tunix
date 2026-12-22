// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_device.hpp>
#include <kernel/nvme.hpp>
#include <kernel/nvme_protocol.hpp>
#include <kernel/fw_cfg.hpp>
#include <kernel/x86_io.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/clock.hpp>
#include <kernel/thread.hpp>
#include <kernel/wait.hpp>
#include <kernel/smp.hpp>

namespace kernel::nvme {
void test() {
#if TUNIX_NVME_TEST
    auto require = [](bool okay, unsigned line = __builtin_LINE()) {
        if (!okay) {
            console::printf("nvme-test: failed assertion at line %u\n", uint64_t(line));
            debug::panic("nvme-test", "block I/O failed; DMA retained");
        }
    };
    auto* buffer = static_cast<uint8_t*>(memory::allocate(max_transfer));
    require(buffer != nullptr);
    const firmware::FwCfg fw{
        nullptr,
        [](void*, uint16_t key) {
            asm volatile("outw %0,%1" : : "a"(key), "Nd"(uint16_t(0x510)) : "memory");
        },
        [](void*) { return x86::in8(0x511); }};
    const auto mode = firmware::nvme_test_mode(fw);
    unsigned ordinal = 0;
    for (size_t i = 0; i < block::device_count(); ++i) {
        const auto& disk = *block::device(i);
        if (disk.metadata.transport != block::Transport::nvme)
            continue;
        const auto sectors = 65536 / disk.geometry.sector_bytes;
        block::Io io;
        require(block::submit(disk, {block::Operation::read, 0, sectors, 65536}, nullptr, io) ==
                block::Error::none);
        require(block::wait(io, buffer, 65536) == block::Error::none && block::release(io));
        for (unsigned n = 0; n < 65536; ++n)
            require(buffer[n] == uint8_t(n * 17 + ordinal * 31));
        for (unsigned n = 0; n < 65536; ++n)
            buffer[n] = uint8_t(0xa5 ^ n ^ ordinal);
        if (mode) {
            if (mode == 3 || mode == 4)
                require(inject_dma_fault(mode == 4));
            if (mode == 6)
                inject_bad_completion();
            require(block::submit(disk, {block::Operation::write, sectors, sectors, 65536}, buffer,
                                  io) == block::Error::none);
            if (mode == 7) {
                const auto end = clock::now() + 1000000000ull;
                for (;;) {
                    block::Lifecycle::State state;
                    block::Error error;
                    const auto sampled = block::poll(io, state, error);
                    require(clock::now() < end);
                    if (sampled == block::Error::none && state == block::Lifecycle::State::active)
                        break;
                    thread::reschedule();
                }
                console::write("nvme-test: overflow injection ready\n");
            }
            auto result = block::wait(io);
            if (mode == 5) {
                require(result == block::Error::none && block::release(io));
                require(block::submit(disk, {block::Operation::flush, 0, 0, 0}, nullptr, io) ==
                        block::Error::none);
                result = block::wait(io);
            }
            if (mode == 2 || mode == 3 || mode == 4 || mode == 6 || mode == 7)
                require(result == block::Error::uncertain && !block::release(io));
            else
                require(result == block::Error::io && block::release(io));
            const auto end = clock::now() + 1000000000ull;
            while (!contained() && clock::now() < end)
                thread::reschedule();
            require(contained());
            if (mode == 2) {
                thread::sleep_until(clock::now() + 2000000000ull);
                require(contained() && !block::release(io));
            }
            console::printf("nvme-test: failure mode=%u contained BME=0; backing retained\n",
                            uint64_t(mode));
            memory::deallocate(buffer);
            return;
        }
        block::Submission entries[] = {{{block::Operation::write, sectors, sectors, 65536}, buffer},
                                       {{block::Operation::flush, 0, 0, 0}},
                                       {{block::Operation::read, sectors, sectors, 65536}}};
        block::Io pending[3];
        auto batch = block::submit_batch(disk, entries, pending, 3);
        require(batch.accepted == 3 && batch.error == block::Error::none);
        for (unsigned n = 0; n < 65536; ++n)
            buffer[n] = 0; // Submission retained a snapshot, not this source.
        const auto deadline = clock::now() + 10000000000ull;
        for (;;) {
            require(clock::now() < deadline);
            uint64_t epoch;
            require(block::observe(disk, epoch) == block::Error::none);
            unsigned done = 0;
            bool busy = false;
            for (auto handle : pending) {
                block::Lifecycle::State state;
                block::Error result;
                const auto error = block::poll(handle, state, result);
                if (error == block::Error::busy) {
                    busy = true;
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
            if (busy) {
                thread::reschedule();
                continue;
            }
            bool changed;
            require(block::wait_activity(disk, epoch, deadline, changed) == block::Error::none &&
                    changed);
        }
        require(block::wait(pending[2], buffer, 65536) == block::Error::none);
        for (unsigned n = 0; n < 65536; ++n)
            require(buffer[n] == uint8_t(0xa5 ^ n ^ ordinal));
        for (auto handle : pending)
            require(block::release(handle));
        // Retained completions fill every ordinary slot. Prepaid writeback must
        // still progress without ordinary staging allocations or slot reclamation.
        // Repeating also wraps the real SQ/CQ and exercises CID reuse.
        x86::CpuBitmap prior_affinity, selected;
        require(prior_affinity.configure(smp::online_count()) &&
                selected.configure(smp::online_count()));
        thread::requested_affinity(*thread::current(), prior_affinity);
        selected.set(x86::current_cpu().id.value);
        require(thread::set_affinity(*thread::current(), selected));
        for (unsigned round = 0; round < 4; ++round) {
            OwnedArray<block::Io> held;
            unsigned used = 0;
            for (;;) {
                require(held.ensure(used + 1));
                const auto error =
                    block::submit(disk, {block::Operation::read, 0, 1, disk.geometry.sector_bytes},
                                  nullptr, held[used]);
                if (error == block::Error::busy)
                    break;
                require(error == block::Error::none);
                ++used;
            }
            require(used >= 4);
            for (unsigned i = 0; i < used; ++i)
                require(block::wait(held[i], buffer, 65536) == block::Error::none);
            deny_staging(true);
            require(block::submit(disk,
                                  {block::Operation::read, 0, 65536 / disk.geometry.sector_bytes,
                                   65536, block::Service::writeback},
                                  nullptr, io) == block::Error::none);
            require(block::wait(io, buffer, 65536) == block::Error::none && block::release(io));
            require(block::submit(disk,
                                  {block::Operation::write, 0, 65536 / disk.geometry.sector_bytes,
                                   65536, block::Service::writeback},
                                  buffer, io) == block::Error::none);
            require(block::wait(io) == block::Error::none && block::release(io));
            require(block::submit(disk,
                                  {block::Operation::flush, 0, 0, 0, block::Service::writeback},
                                  nullptr, io) == block::Error::none);
            require(block::wait(io) == block::Error::none && block::release(io));
            deny_staging(false);
            for (unsigned i = 0; i < used; ++i)
                require(block::release(held[i]));
        }
        const auto large = uint32_t(disk.geometry.max_sectors * disk.geometry.sector_bytes);
        require(large && large <= max_transfer);
        for (unsigned n = 0; n < large; ++n)
            buffer[n] = uint8_t(0x3c ^ n ^ ordinal);
        require(block::submit(disk,
                              {block::Operation::write, 1048576 / disk.geometry.sector_bytes,
                               disk.geometry.max_sectors, large},
                              buffer, io) == block::Error::none);
        for (unsigned n = 0; n < large; ++n)
            buffer[n] = 0;
        require(block::wait(io) == block::Error::none && block::release(io));
        require(block::submit(disk, {block::Operation::flush, 0, 0, 0}, nullptr, io) ==
                block::Error::none);
        require(block::wait(io) == block::Error::none && block::release(io));
        require(block::submit(disk,
                              {block::Operation::read, 1048576 / disk.geometry.sector_bytes,
                               disk.geometry.max_sectors, large},
                              nullptr, io) == block::Error::none);
        require(block::wait(io, buffer, large) == block::Error::none && block::release(io));
        for (unsigned n = 0; n < large; ++n)
            require(buffer[n] == uint8_t(0x3c ^ n ^ ordinal));
        require(thread::set_affinity(*thread::current(), prior_affinity));
        ++ordinal;
    }
    require(ordinal >= 2); // The host verifies every requested namespace on disk.

    struct Producer {
        const block::Device* disk;
        unsigned ordinal;
        bool okay = true;
    } producers[4]{};

    thread::Thread* tasks[4]{};
    // Four concurrent producers exercise contention. Repeat on the remaining
    // CPUs so every configured queue has submitted I/O before checking IRQs.
    const unsigned total = smp::online_count() < 4 ? 4 : smp::online_count();
    for (unsigned first = 0; first < total; first += 4) {
        const unsigned batch = total - first < 4 ? total - first : 4;
        for (unsigned n = 0; n < batch; ++n) {
            producers[n] = {block::device(n % 2), n % 2};
            tasks[n] = thread::create(
                [](void* context) {
                    auto& p = *static_cast<Producer*>(context);
                    uint8_t bytes[4096];
                    for (unsigned remaining = 64; remaining;) {
                        block::Io requests[8];
                        unsigned count = 0;
                        while (count < 8 && count < remaining) {
                            const auto error = block::submit(
                                *p.disk,
                                {block::Operation::read, 0, 1, p.disk->geometry.sector_bytes},
                                nullptr, requests[count]);
                            if (error == block::Error::busy)
                                break;
                            if (error != block::Error::none) {
                                p.okay = false;
                                return;
                            }
                            ++count;
                        }
                        if (!count)
                            thread::reschedule();
                        remaining -= count;
                        for (unsigned n = 0; n < count; ++n) {
                            const auto io = requests[n];
                            if (block::wait(io, bytes, sizeof(bytes)) != block::Error::none ||
                                !block::release(io)) {
                                p.okay = false;
                                return;
                            }
                            for (unsigned i = 0; i < p.disk->geometry.sector_bytes; ++i)
                                if (bytes[i] != uint8_t(i * 17 + p.ordinal * 31))
                                    p.okay = false;
                        }
                    }
                },
                &producers[n], {(first + n) % smp::online_count()});
            require(tasks[n]);
        }
        for (unsigned n = 0; n < batch; ++n) {
            require(thread::join(*tasks[n]) == thread::WaitResult::ready && producers[n].okay);
            require(thread::reap(*tasks[n]));
        }
    }
    console::write("nvme-test: concurrent producers and independent namespace queues passed\n");
    const auto irq_deadline = clock::now() + 1000000000ull;
    while (!interrupt_count() && clock::now() < irq_deadline)
        thread::reschedule();
    require(interrupt_count() != 0);
    x86::CpuBitmap observed, configured;
    require(interrupt_placement(observed, configured));
    for (size_t word = 0; word < observed.words(); ++word) {
        require(observed[word] == configured[word]);
        console::printf("nvme-test: queue-owner IRQ CPUs observed=%x configured=%x word=%u\n",
                        observed[word], configured[word], uint64_t(word));
    }
    console::printf("nvme-test: remapped completion interrupts=%u\n", interrupt_count());
    memory::deallocate(buffer);
    console::write(
        "nvme-test: queue wrapping, retained completions and reserved writeback passed\n");
    console::write(
        "nvme-test: read/write, snapshot, cross-queue flush and activity waits passed\n");
#endif
}
}
