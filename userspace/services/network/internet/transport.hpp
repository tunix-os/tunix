// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "owner.hpp"
#include "../nic_client.hpp"
#include "../nic_queue.hpp"
#include "../nic_receive_target.hpp"
#include <tunix/capability.h>

namespace network::internet {
/** Single interface owner connecting Internet packets to protected NIC SQ/CQ.
 * TX and RX leases remain independent, charged to their negotiated lanes.
 * RX is copied to a private stack snapshot before decoding/reposting. Completion identity returns a buffer;
 * queue consumption alone does not. No syscall/wait runs inside Owner methods.
 */
class Transport {
    nic::Client& client_;

    uint64_t submitted_[2]{}, consumed_[2]{};

    struct Lease {
        uint64_t request{};
        unsigned length{};
        bool live{}, cancel_pending{};
        uint8_t* data{};
        unsigned bank_count{}; // Only the first slot owns its contiguous mapping.
    };

    struct Lane {
        nic::LaneArray<Lease> leases;
        nic::LaneArray<uint64_t> free;
        unsigned funded{}, live{};
        uint64_t retry_at{};

        explicit Lane(unsigned entries) : leases(entries), free((entries + 63) / 64) {}

        unsigned available(unsigned limit) const {
            limit = limit < funded ? limit : funded;
            if (live >= limit)
                return UINT32_MAX;
            for (unsigned i = 0; i * 64 < limit; ++i)
                if (const auto bits = free[i]) {
                    const unsigned slot = i * 64 + __builtin_ctzll(bits);
                    return slot < limit ? slot : UINT32_MAX;
                }
            return UINT32_MAX;
        }
    } lanes_[2];

    nic::ReceiveTarget rx_;
    nic::TransmitTarget tx_;
    bool stopping_{}, batching_{}, kick_pending_{}, train_waiting_{};
    uint64_t received_{}, transmitted_{};
    void* input_context_{};
    void (*input_)(void*, Bytes){};

    unsigned stride(unsigned lane) const {
        return !lane && client_.tso ? nic::tso_stride : nic::packet_stride;
    }

    bool submit(unsigned lane, unsigned slot, unsigned length, unsigned mss = 0) {
        auto& map = client_.lanes[lane];
        const auto read = __atomic_load_n(&map.cursor(2)->sequence, __ATOMIC_ACQUIRE);
        if (submitted_[lane] - read >= map.value.entries || submitted_[lane] == UINT64_MAX)
            return false;
        const auto request = submitted_[lane] + 1;
        map.submissions()[submitted_[lane] & (map.value.entries - 1)] = {
            request,
            request,
            request,
            slot + 1,
            0,
            length,
            nic::Operation(lane + 1),
            uint16_t(mss ? nic::tcp4_segmentation : 0),
            {mss}};
        auto& l = lanes_[lane];
        auto& lease = l.leases[slot];
        lease.request = request;
        lease.length = length;
        lease.live = true;
        ++l.live;
        l.free[slot / 64] &= ~(uint64_t(1) << (slot % 64));
        __atomic_store_n(&map.cursor(1)->sequence, ++submitted_[lane], __ATOMIC_RELEASE);
        return true;
    }

