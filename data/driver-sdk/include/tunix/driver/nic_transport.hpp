// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <unistd.h>
#include "protocol.hpp"
#include "nic_mappings.hpp"
#include "nic_ring.hpp"
#include "nic_control.hpp"
#include <sys/socket.h>
#include <stdlib.h>
#include <string.h>
#include <new>
#include <time.h>

namespace raw_nic {
/** Single driver owner; control admission is fallible, the packet path allocates
 * nothing. DMA always uses the private granted arena, never peer shared pages.
 * The outer dispatcher supplies IRQ/stop waits and retires the device on failure.
 */
class Transport {
    static constexpr unsigned scan_quantum = 16; // Fairness per turn, independent of lane depth.
    using Control = network::nic::Control;
    using Op = network::nic::ControlOperation;
    using Submission = network::nic::Submission;
    using Ring = network::nic::Ring;

    bool tso_allowed_{};

    struct Lane {
        unsigned stride = network::nic::packet_stride;
        network::nic::Mappings mappings;
        network::nic::Buffers buffers;
        Ring::Ledger ledger;
        Ring ring;
        network::nic::ControlDecoder decoder;

        struct Buffer {
            uint32_t id{};
            uint64_t object{};
            uint8_t* address{};
            uint64_t offset{}, extent{};
            uint32_t bytes{};
        };

        network::nic::LaneArray<Buffer> memory;

        // Admission validates strictly increasing IDs. Its FIFO is already
        // the desired dispatch order. Only explicit cancellation searches it.
        network::nic::LaneArray<Submission> queued;
        unsigned head{}, count{}, in_flight{}, bank_slots{};
        bool individual{}, bank_mode{};

        Submission& at(unsigned n) {
            return queued[(head + n) & (queued.size() - 1)];
        }

        void pop() {
            head = (head + 1) & (queued.size() - 1);
            --count;
        }

        bool remove(uint64_t id) {
            for (unsigned i = 0; i < count; ++i) {
                if (at(i).request != id)
                    continue;
                for (unsigned j = i + 1; j < count; ++j)
                    at(j - 1) = at(j);
                --count;
                return true;
            }
            return false;
        }

        uint64_t last{};
        bool closing{}, draining{}, sealed{};
        uint64_t fence{};

        Lane(network::nic::Mappings maps)
            : mappings(maps), buffers(maps.value.entries),
              ledger(maps.identity(), network::nic::Operation(maps.value.direction), max_frame,
                     buffers, maps.value.entries),
              ring(ledger, {maps.submissions(), maps.cursor(1), maps.cursor(2), maps.completions(),
                            maps.cursor(4), maps.cursor(5)}),
              decoder(maps.identity()), memory(maps.value.entries), queued(maps.value.entries) {}

        Buffer* buffer(uint32_t id) {
            if (id && memory[(id - 1) & (memory.size() - 1)].id == id)
                return &memory[(id - 1) & (memory.size() - 1)];
            for (auto& b : memory)
                if (b.id == id)
                    return &b;
            return nullptr;
        }

        // A dense bank owns its whole object. Enrollment cost follows mapped
        // banks, even when thousands of packet slots are available or unfunded.
        bool overlaps(uint64_t object, uint64_t offset, uint64_t end) const {
            for (unsigned first = 0; first < bank_slots;) {
                const auto& bank = memory[first];
                if (bank.object == object)
                    return true;
                first += bank.bytes / stride;
            }
            if (individual)
                for (const auto& b : memory)
                    if (b.id && b.object == object && offset < b.offset + b.extent &&
                        b.offset < end)
                        return true;
            return false;
        }

        bool busy() const {
            return count || in_flight;
        }

        ~Lane() {
            for (auto& b : memory)
                if (b.bytes)
                    munmap(b.address, b.bytes);
            mappings.release();
        }
    };

    Lane* lanes_[2]{};
    Control reply_{};
    network::nic::Statistics statistics_{};
    Lane* deferred_{};
    bool reply_pending_{}, notify_{};
    uint64_t instance_;
    tunix::service::DirectionalEvent notification_;

