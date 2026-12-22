// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "internal.hpp"
#include <kernel/storage_profile.hpp>
#include <kernel/ram_copy.hpp>

namespace kernel::nvme::detail {
namespace {
void copy(void* dest, const void* source, size_t count) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::nvme_copy, count);
    // Owned, nonoverlapping staging/DMA RAM only; MMIO uses accessors.
    x86::copy_ram(dest, source, count);
}

void wake(Queue& q) {
    __atomic_add_fetch(&q.sequence, uint64_t(1), __ATOMIC_RELEASE);
    q.event.wake_one();
}

void wake_workers(Controller& c) {
    for (unsigned i = 0; i < c.queue_count; ++i)
        wake(c.io[i]);
}

Lane* decode(Namespace& ns, block::Ticket& ticket) {
    const auto lane = ticket.slot / ns.lanes[0].ledger->slots();
    if (!ticket.generation || lane >= ns.controller->queue_count)
        return nullptr;
    ticket.slot %= ns.lanes[0].ledger->slots();
    return &ns.lanes[lane];
}

// Caller owns the lane; the short namespace lock protects only fence counters.
using OrderResult = block::Order::Result;

bool finish_order(Namespace& ns, Pending& pending, OrderResult result) {
    LockedIrq guard(ns.ordering);
    const bool waiting = ns.order.waiting();
    if (!ns.order.finish(pending.order, result))
        debug::panic("nvme", "lost namespace ordering charge");
    return waiting;
}

template <bool Snapshot>
block::Error submit(void* context, const block::Request& request, const void* source,
                    block::Ticket& ticket) {
    kernel::storage_profile::Scope profile(kernel::storage_profile::Phase::nvme_submit,
                                           request.bytes);
    auto& ns = *static_cast<Namespace*>(context);
    auto& c = *ns.controller;
    // Check before staging, ledger publication or any hardware command. The
    // native probe never authorizes GPT, ESP, Linux or another namespace.
    if ((c.physical_readonly || TUNIX_NVME_PERSIST_TEST) && !ns.writes.allows(request))
        return block::Error::read_only;
    const bool reserved = request.service == block::Service::writeback;
    memory::ScratchAllocation staging;
    if (Snapshot && (reserved || request.operation != block::Operation::write || !source))
        return block::Error::invalid;
    if (!Snapshot && !reserved && request.bytes) {
#if TUNIX_NVME_TEST
        if (__atomic_load_n(&c.deny_staging, __ATOMIC_ACQUIRE))
            return block::Error::no_memory;
#endif
        staging = memory::acquire_scratch((request.bytes + 4095) / 4096);
        if (!staging.base)
            return block::Error::no_memory;
        if (request.operation == block::Operation::write)
            copy(staging.base, source, request.bytes);
    }
    const unsigned selected = x86::current_cpu().id.value % c.queue_count;
    auto& lane = ns.lanes[selected];
    bool accepted = false;
    {
        Lock lock(lane.mutex);
        block::Order::Stamp stamp;
        {
            LockedIrq guard(ns.ordering);
            if (!failed(c) && !__atomic_load_n(&c.stopping, __ATOMIC_ACQUIRE) &&
                ns.order.can_submit(request.operation) && lane.ledger->submit(request, ticket)) {
                const bool durable = request.fua || !c.identity.volatile_cache;
                if (!ns.order.submit(request.operation, stamp, durable))
                    debug::panic("nvme", "ordering admission changed under lock");
                accepted = true;
            }
        }
        if (accepted) {
            // The lane excludes its worker until this snapshot is complete.
            // Other lanes can submit/retire while a reserved payload is copied.
            if (reserved) {
                staging = lane.reserve[ticket.slot - lane.ledger->ordinary_slots()];
                if (request.operation == block::Operation::write)
                    copy(staging.base, source, request.bytes);
            }
            const auto bank = storage_profile::bank();
            lane.pending[ticket.slot] = {
                staging, request, ticket.generation,          bank ? clock::now() : 0,
                bank,    stamp,   Snapshot ? source : nullptr};
        }
    }
    if (!accepted) {
        if (staging.base)
            memory::release_scratch(staging);
        return failed(c) ? block::Error::uncertain : block::Error::busy;
    }
    ticket.slot += selected * lane.ledger->slots();
    wake(c.io[selected]);
    return block::Error::none;
}

block::Error poll(void* context, block::Ticket ticket, block::Lifecycle::State& state,
                  block::Error& result) {
    auto& ns = *static_cast<Namespace*>(context);
    auto* lane = decode(ns, ticket);
    if (!lane)
        return block::Error::invalid;
    if (!lane->mutex.try_lock())
        return block::Error::busy;
    const bool valid = lane->ledger->inspect(ticket, state, result);
    lane->mutex.unlock();
    return valid ? block::Error::none : block::Error::invalid;
}

