#pragma once
#include "owner.hpp"
#include "../nic_client.hpp"
#include <tunix/capability.h>

namespace network::internet {
/** Single interface owner connecting Internet packets to protected NIC SQ/CQ.
 * TX and RX leases remain independent, with runtime posting ceilings up to 16.
 * RX is copied to a private stack snapshot before decoding/reposting. Completion identity returns a buffer;
 * queue consumption alone does not. No syscall/wait runs inside Owner methods.
 */
class Transport {
    nic::Client& client_;
    uint8_t* data_[2]{};
    uint64_t submitted_[2]{}, consumed_[2]{};

    struct Lease {
        uint64_t request{};
        unsigned length{};
        bool live{};
    } leases_[2][16]{};

    unsigned rx_credits_ = 8, tx_credits_ = 4;
    bool stopping_{}, batching_{}, kick_pending_{};
    uint64_t received_{}, transmitted_{};
    void* input_context_{};
    void (*input_)(void*, Bytes){};

    bool submit(unsigned lane, unsigned slot, unsigned length) {
        auto& map = client_.lanes[lane];
        const auto read = __atomic_load_n(&map.cursor(2)->sequence, __ATOMIC_ACQUIRE);
        if (submitted_[lane] - read >= 16 || submitted_[lane] == UINT64_MAX)
            return false;
        const auto request = submitted_[lane] + 1;
        map.submissions()[submitted_[lane] % 16] = {
            request, request, request, slot + 1, 0, length, nic::Operation(lane + 1), 0, {}};
        leases_[lane][slot] = {request, length, true};
        __atomic_store_n(&map.cursor(1)->sequence, ++submitted_[lane], __ATOMIC_RELEASE);
        return true;
    }

    bool collect(Owner* owner) {
        for (unsigned lane = 0; lane < 2; ++lane) {
            auto& map = client_.lanes[lane];
            const auto published = __atomic_load_n(&map.cursor(4)->sequence, __ATOMIC_ACQUIRE);
            if (published - consumed_[lane] > 16)
                return false;
            // Count drained batches, including those that returned every posted
            // RX credit. This is queue-pressure evidence, not hardware ring loss.
            if (lane && profile::active && consumed_[lane] != published) {
                ++profile::active->values[profile::rx_batches];
                if (published - consumed_[lane] >= rx_credits_)
                    ++profile::active->values[profile::rx_credit_batches];
            }
            while (consumed_[lane] != published) {
                const auto c = map.completions()[consumed_[lane] % 16];
                if (!c.buffer || c.buffer > 16 || c.flags || c.reserved[0] ||
                    c.reserved[1] || c.reserved[2])
                    return false;
                auto& lease = leases_[lane][c.buffer - 1];
                if (!lease.live || c.request != lease.request || c.cookie != c.request ||
                    c.lease != c.request || c.length > lease.length ||
                    (c.error && (!stopping_ || c.error != ECANCELED || c.length)))
                    return false;
                if (!c.error && ((!lane && c.length != lease.length) || (lane && c.length < 14)))
                    return false;
                if (!c.error) {
                    if (lane) ++received_; else ++transmitted_;
                    if (profile::active)
                        ++profile::active->values[lane ? profile::rx_frames : profile::tx_frames];
                }
                if (lane && !c.error && owner) {
                    uint8_t private_frame[1514];
                    memcpy(private_frame, data_[lane] + (c.buffer - 1) * 2048, c.length);
                    if (input_) input_(input_context_, {private_frame, c.length});
                    else owner->receive({private_frame, c.length});
                }
                lease.live = false;
                __atomic_store_n(&map.cursor(5)->sequence, ++consumed_[lane], __ATOMIC_RELEASE);
            }
        }
        return true;
    }

public:
    explicit Transport(nic::Client& client) : client_(client) {}

    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    /** Immutable owner-thread ingress hook. Called only with a private snapshot;
     * it may copy/pin into bounded cross-owner lanes but cannot retain the view. */
    void receiver(void* context, void (*input)(void*, Bytes)) {
        input_context_ = context; input_ = input;
    }