    void destroy(Lane*& lane) {
        if (!lane)
            return;
        if (lane == lanes_[1])
            blocked_since = 0;
        if (lane == lanes_[0])
            notification_.bind(nullptr, nullptr);
        lane->ledger.close();
        lane->ledger.reclaim_retired(); // Outer loop has proved no outstanding private DMA.
        lane->~Lane();
        free(lane);
        lane = nullptr;
    }

    void respond(Control request, int error) {
        request.flags = 1;
        request.error = error;
        request.payload_bytes = 0;
        reply_ = request;
        reply_pending_ = true;
    }

public:
    void allow_tso(bool allowed) {
        tso_allowed_ = allowed;
    }

    explicit Transport(uint64_t instance) : instance_(instance) {}

    Transport(const Transport&) = delete;
    Transport& operator=(const Transport&) = delete;

    /// Only after the outer device owner proves grant retirement. No callback,
    /// timeout or peer-supplied CLOSE may substitute for that proof.
    void retired() {
        deferred_ = nullptr;
        for (auto& lane : lanes_)
            destroy(lane);
        reply_pending_ = notify_ = false;
    }

    tunix::service::DirectionalEvent& notification() {
        return notification_;
    }

    void capture() {
        if (notification_.active())
            notification_.capture();
    }

    bool active() const {
        return lanes_[0] || lanes_[1];
    }

    bool output() const {
        return reply_pending_ || notify_;
    }

    bool input() const {
        return !reply_pending_;
    }

    uint64_t tx{}, rx{}, dropped{};
    // Low bit enables sampling; a new epoch discards unfinished observations.
    uint64_t measure_rx{}, sampled_epoch{}, blocked_since{}, latency_bins[8]{}, max_blocked_ns{};

    static uint64_t sample_time() {
        timespec t{};
        return clock_gettime(CLOCK_MONOTONIC, &t) ? 0 : uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }

    void end_starvation() {
        const auto now = sample_time();
        if (now >= blocked_since) {
            const auto ns = now - blocked_since;
            unsigned bin = 0;
            while (bin < 7 && ns >= (8000ull << (2 * bin)))
                ++bin;
            __atomic_fetch_add(&latency_bins[bin], 1ull, __ATOMIC_RELAXED);
            if (ns > __atomic_load_n(&max_blocked_ns, __ATOMIC_RELAXED))
                __atomic_store_n(&max_blocked_ns, ns, __ATOMIC_RELAXED);
        }
        blocked_since = 0;
    }

    uint64_t rx_blocked{}, full_blocked{}, full_funded{}; // Atomic advisory scan counts.
    unsigned peak_tx{};

    bool flush(int fd) {
        if (reply_pending_) {
            uint8_t wire[sizeof(reply_) + sizeof(statistics_)];
            memcpy(wire, &reply_, sizeof(reply_));
            if (reply_.payload_bytes)
                memcpy(wire + sizeof(reply_), &statistics_, sizeof(statistics_));
            const auto length = sizeof(reply_) + reply_.payload_bytes;
            const auto sent = send(fd, wire, length, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent < 0 && (errno == EAGAIN || errno == EINTR))
                return true;
            if (sent != ssize_t(length))
                return false;
            reply_pending_ = false;
        }
        if (notify_ && notification_.active()) {
            if (notification_.publish())
                return false;
            notify_ = false;
        }
        if (notify_) {
            const char byte = 0;
            const auto sent = send(fd, &byte, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent < 0 && (errno == EAGAIN || errno == EINTR))
                return true;
            if (sent != 1)
                return false;
            notify_ = false;
        }
        return true;
    }