bool activity(void* context, uint64_t sequence, uint64_t deadline) {
    struct Watch {
        Namespace* ns;
        uint64_t sequence;
    } watch{static_cast<Namespace*>(context), sequence};

    return watch.ns->changed.wait(
               [](void* p) {
                   const auto& w = *static_cast<Watch*>(p);
                   return __atomic_load_n(&w.ns->sequence, __ATOMIC_ACQUIRE) != w.sequence;
               },
               &watch, deadline) == thread::WaitResult::ready;
}

block::Error wait(void* context, block::Ticket ticket, void* data, size_t capacity) {
    auto& ns = *static_cast<Namespace*>(context);
    auto* lane = decode(ns, ticket);
    if (!lane)
        return block::Error::invalid;
    for (;;) {
        const auto sequence = __atomic_load_n(&ns.sequence, __ATOMIC_ACQUIRE);
        {
            Lock lock(lane->mutex);
            block::Lifecycle::State state;
            block::Error result;
            if (!lane->ledger->inspect(ticket, state, result))
                return block::Error::invalid;
            if (state == block::Lifecycle::State::complete ||
                state == block::Lifecycle::State::quarantined) {
                const auto& pending = lane->pending[ticket.slot];
                if (result == block::Error::none &&
                    pending.request.operation == block::Operation::read) {
                    if (!data || capacity < pending.request.bytes)
                        return block::Error::invalid;
                    copy(data, pending.staging.base, pending.request.bytes);
                }
                return result;
            }
        }
        activity(&ns, sequence, UINT64_MAX);
    }
}
}

void notify(Namespace& ns) {
    __atomic_add_fetch(&ns.sequence, uint64_t(1), __ATOMIC_RELEASE);
    ns.changed.wake_all();
}

bool publish_devices(Controller& c) {
    const block::Operations operations{
        submit<false>,
        [](void* p, block::Ticket ticket) {
            auto& ns = *static_cast<Namespace*>(p);
            auto* lane = decode(ns, ticket);
            if (!lane)
                return false;
            bool result;
            {
                Lock lock(lane->mutex);
                result = lane->ledger->cancel(ticket);
                if (result)
                    finish_order(ns, lane->pending[ticket.slot], OrderResult::cancelled);
            }
            notify(ns);
            wake_workers(*ns.controller);
            return result;
        },
        wait,
        [](void* p, block::Ticket ticket) {
            auto& ns = *static_cast<Namespace*>(p);
            auto* lane = decode(ns, ticket);
            if (!lane)
                return false;
            memory::ScratchAllocation staging;
            {
                Lock lock(lane->mutex);
                if (!lane->ledger->release(ticket))
                    return false;
                staging = lane->pending[ticket.slot].staging;
                lane->pending[ticket.slot] = {};
            }
            return ticket.slot >= lane->ledger->ordinary_slots() || !staging.base ||
                   memory::release_scratch(staging);
        },
        poll,
        [](void* p) {
            return __atomic_load_n(&static_cast<Namespace*>(p)->sequence, __ATOMIC_ACQUIRE);
        },
        activity,
        nullptr,
        submit<true>,
        [](void* p) {
            auto& ns = *static_cast<Namespace*>(p);
            LockedIrq guard(ns.ordering);
            return !failed(*ns.controller) &&
                   !__atomic_load_n(&ns.controller->stopping, __ATOMIC_ACQUIRE) &&
                   ns.order.persistent();
        }};
    const auto& address = pci::platform_inventory().functions[c.index].address;
    for (unsigned i = 0; i < c.namespace_count; ++i) {
        auto& ns = c.namespaces[i];
        block::Metadata metadata;
        metadata.transport = block::Transport::nvme;
        metadata.pci_valid = true;
        metadata.segment = address.segment;
        metadata.bus = address.bus;
        metadata.slot = address.device;
        metadata.function = address.function;
        metadata.unit = ns.id;
        copy(metadata.model, c.identity.model, sizeof(metadata.model));
        copy(metadata.serial, c.identity.serial, sizeof(metadata.serial));
        if (!block::register_device(ns.identity.geometry, &ns, operations, metadata))
            return false;
        KLOG(info, "nvme", "controller=%u namespace=%u sectors=%u sector-bytes=%u queues=%u",
             uint64_t(c.ordinal), uint64_t(ns.id), ns.identity.geometry.sectors,
             uint64_t(ns.identity.geometry.sector_bytes), uint64_t(c.queue_count));
    }
    return true;
}