    bool start() {
        for (unsigned lane = 0; lane < 2; ++lane) {
            const int object = tunix_shm_create(32768, O_CLOEXEC);
            if (object < 0)
                return false;
            data_[lane] = static_cast<uint8_t*>(
                mmap(nullptr, 32768, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
            if (data_[lane] == MAP_FAILED) {
                close(object);
                data_[lane] = nullptr;
                return false;
            }
            if (tunix_fd_rights_limit(object, TU_RIGHT_MAP_READ | TU_RIGHT_STAT |
                                                  TU_RIGHT_TRANSFER |
                                                  (lane ? TU_RIGHT_MAP_WRITE : 0))) {
                close(object);
                return false;
            }
            for (unsigned slot = 0; slot < 16; ++slot) {
                nic::RegisterBuffer buffer{slot + 1, lane + 1, slot * 2048u, 2048, 0};
                if (client_.rpc(lane, nic::ControlOperation::register_buffer, &buffer,
                                sizeof(buffer), object)) {
                    close(object);
                    return false;
                }
            }
            close(object);
        }
        return true;
    }

    /** Called by the owning worker after the runtime configuration barrier.
     * Lowering a ceiling stops reposting higher slots; their real completions
     * still return normally. No cancellation or buffer remapping is needed. */
    void credits(unsigned rx, unsigned tx) { rx_credits_ = rx; tx_credits_ = tx; }

    uint64_t received() const { return received_; }
    uint64_t transmitted() const { return transmitted_; }

    bool idle_tx() const {
        for (const auto& lease : leases_[0])
            if (lease.live)
                return false;
        return true;
    }

    // The owner calls pump() before it parks or enters a configuration barrier.
    // IPv6 output and link-control packets can therefore share its SQ doorbell.
    void begin_batch() { batching_ = true; }

    /** Submit a bounded owner-generated link control frame through the same
     * TX leases. A full queue leaves the caller's action pending. */
    bool control_output(Bytes frame, bool& submitted) {
        submitted = false;
        if (stopping_ || !frame.data || frame.size < 14 || frame.size > 1514)
            return false;
        for (unsigned slot = 0; slot < tx_credits_; ++slot) {
            if (leases_[0][slot].live)
                continue;
            memcpy(data_[0] + slot * 2048, frame.data, frame.size);
            if (!submit(0, slot, unsigned(frame.size)))
                return false;
            submitted = true;
            if (!batching_) return client_.kick();
            kick_pending_ = true;
            return true;
        }
        return true;
    }

    /** Configuration gate has stopped all producers. Consume real CQEs and
     * drop RX while paused; no SQ submission or invented completion is allowed. */
    bool quiesce() {
        if (!collect(nullptr)) return false;
        return client_.kick();
    }

    bool pump(Owner& owner, uint64_t now, bool* progress = nullptr) {
        const uint64_t before = submitted_[0] + submitted_[1] + consumed_[0] + consumed_[1];
        if (stopping_) return false;
        owner.tick(now); // Age caches before newly received packets refresh them.
        if (!collect(&owner)) return false;
        if (idle_tx())
            owner.transmit_quiescent(now);
        owner.tick(now);
        for (unsigned slot = 0; slot < rx_credits_; ++slot)
            if (!leases_[1][slot].live && !submit(1, slot, 1514))
                return false;
        for (unsigned slot = 0; slot < tx_credits_; ++slot)
            if (!leases_[0][slot].live && owner.output()) {
                const auto* frame = owner.output();
                memcpy(data_[0] + slot * 2048, frame->bytes, frame->size);
                if (!submit(0, slot, unsigned(frame->size)))
                    return false;
                owner.output_done();
            }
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
        for (unsigned slot = 0; slot < 16; ++slot)
            if (leases_[1][slot].live) {
                const nic::Cancel cancel{leases_[1][slot].request, 0};
                const int error =
                    client_.rpc(1, nic::ControlOperation::cancel, &cancel, sizeof(cancel));
                if (error && error != EALREADY)
                    return false;
            }
        const auto deadline = nic::Client::now() + 5000000000;
        for (;;) {
            if (!collect(nullptr) || !client_.kick())
                return false;
            bool live = false;
            for (const auto& lane : leases_)
                for (const auto& lease : lane)
                    live |= lease.live;
            if (!live)
                break;
            if (!client_.notified(deadline))
                return false;
        }
        for (unsigned lane = 0; lane < 2; ++lane) {
            nic::Cancel fence{submitted_[lane], 0};
            if (client_.rpc(lane, nic::ControlOperation::drain, &fence, sizeof(fence)))
                return false;
            for (unsigned slot = 0; slot < 16; ++slot) {
                nic::RegisterBuffer buffer{slot + 1, 0, 0, 0, 0};
                if (client_.rpc(lane, nic::ControlOperation::unregister_buffer, &buffer,
                                sizeof(buffer)))
                    return false;
            }
            munmap(data_[lane], 32768);
            data_[lane] = nullptr;
        }
        return true;
    }
};
}
