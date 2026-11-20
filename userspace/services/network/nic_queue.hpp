#pragma once
#include "nic_contract.hpp"
#include <errno.h>

namespace network::nic {

/** Private registration table for one admitted attachment, shared by its RX/TX
 * queues. One owner serializes all calls; remote commands must use owner lanes.
 * object is a trusted backing-object identity supplied by enrollment, never an FD
 * or peer-selected integer. The caller retains that backing until remove succeeds.
 * This layer validates geometry/lifetime; it grants no mapping or DMA authority.
 */
template <unsigned Capacity> class Buffers {
    static_assert(Capacity > 0);

public:
    struct Entry {
        uint64_t object{}, offset{}, extent{};
        uint32_t id{}, access{};
        bool busy{};
    };

    Buffers() = default;
    Buffers(const Buffers&) = delete;
    Buffers& operator=(const Buffers&) = delete;

    int add(const RegisterBuffer& request, uint64_t object, uint64_t object_size) {
        if (!object || !request.buffer || request.buffer <= last_id_ || request.reserved ||
            (request.access != 1 && request.access != 2) || !request.extent ||
            request.offset > object_size || request.extent > object_size - request.offset)
            return EINVAL;
        Entry* free = nullptr;
        for (auto& entry : entries_) {
            if (!entry.id) {
                free = &entry;
                continue;
            }
            // Both intervals have already been checked against the backing size.
            if (entry.object == object && request.offset < entry.offset + entry.extent &&
                entry.offset < request.offset + request.extent)
                return EEXIST;
        }
        if (!free)
            return ENOSPC;
        *free = {object, request.offset, request.extent, request.buffer, request.access, false};
        last_id_ = request.buffer;
        return 0;
    }

    int remove(uint32_t id) {
        auto* entry = find(id);
        if (!entry)
            return ENOENT;
        if (entry->busy)
            return EBUSY;
        *entry = {};
        return 0;
    }

    const Entry* inspect(uint32_t id) const {
        for (const auto& entry : entries_)
            if (id && entry.id == id)
                return &entry;
        return nullptr;
    }

private:
    template <unsigned, unsigned> friend class Queue;

    Entry* find(uint32_t id) {
        for (auto& entry : entries_)
            if (id && entry.id == id)
                return &entry;
        return nullptr;
    }

    Entry entries_[Capacity]{};
    uint32_t last_id_{};
};

/** Single-owner private NIC ledger, fed only private snapshots of wire records.
 * Each accepted request reserves both a request slot and a terminal CQ credit.
 * Buffer ownership lasts through CQ consumption, not merely hardware completion.
 * Closing/malformed input seals admission but never proves DMA/CPU retirement.
 * The enclosing transport must retain this ledger and registrations on uncertainty.
 *
 * CQ positions are local publication tickets, not user-controlled slot IDs. Write
 * the returned CQE to its ring slot, then release-publish the returned cursor.
 * Call acknowledge only with an acquired, privately validated consumer snapshot.
 */
template <unsigned Entries, unsigned BufferCount> class Queue {
    static_assert(Entries >= min_entries && Entries <= max_entries && !(Entries & (Entries - 1)));

public:
    enum class Admission { accepted, pressure, closed, malformed };

    Queue(Identity identity, Operation direction, uint32_t max_frame, Buffers<BufferCount>& buffers,
          uint64_t origin = 0)
        : identity_(identity), direction_(direction), max_frame_(max_frame), buffers_(buffers),
          produced_(origin), consumed_(origin) {
        closed_ = !identity.driver_instance || !identity.attachment || !identity.queue ||
                  (direction != Operation::transmit && direction != Operation::receive_post) ||
                  max_frame < 60 || max_frame > 1514;
    }

    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;

    bool matches(Identity identity) const {
        return identity.driver_instance == identity_.driver_instance &&
               identity.attachment == identity_.attachment && identity.queue == identity_.queue;
    }

    /// Failure never partially consumes a submission or releases its bytes.
    Admission admit(const Submission& request) {
        if (closed_ || sealed_)
            return Admission::closed;
        if (used_ == Entries)
            return Admission::pressure;
        auto* buffer = buffers_.find(request.buffer);
        if (!request.request || request.request <= last_request_ || !request.lease ||
            request.lease <= last_lease_ || request.operation != direction_ || request.flags ||
            request.reserved[0] || request.reserved[1] || request.reserved[2] || !buffer ||
            buffer->busy || buffer->access != static_cast<uint32_t>(direction_) ||
            request.offset > buffer->extent || request.length > buffer->extent - request.offset ||
            (direction_ == Operation::transmit ? request.length < 60 || request.length > max_frame_
                                               : request.length < max_frame_)) {
            closed_ = true;
            return Admission::malformed;
        }
        // Sequential request IDs usually identify a free slot immediately.
        // Sparse IDs and long-held older credits use bounded linear probing.
        for (unsigned i = 0; i < Entries; ++i) {
            auto& slot = slots_[(request.request + i) & (Entries - 1)];
            if (slot.state != State::free)
                continue;
            slot.request = request;
            slot.state = State::queued;
            buffer->busy = true;
            ++used_;
            last_request_ = request.request;
            last_lease_ = request.lease;
            return Admission::accepted;
        }
        // used_ and the private slot table are updated together by this owner.
        closed_ = true;
        return Admission::malformed;
    }

    /// Call immediately before hardware commitment. Cancellation cannot win after
    /// this transition; a failed/uncertain doorbell requires normal retirement.
    bool commit(uint64_t request) {
        auto* slot = find(request);
        if (closed_ || !slot || slot->state != State::queued)
            return false;
        slot->state = State::committed;
        return true;
    }

    /// Cancel selects a pending request, but its buffer stays held until its CQE
    /// is consumed. A control reply alone never transfers ownership back.
    int cancel(uint64_t request, Completion& result, uint64_t& cursor) {
        auto* slot = find(request);
        if (!slot)
            return ENOENT;
        if (slot->state != State::queued)
            return EALREADY;
        return terminal(*slot, ECANCELED, 0, result, cursor) ? 0 : EIO;
    }

    /// Driver calls only after proving all CPU/device access for this request
    /// ended. Invalid completion lengths close the queue and retain every lease.
    bool complete(uint64_t request, uint32_t error, uint32_t length, Completion& result,
                  uint64_t& cursor, bool require_committed = false) {
        auto* slot = find(request);
        if (!slot || (slot->state != State::committed && (require_committed || slot->state != State::queued)))
            return false;
        if ((error && length) ||
            (!error && (length < 60 || length > max_frame_ ||
                        (direction_ == Operation::transmit && length != slot->request.length)))) {
            closed_ = true;
            return false;
        }
        return terminal(*slot, error, length, result, cursor);
    }

    /// Consuming a CQE returns its request credit and permits buffer reuse.
    /// Unsigned distance handles cursor wrap; backward/overrun input closes.
    bool acknowledge(uint64_t cursor) {
        const auto count = cursor - consumed_;
        if (count > produced_ - consumed_) {
            closed_ = true;
            return false;
        }
        while (consumed_ != cursor) {
            auto& slot = slots_[completed_[consumed_ & (Entries - 1)]];
            release(slot);
            ++consumed_;
        }
        return true;
    }

    /// The transport consumes the sealed SQ fence before invoking this method.
    /// No new work follows; CQ draining must continue while waiting for drain.
    int seal(uint64_t fence) {
        if (closed_ || fence != last_request_)
            return EINVAL;
        sealed_ = true;
        return 0;
    }

    bool drained() const {
        return sealed_ && !used_;
    }

    bool closed() const {
        return closed_;
    }

    unsigned outstanding() const {
        return used_;
    }

    uint64_t producer() const {
        return produced_;
    }

    void close() {
        closed_ = true;
    }

    /// Only the trusted transport calls this AFTER observable closure, joined CPU
    /// users and successful device retirement. Never use it for timeout recovery.
    /// On failed retirement do not call it: keep the ledger and backing retained.
    bool reclaim_retired() {
        if (!closed_)
            return false;
        for (auto& slot : slots_)
            if (slot.state != State::free)
                release(slot);
        consumed_ = produced_;
        return true;
    }

private:
    enum class State { free, queued, committed, terminal };

    struct Slot {
        Submission request{};
        State state{State::free};
    };

    Slot* find(uint64_t request) {
        for (unsigned i = 0; i < Entries; ++i) {
            auto& slot = slots_[(request + i) & (Entries - 1)];
            if (slot.state != State::free && slot.request.request == request) return &slot;
        }
        return nullptr;
    }

    bool terminal(Slot& slot, uint32_t error, uint32_t length, Completion& result,
                  uint64_t& cursor) {
        if (produced_ - consumed_ >= Entries)
            return false;
        const auto& request = slot.request;
        result = {request.request, request.cookie, request.lease, request.buffer, length, error, 0,
                  {0, 0, 0}};
        completed_[produced_ & (Entries - 1)] = unsigned(&slot - slots_);
        slot.state = State::terminal;
        cursor = ++produced_;
        return true;
    }

    void release(Slot& slot) {
        buffers_.find(slot.request.buffer)->busy = false;
        slot.state = State::free;
        --used_;
    }

    const Identity identity_;
    const Operation direction_;
    const uint32_t max_frame_;
    Buffers<BufferCount>& buffers_;
    Slot slots_[Entries]{};
    unsigned completed_[Entries]{}, used_{};
    uint64_t produced_, consumed_, last_request_{}, last_lease_{};
    bool closed_{}, sealed_{};
};
}