void worker(void* context) {
    thread::verify_migratable_worker("nvme");
    auto& q = *static_cast<Queue*>(context);
    auto& c = *q.controller;
    const unsigned depth = q.layout.depth;
    unsigned next_namespace = q.id - 1;
    for (;;) {
        const auto sequence = __atomic_load_n(&q.sequence, __ATOMIC_ACQUIRE);
        if (failed(c)) {
            for (auto& flight : q.flights) {
                if (!flight.ns)
                    continue;
                auto& lane = flight.ns->lanes[q.id - 1];
                Lock lock(lane.mutex);
                lane.ledger->quarantine(flight.ticket);
                notify(*flight.ns);
            }
            for (unsigned n = 0; n < c.namespace_count; ++n) {
                auto& ns = c.namespaces[n];
                auto& lane = ns.lanes[q.id - 1];
                Lock lock(lane.mutex);
                for (unsigned s = 0; s < lane.pending.size; ++s)
                    if (lane.ledger->cancel({s, lane.pending[s].generation}))
                        finish_order(ns, lane.pending[s], OrderResult::cancelled);
                notify(ns);
            }
            return; // Flight records and every hardware-visible allocation retained.
        }
        bool completed = false, barrier_progress = false;
        auto* cq = reinterpret_cast<volatile Completion*>(uintptr_t(q.dma.base) +
                                                          q.layout.cq_page * page_bytes);
        for (unsigned n = 0; n < depth; ++n) {
            const auto& entry = cq[q.ring.head()];
            if (bool(entry.status & 1) != q.ring.phase())
                break;
            asm volatile("lfence" ::: "memory");
            Completion result{entry.result, entry.reserved, entry.sq_head,
                              entry.sq_id,  entry.cid,      entry.status};
#if TUNIX_NVME_TEST
            // Corrupt a real, acquired CQE once to exercise fail-closed intake.
            if (__atomic_exchange_n(&c.corrupt_completion, false, __ATOMIC_ACQ_REL))
                result.cid = UINT16_MAX;
#endif
            if (!q.ring.complete(result) || !q.flights[result.cid].ns) {
                contain(c.engine);
                break;
            }
            storage_profile::Scope complete(storage_profile::Phase::nvme_complete);
            auto& flight = q.flights[result.cid];
            if (flight.profile_bank)
                storage_profile::event(storage_profile::Phase::nvme_hardware, flight.profile_bank,
                                       flight.request.bytes,
                                       clock::now() - flight.profile_published);
            while (!failed(c) && (c.engine->fault_pending() || c.engine->fault_intake_active())) {
                if (clock::now() >= flight.deadline) {
                    contain(c.engine);
                    break;
                }
                thread::sleep_until(clock::now() + 100000);
            }
            if (failed(c))
                break;
            auto& ns = *flight.ns;
            auto& lane = ns.lanes[q.id - 1];
            {
                Lock lock(lane.mutex);
                const auto error = result.status & 0xfffe ? block::Error::io : block::Error::none;
                // Copy in thread context with interrupts enabled; recheck fault
                // retirement under the short state lock before publishing success.
                if (error == block::Error::none &&
                    flight.request.operation == block::Operation::read)
                    copy(lane.pending[flight.ticket.slot].staging.base,
                         reinterpret_cast<void*>(uintptr_t(q.dma.base) +
                                                 (q.layout.staging_page +
                                                  list_pages(c.identity.transfer_bytes) +
                                                  result.cid * c.slot_pages) *
                                                     uint64_t(page_bytes)),
                         flight.request.bytes);
                LockedIrq guard(c.state);
                if (!failed(c) && c.lifetime.finish(flight.publication)) {
                    if (!lane.ledger->finish(flight.ticket, error))
                        debug::panic("nvme", "lost completed lane ticket");
                    const auto status =
                        error == block::Error::none ? OrderResult::completed : OrderResult::failed;
                    barrier_progress |= finish_order(ns, lane.pending[flight.ticket.slot], status);
                    flight.ns = nullptr;
                }
            }
            if (flight.ns) {
                contain(c.engine);
                break;
            }
            notify(ns);
            completed = true;
            // A definitive error is known, but this initial driver closes the
            // controller rather than attempting error-specific automatic recovery.
            if (result.status & 0xfffe) {
                contain(c.engine);
                break;
            }
        }
        if (completed) {
            write(c, 0x1000 + (q.id * 2 + 1) * c.capability.doorbell_stride, q.ring.head());
            if (barrier_progress)
                wake_workers(c); // Ordinary completions stay local to their queue.
        }
        if (failed(c))
            continue;
        bool submitted = false;
        for (unsigned budget = 0; budget < depth - 1 && q.ring.available(); ++budget) {
            unsigned cid = 0;
            while (cid < depth && q.flights[cid].ns)
                ++cid;
            if (cid == depth)
                break;
            auto& flight = q.flights[cid];
            for (unsigned n = 0; n < c.namespace_count; ++n) {
                auto& ns = c.namespaces[next_namespace++ % c.namespace_count];
                auto& lane = ns.lanes[q.id - 1];
                Lock lock(lane.mutex);

                struct Admission {
                    Namespace& ns;
                    Lane& lane;
                } admission{ns, lane};

                LockedIrq guard(ns.ordering);
                if (lane.ledger->start(
                        flight.ticket, flight.request,
                        [](void* p, block::Ticket t) {
                            auto& a = *static_cast<Admission*>(p);
                            return a.ns.order.runnable(a.lane.pending[t.slot].order);
                        },
                        &admission)) {
                    flight.ns = &ns;
                    break;
                }
            }
            if (!flight.ns)
                break;
            storage_profile::Scope publish(storage_profile::Phase::nvme_publish,
                                           flight.request.bytes);
            const auto& pending = flight.ns->lanes[q.id - 1].pending[flight.ticket.slot];
            flight.profile_bank = pending.profile_bank;
            if (flight.profile_bank)
                storage_profile::event(storage_profile::Phase::nvme_queue, flight.profile_bank,
                                       flight.request.bytes, clock::now() - pending.profile_queued);
            const uint64_t offset =
                (q.layout.staging_page + cid * c.slot_pages) * uint64_t(page_bytes);
            auto* area = reinterpret_cast<uint8_t*>(q.dma.base) + offset;
            Prps data;
            Command cmd;
            if ((flight.request.bytes &&
                 !prps(q.iova + offset, reinterpret_cast<uint64_t*>(area),
                       c.identity.transfer_bytes, flight.request.bytes, data)) ||
                !encode_io(flight.ns->id, cid, flight.ns->identity.geometry, flight.request, data,
                           cmd)) {
                contain(c.engine);
                break;
            }
            if (flight.request.operation == block::Operation::write)
                copy(area + list_pages(c.identity.transfer_bytes) * page_bytes,
                     pending.image ? pending.image : pending.staging.base, flight.request.bytes);
            bool published = false;
            {
                LockedIrq guard(c.state);
                uint16_t at;
                if (!failed(c) && c.lifetime.enroll(flight.publication, device::Work::active) &&
                    c.lifetime.publish_hardware(flight.publication) && q.ring.reserve(cid, at)) {
                    static_cast<Command*>(q.dma.base)[at] = cmd;
                    flight.profile_published = clock::now();
                    flight.deadline = flight.profile_published + command_timeout;
                    storage_profile::submission(flight.profile_bank, q.id - 1, q.ring.outstanding(),
                                                flight.request.bytes);
                    published = true;
                }
            }
            if (!published) {
                contain(c.engine);
                break;
            }
            submitted = true;
        }
        if (submitted) {
            LockedIrq guard(c.state);
            if (!failed(c)) {
                asm volatile("sfence" ::: "memory");
                write(c, 0x1000 + q.id * 2 * c.capability.doorbell_stride, q.ring.tail());
            }
        }
        if (failed(c))
            continue;
        uint64_t deadline = UINT64_MAX;
        for (const auto& flight : q.flights)
            if (flight.ns && flight.deadline < deadline)
                deadline = flight.deadline;
        if ((read(c, 0x1c) & 2) || clock::now() >= deadline) {
            contain(c.engine);
            continue;
        }

        struct Watch {
            Queue* q;
            uint64_t sequence;
        } watch{&q, sequence};

        q.event.wait(
            [](void* p) {
                const auto& w = *static_cast<Watch*>(p);
                return failed(*w.q->controller) ||
                       __atomic_load_n(&w.q->sequence, __ATOMIC_ACQUIRE) != w.sequence;
            },
            &watch, deadline);
    }
}
}

#if TUNIX_NVME_PERSIST_TEST
namespace kernel::nvme {
bool allow_partition_writes(const block::Device& device, uint64_t first, uint64_t sectors) {
    // Bootstrap only, before VFS publication. Match an actual retained namespace
    // instead of treating a caller-supplied context pointer as authority.
    for (unsigned i = 0; i < detail::controller_count; ++i) {
        auto& c = *detail::controllers[i];
        for (unsigned n = 0; n < c.namespace_count; ++n) {
            auto& ns = c.namespaces[n];
            if (device.context == &ns && device.geometry.writable && c.live && !detail::failed(c))
                return ns.writes.open(first, sectors, device.geometry.sectors,
                                      device.geometry.sector_bytes);
        }
    }
    return false;
}
}
#endif