    bool collect(Owner* owner, uint64_t now = 0) {
        for (unsigned lane = 0; lane < 2; ++lane) {
            auto& map = client_.lanes[lane];
            const auto published = __atomic_load_n(&map.cursor(4)->sequence, __ATOMIC_ACQUIRE);
            if (published - consumed_[lane] > map.value.entries)
                return false;
            // Count drained batches, including those that returned every posted
            // RX credit. This is queue-pressure evidence, not hardware ring loss.
            if (lane && profile::active && consumed_[lane] != published) {
                ++profile::active->values[profile::rx_batches];
                if (published - consumed_[lane] >= rx_.slots())
                    ++profile::active->values[profile::rx_credit_batches];
            }
            const auto before_rx = received_;
            const auto backlog = published - consumed_[lane];
            // Bound work per owner turn even for a large negotiated ring.
            const auto stop = owner && backlog > 32 ? consumed_[lane] + 32 : published;
            while (consumed_[lane] != stop) {
                // Bounded private snapshots let us return the completed CQ
                // credits and post fresh buffers before running protocol code.
                struct Frame {
                    unsigned size;
                    uint8_t bytes[1514];
                };

                Frame frames[8];
                unsigned copied = 0;
                const auto remaining = stop - consumed_[lane];
                const unsigned batch = remaining < 8 ? unsigned(remaining) : 8;
                for (unsigned n = 0; n < batch; ++n) {
                    const auto c = map.completions()[consumed_[lane] & (map.value.entries - 1)];
                    if (!c.buffer || c.buffer > lanes_[lane].funded || c.flags || c.reserved[0] ||
                        c.reserved[1] || c.reserved[2])
                        return false;
                    auto& l = lanes_[lane];
                    auto& lease = l.leases[c.buffer - 1];
                    if (!lease.live || c.request != lease.request || c.cookie != c.request ||
                        c.lease != c.request || c.length > lease.length ||
                        (c.error && ((!stopping_ && !lease.cancel_pending) ||
                                     c.error != ECANCELED || c.length)))
                        return false;
                    if (!c.error &&
                        ((!lane && c.length != lease.length) || (lane && c.length < 14)))
                        return false;
                    if (!c.error) {
                        if (lane)
                            ++received_;
                        else
                            ++transmitted_;
                        if (profile::active)
                            ++profile::active
                                  ->values[lane ? profile::rx_frames : profile::tx_frames];
                    }
                    if (lane && !c.error && owner) {
                        auto& f = frames[copied++];
                        f.size = c.length;
                        memcpy(f.bytes, lease.data, f.size);
                    }
                    lease.live = lease.cancel_pending = false;
                    --l.live;
                    l.free[(c.buffer - 1) / 64] |= uint64_t(1) << ((c.buffer - 1) % 64);
                    ++consumed_[lane];
                }
                __atomic_store_n(&map.cursor(5)->sequence, consumed_[lane], __ATOMIC_RELEASE);
                if (copied) {
                    if (!post_rx())
                        return false;
                    // Send an early bell for a burst; ordinary low-rate traffic
                    // shares the final pump bell with generated ACKs.
                    if (copied == batch && copied > 1 && !client_.kick())
                        return false;
                    for (unsigned i = 0; i < copied; ++i) {
                        const Bytes bytes{frames[i].bytes, frames[i].size};
                        if (input_)
                            input_(input_context_, bytes);
                        else
                            owner->receive(bytes);
                    }
                }
            }
            if (owner && lane)
                rx_.observe(now, unsigned(received_ - before_rx), lanes_[lane].funded);
        }
        return true;
    }

public:
    explicit Transport(nic::Client& client)
        : client_(client),
          lanes_{Lane(client.lanes[0].value.entries), Lane(client.lanes[1].value.entries)},
          rx_(client.lanes[1].value.entries), tx_(client.lanes[0].value.entries) {}

    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    /** Immutable owner-thread ingress hook. Called only with a private snapshot;
     * it may copy/pin into bounded cross-owner lanes but cannot retain the view. */
    void receiver(void* context, void (*input)(void*, Bytes)) {
        input_context_ = context;
        input_ = input;
    }

private:
    bool post_rx() {
        for (;;) {
            const unsigned slot = lanes_[1].available(rx_.slots());
            if (slot == UINT32_MAX)
                return true;
            if (!submit(1, slot, 1514))
                return false;
        }
    }