    /// Borrows received descriptors for this call. The caller closes every received FD, including on error.
    bool control(int fd, const uint8_t* wire, size_t bytes, const int* handles, unsigned count) {
        if (bytes == 1 && !wire[0] && !count)
            return true; // Coalescible scan hint, no authority.
        if (!input() || deferred_ || bytes < sizeof(Control))
            return false;
        Control header{};
        memcpy(&header, wire, sizeof(header));
        if (header.identity.driver_instance != instance_ || header.identity.queue < 1 ||
            header.identity.queue > 2)
            return false;
        auto*& lane = lanes_[header.identity.queue - 1];
        const bool fresh = !lane;
        if (lane && header.operation == Op::setup)
            return false;
        if (!lane) {
            if (header.operation != Op::setup || count)
                return false;
            network::nic::Mappings maps;
            if (maps.attach(fd, header.identity.attachment)) {
                respond(header, errno);
                return true;
            }
            if (maps.value.entries < network::nic::min_entries ||
                maps.value.entries > network::nic::max_entries ||
                (maps.value.entries & (maps.value.entries - 1)) ||
                maps.value.direction != header.identity.queue || maps.value.driver != instance_) {
                maps.release();
                return false;
            }
            void* storage = malloc(sizeof(Lane));
            if (!storage) {
                maps.release();
                respond(header, ENOMEM);
                return true;
            }
            lane = new (storage) Lane(maps);
            if (lane->ledger.closed() || !lane->memory.size() || !lane->queued.size()) {
                lane->~Lane();
                free(lane);
                lane = nullptr;
                respond(header, ENOMEM);
                return true;
            }
        }
        network::nic::ControlDecoder::Request request;
        if (!lane->decoder.decode(wire, bytes, count, request))
            return false;
        int error = 0;
        switch (header.operation) {
        case Op::setup:
            if (!fresh || request.setup.entries != lane->ledger.capacity() ||
                request.setup.direction != lane->mappings.value.direction ||
                request.setup.max_frame != max_frame ||
                request.setup.max_buffers != lane->buffers.capacity() || lane->last)
                return false;
            if (request.setup.features & network::nic::tcp4_segmentation) {
                if (!tso_allowed_ || request.setup.direction != 1)
                    return false;
                lane->ledger.enable_tso();
                lane->stride = network::nic::tso_stride;
            }
            if (request.setup.features & network::nic::shared_notifications)
                notification_.bind(lane->mappings.notice(2), lane->mappings.notice(1));
            break;
        case Op::register_bank: {
            const auto bank = request.bank;
            if (lane->closing || lane->draining || lane->individual ||
                bank.first != lane->bank_slots + 1 ||
                bank.count > lane->memory.size() - lane->bank_slots) {
                error = EINVAL;
                break;
            }
            tunix_nic_queue map{TUNIX_NIC_QUEUE_VERSION,
                                sizeof(map),
                                handles[0],
                                lane->mappings.value.direction,
                                0,
                                0,
                                0,
                                0,
                                {}};
            if (tunix_nic_queue_control(TU_NIC_BUFFER_MAP, &map)) {
                error = errno;
                break;
            }
            auto* base = reinterpret_cast<uint8_t*>(map.mapping[0]);
            if (map.entries != uint64_t(bank.count) * lane->stride)
                error = EINVAL;
            // A bank takes the whole object. Disallow aliases across directions
            // and legacy registrations under the same authority.
            for (auto* other : lanes_)
                if (other && other->overlaps(map.identity, 0, map.entries))
                    error = EEXIST;
            if (error || !lane->buffers.add_bank(bank, map.direction, map.identity, lane->stride)) {
                munmap(base, map.entries);
                if (!error)
                    error = EINVAL;
                break;
            }
            for (unsigned i = 0; i < bank.count; ++i) {
                const unsigned id = bank.first + i;
                lane->memory[id - 1] = {id,           map.identity,
                                        base,         size_t(i) * lane->stride,
                                        lane->stride, i ? 0u : map.entries};
            }
            lane->bank_slots += bank.count;
            lane->bank_mode = true;
            break;
        }
        case Op::unregister_bank: {
            const auto bank = request.bank;
            if (!bank.first || bank.first > lane->bank_slots ||
                bank.count != lane->bank_slots - bank.first + 1) {
                error = EINVAL;
                break;
            }
            auto& first = lane->memory[bank.first - 1];
            if (!first.bytes || first.bytes != size_t(bank.count) * lane->stride) {
                error = EINVAL;
                break;
            }
            error = lane->buffers.remove_bank(bank);
            if (!error) {
                munmap(first.address, first.bytes);
                for (unsigned i = bank.first - 1; i < lane->bank_slots; ++i)
                    lane->memory[i] = {};
                lane->bank_slots -= bank.count;
            }
            break;
        }
        case Op::register_buffer: {
            if (lane->bank_mode || lane->closing || lane->draining || !request.buffer.extent ||
                request.buffer.access != lane->mappings.value.direction) {
                error = EINVAL;
                break;
            }
            tunix_nic_queue mapping{TUNIX_NIC_QUEUE_VERSION,
                                    sizeof(mapping),
                                    handles[0],
                                    request.buffer.access,
                                    0,
                                    0,
                                    0,
                                    0,
                                    {}};
            if (tunix_nic_queue_control(TU_NIC_BUFFER_MAP, &mapping)) {
                error = errno;
                break;
            }
            auto* address = reinterpret_cast<uint8_t*>(mapping.mapping[0]);
            const auto offset = request.buffer.offset;
            if (offset > mapping.entries || request.buffer.extent > mapping.entries - offset)
                error = EINVAL;
            else
                for (auto* other : lanes_)
                    if (other &&
                        other->overlaps(mapping.identity, offset, offset + request.buffer.extent))
                        error = EEXIST;
            if (!error)
                error = lane->buffers.add(request.buffer, mapping.identity, mapping.entries);
            if (error) {
                munmap(address, mapping.entries);
                break;
            }
            lane->individual = true;
            for (auto& b : lane->memory)
                if (!b.id) {
                    b = {request.buffer.buffer, mapping.identity,      address,
                         request.buffer.offset, request.buffer.extent, mapping.entries};
                    break;
                }
            break;
        }
        case Op::unregister_buffer: {
            if (lane->bank_mode) {
                error = EINVAL; // A bank must be withdrawn as a unit.
                break;
            }
            error = lane->buffers.remove(request.buffer.buffer);
            if (!error) {
                auto* b = lane->buffer(request.buffer.buffer);
                munmap(b->address, b->bytes);
                *b = {};
            }
            break;
        }
        case Op::cancel:
            error = lane->ring.cancel(request.cancel.target_request);
            if (!error) {
                if (!lane->remove(request.cancel.target_request))
                    return false;
                notify_ = true;
            }
            break;
        case Op::drain:
            lane->draining = true;
            lane->fence = request.cancel.target_request;
            if (lane->fence < lane->last)
                return false;
            deferred_ = lane;
            reply_ = header;
            return true;
        case Op::query:
            statistics_ = {tx, rx, dropped, peak_tx};
            respond(header, 0);
            reply_.payload_bytes = sizeof(statistics_);
            return true;
        case Op::close:
            lane->closing = true;
            deferred_ = lane;
            reply_ = header;
            return true;
        default:
            return false;
        }
        respond(header, error);
        return true;
    }