    // Bank operations run at owner checkpoints outside frame callbacks. One
    // fixed object, mapping and setup request fund many disjoint packet slots.
    int add_bank(unsigned lane, unsigned count) {
        auto& l = lanes_[lane];
        const unsigned bytes = count * stride(lane);
        const int object = tunix_shm_create(bytes, O_CLOEXEC);
        if (object < 0)
            return errno;
        auto* data = static_cast<uint8_t*>(
            mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        int error = 0;
        if (data == MAP_FAILED ||
            tunix_fd_rights_limit(object, TU_RIGHT_MAP_READ | TU_RIGHT_STAT | TU_RIGHT_TRANSFER |
                                              (lane ? TU_RIGHT_MAP_WRITE : 0)))
            error = errno;
        else {
            const nic::Bank bank{l.funded + 1, count};
            error = client_.rpc(lane, nic::ControlOperation::register_bank, &bank, sizeof(bank),
                                object);
        }
        close(object);
        if (error) {
            if (data != MAP_FAILED)
                munmap(data, bytes);
            return error;
        }
        l.leases[l.funded].bank_count = count;
        for (unsigned i = 0; i < count; ++i) {
            const auto slot = l.funded++;
            l.leases[slot].data = data + i * stride(lane);
            l.free[slot / 64] |= uint64_t(1) << (slot % 64);
        }
        return 0;
    }

    bool adjust(unsigned lane, unsigned target, uint64_t now) {
        auto& l = lanes_[lane];
        if (now < l.retry_at)
            return true;
        l.retry_at = 0;
        if (target > l.funded) {
            // Fund at most one 64-KiB batch per adjustment. The lane can hold
            // many batches, and BUFFER_MAP can admit larger objects.
            constexpr unsigned growth_bytes = 64 * 1024;
            const unsigned growth_slots = growth_bytes / stride(lane);
            unsigned count = target - l.funded;
            count = (count + 1) & ~1u; // two 2-KiB slots per backed page
            const int e = add_bank(lane, count < growth_slots ? count : growth_slots);
            if (e == ENOMEM || e == ENFILE || e == ENOSPC || e == EMFILE || e == EAGAIN) {
                if (lane && profile::active)
                    ++profile::active->values[profile::rx_bank_refusals];
                l.retry_at = now + nic::ReceiveTarget::quiet_ns;
                return l.funded != 0;
            }
            if (!e && lane && profile::active)
                ++profile::active->values[profile::rx_bank_grows];
            if (!e && target > l.funded)
                l.retry_at = now + 1;
            return e == 0;
        }
        if (l.funded <= target)
            return true;
        unsigned first = l.funded - 1;
        while (!l.leases[first].bank_count)
            --first;
        if (first < target)
            return true; // Retain the bank covering the target.
        bool pending = false;
        for (unsigned i = first; i < l.funded; ++i) {
            auto& lease = l.leases[i];
            if (!lease.live)
                continue;
            pending = true;
            if (!lane || lease.cancel_pending)
                continue;
            // The SQ producer may be ahead of the driver's admission quantum.
            if (lease.request >
                __atomic_load_n(&client_.lanes[lane].cursor(2)->sequence, __ATOMIC_ACQUIRE))
                continue;
            const nic::Cancel cancel{lease.request, 0};
            const auto e =
                client_.rpc(lane, nic::ControlOperation::cancel, &cancel, sizeof(cancel));
            if (e && e != EALREADY)
                return false;
            lease.cancel_pending = true;
        }
        if (pending) {
            l.retry_at = now + 1000000;
            return true;
        }
        const nic::Bank bank{first + 1, l.funded - first};
        const int e =
            client_.rpc(lane, nic::ControlOperation::unregister_bank, &bank, sizeof(bank));
        if (e == EBUSY) { // Driver has yet to observe CQ consumption.
            l.retry_at = now + 1000000;
            return true;
        }
        if (e)
            return false;
        if (lane && profile::active)
            ++profile::active->values[profile::rx_bank_trims];
        munmap(l.leases[first].data, bank.count * stride(lane));
        while (l.funded > first) {
            const unsigned i = --l.funded;
            l.leases[i] = {};
            l.free[i / 64] &= ~(uint64_t(1) << (i % 64));
        }
        if (l.funded > target)
            l.retry_at = now + 1;
        return true;
    }

public:
    bool start() {
        for (unsigned i = 0; i < 2; ++i)
            if (!lanes_[i].leases.size() || !lanes_[i].free.size() ||
                add_bank(i, i ? rx_.slots() : tx_.slots()))
                return false;
        return true;
    }

    void credits(unsigned rx, unsigned tx) {
        rx_.configure(rx);
        tx_.configure(tx);
    }

    uint64_t deadline() const {
        auto next = rx_.deadline();
        if (tx_.deadline() < next)
            next = tx_.deadline();
        for (const auto& lane : lanes_)
            if (lane.retry_at && lane.retry_at < next)
                next = lane.retry_at;
        return next;
    }

    // A single owner fills this lease synchronously. It becomes visible to
    // the driver only after commit_train publishes its SQ entry.
    uint8_t* train_buffer(unsigned& slot) {
        if (!client_.tso || stopping_)
            return nullptr;
        slot = lanes_[0].available(tx_.slots());
        if (slot != UINT32_MAX)
            return lanes_[0].leases[slot].data;
        train_waiting_ = true;
        return nullptr;
    }

    bool commit_train(unsigned slot, unsigned length, unsigned mss) {
        if (!submit(0, slot, length, mss))
            return false;
        if (!batching_)
            return client_.kick();
        kick_pending_ = true;
        return true;
    }

    unsigned funded_rx() const {
        return lanes_[1].funded;
    }

    uint64_t received() const {
        return received_;
    }

    uint64_t transmitted() const {
        return transmitted_;
    }

    bool idle_tx() const {
        return !lanes_[0].live;
    }

    // The owner calls pump() before it parks or enters a configuration barrier.
    // IPv6 output and link-control packets can therefore share its SQ doorbell.
    void begin_batch() {
        batching_ = true;
    }

    /** Submit a bounded owner-generated link control frame through the same
     * TX leases. A full queue leaves the caller's action pending. */
    bool control_output(Bytes frame, bool& submitted) {
        submitted = false;
        if (stopping_ || !frame.data || frame.size < 14 || frame.size > 1514)
            return false;
        const unsigned slot = lanes_[0].available(tx_.slots());
        if (slot != UINT32_MAX) {
            memcpy(lanes_[0].leases[slot].data, frame.data, frame.size);
            if (!submit(0, slot, unsigned(frame.size)))
                return false;
            submitted = true;
            if (!batching_)
                return client_.kick();
            kick_pending_ = true;
            return true;
        }
        return true;
    }

    /** Configuration gate has stopped all producers. Consume real CQEs and
     * drop RX while paused; no SQ submission or invented completion is allowed. */
    bool quiesce() {
        if (!collect(nullptr))
            return false;
        return client_.kick();
    }

    bool pump(Owner& owner, uint64_t now, bool* progress = nullptr) {
        const uint64_t before = submitted_[0] + submitted_[1] + consumed_[0] + consumed_[1];
        if (stopping_)
            return false;
        owner.tick(now); // Age caches before newly received packets refresh them.
        tx_.tick(now);
        if (train_waiting_) {
            tx_.observe(now, lanes_[0].live, lanes_[0].funded, true);
            train_waiting_ = false;
        }
        if (!collect(&owner, now))
            return false;
        rx_.tick(now); // Observe this turn before deciding whether a bank is surplus.
        if (!adjust(1, rx_.slots(), now) || !adjust(0, tx_.slots(), now))
            return false;
        if (idle_tx())
            owner.transmit_quiescent(now);
        owner.tick(now);
        if (!post_rx())
            return false;
        while (owner.output()) {
            const unsigned slot = lanes_[0].available(tx_.slots());
            if (slot == UINT32_MAX)
                break;
            const auto* frame = owner.output();
            memcpy(lanes_[0].leases[slot].data, frame->bytes, frame->size);
            if (!submit(0, slot, unsigned(frame->size)))
                return false;
            owner.output_done();
        }
        tx_.observe(now, lanes_[0].live, lanes_[0].funded, owner.output() != nullptr);
        if (profile::active && owner.output())
            ++profile::active->values[profile::tx_pressure];
        const bool changed = before != submitted_[0] + submitted_[1] + consumed_[0] + consumed_[1];
        if (progress)
            *progress |= changed;
        // SQ publication and CQ credit return both need a hint. Idle inspection
        // must not send a packet that merely wakes the driver to inspect again.
        batching_ = false;
        const bool kick = changed || kick_pending_;
        kick_pending_ = false;
        return !kick || client_.kick();
    }

    /** Stop output, return all leases, then unregister and unmap. Failure retains
     * backing: caller abandons the connection/process, never fabricates CQEs. */
    bool retire() {
        stopping_ = true;
        const auto deadline = nic::Client::now() + 5000000000;
        for (;;) {
            if (!collect(nullptr))
                return false;
            if (!lanes_[0].live && !lanes_[1].live)
                break;
            const auto admitted =
                __atomic_load_n(&client_.lanes[1].cursor(2)->sequence, __ATOMIC_ACQUIRE);
            bool awaiting_admission = false;
            for (unsigned slot = 0; slot < lanes_[1].funded; ++slot) {
                auto& lease = lanes_[1].leases[slot];
                if (!lease.live || lease.cancel_pending)
                    continue;
                if (lease.request > admitted) {
                    awaiting_admission = true;
                    continue;
                }
                const nic::Cancel cancel{lease.request, 0};
                const int e =
                    client_.rpc(1, nic::ControlOperation::cancel, &cancel, sizeof(cancel));
                if (e && e != EALREADY)
                    return false;
                lease.cancel_pending = true;
            }
            if (!client_.kick() || nic::Client::now() >= deadline)
                return false;
            if (awaiting_admission) {
                // The driver need not ring for SQ admission alone.
                const timespec retry{0, 1000000};
                nanosleep(&retry, nullptr);
            } else {
                // Cancellation RPCs may themselves consume copied scan hints.
                if (!collect(nullptr))
                    return false;
                if ((lanes_[0].live || lanes_[1].live) && !client_.notified(deadline))
                    return false;
            }
        }
        for (unsigned lane = 0; lane < 2; ++lane) {
            nic::Cancel fence{submitted_[lane], 0};
            if (client_.rpc(lane, nic::ControlOperation::drain, &fence, sizeof(fence)))
                return false;
            auto& l = lanes_[lane];
            for (unsigned slot = 0; slot < l.funded;) {
                auto& bank = l.leases[slot];
                munmap(bank.data, bank.bank_count * stride(lane));
                slot += bank.bank_count;
            }
            l.funded = 0; // Peer releases its own bank mappings at CLOSE.
        }
        return true;
    }
};
}