    /// Advance one owner turn and batch doorbells. A saturated scan needs another turn before parking.
    template <class HardwareQueue> bool tick(HardwareQueue& hardware, bool& saturated) {
        typename HardwareQueue::Result result;
        while (hardware.reap(result)) {
            auto* lane = lanes_[0];
            if (!lane || !lane->in_flight ||
                !lane->ring.complete(result.request, result.error ? EIO : 0,
                                     result.error ? 0 : result.length, true))
                return false;
            --lane->in_flight;
            ++tx;
            notify_ = true;
        }
        if (hardware.failed())
            return false;
        for (auto* lane : lanes_) {
            if (!lane)
                continue;
            if (!lane->ring.acknowledge())
                return false;
            if (!lane->closing && !lane->sealed) {
                for (unsigned budget = 0; budget < scan_quantum; ++budget) {
                    if (lane->draining && lane->last == lane->fence)
                        break;
                    Submission submission;
                    const auto state = lane->ring.poll(submission);
                    if (state == Ring::Poll::empty || state == Ring::Poll::pressure)
                        break;
                    if (state != Ring::Poll::accepted)
                        return false;
                    if (lane->count == lane->queued.size())
                        return false;
                    lane->at(lane->count++) = submission;
                    lane->last = submission.request;
                    saturated |= budget + 1 == scan_quantum;
                }
            }
            if (lane->closing) {
                while (lane->count) {
                    if (lane->ring.cancel(lane->at(0).request))
                        return false;
                    lane->pop();
                    notify_ = true;
                }
            } else if (lane == lanes_[0]) {
                while (lane->count && hardware.pending() < hardware.capacity()) {
                    const auto& next = lane->at(0);
                    if (!hardware.room(next.length, unsigned(next.reserved[0])))
                        break;
                    auto* b = lane->buffer(next.buffer);
                    if (!b || !lane->ledger.commit(next.request) ||
                        !hardware.submit(next.request, b->address + b->offset + next.offset,
                                         next.length, unsigned(next.reserved[0])))
                        return false;
                    lane->pop();
                    ++lane->in_flight;
                    if (hardware.pending() > peak_tx)
                        peak_tx = hardware.pending();
                }
            }
        }
        for (unsigned budget = 0; budget < scan_quantum; ++budget) {
            auto* lane = lanes_[1];
            auto* next = lane && !lane->closing && lane->count ? &lane->at(0) : nullptr;
            // A live consumer may temporarily exhaust its posted RX credits.
            // Keep completed frames in the private DMA ring until it reposts,
            // instead of draining and discarding the remainder of a TCP burst.
            // Absent/closing lanes still drain: peer loss cannot pin teardown.
            const auto epoch =
                !budget ? __atomic_load_n(&measure_rx, __ATOMIC_RELAXED) : sampled_epoch;
            if (epoch != sampled_epoch || !lane || lane->closing)
                blocked_since = 0;
            sampled_epoch = epoch;
            if (lane && !lane->closing && !budget && (epoch & 1)) {
                // Sample once after admitting posted credits, before descriptor
                // recycling. Repeated scans can observe the same hardware burst.
                if (!next && hardware.rx_ready()) {
                    __atomic_fetch_add(&rx_blocked, uint64_t(1), __ATOMIC_RELAXED);
                    if (!blocked_since)
                        blocked_since = sample_time();
                }
                if (hardware.rx_ready(true))
                    __atomic_fetch_add(next ? &full_funded : &full_blocked, uint64_t(1),
                                       __ATOMIC_RELAXED);
            }
            if (lane && !lane->closing && !next)
                break;
            // The ledger already checked a full-frame span for this RX credit.
            // Copy directly from private DMA while the driver owns the descriptor.
            auto* b = next ? lane->buffer(next->buffer) : nullptr;
            if (next && !b)
                return false;
            uint8_t discard[max_frame];
            auto* destination = b ? b->address + b->offset + next->offset : discard;
            unsigned length = 0;
            const auto received = hardware.receive(destination, length);
            if (received == HardwareQueue::Receive::empty)
                break;
            if (received != HardwareQueue::Receive::frame)
                return false;
            saturated |= budget + 1 == scan_quantum;
            if (!next) {
                ++dropped;
                continue;
            }
            if (blocked_since)
                end_starvation();
            if (!lane->ring.complete(next->request, 0, length))
                return false;
            lane->pop();
            ++rx;
            notify_ = true;
        }
        hardware.flush(); // Publish this bounded turn's TX and RX repost batches.
        if (deferred_) {
            auto* lane = deferred_;
            bool done = false;
            if (lane->closing)
                done = !lane->busy();
            else {
                if (!lane->sealed && lane->last == lane->fence) {
                    if (lane->ledger.seal(lane->fence))
                        return false;
                    lane->sealed = true;
                }
                done = lane->ledger.drained();
            }
            if (done) {
                const bool closing = lane->closing;
                deferred_ = nullptr;
                respond(reply_, 0);
                if (closing)
                    destroy(lanes_[lane->mappings.value.direction - 1]);
            }
        }
        return true;
    }
};
}
