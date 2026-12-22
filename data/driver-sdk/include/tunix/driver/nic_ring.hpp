// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "nic_queue.hpp"

namespace network::nic {
/** Driver-side view of an already enrolled SQ/CQ mapping set. Enrollment must
 * prove geometry, disjoint objects, page ownership and no writable aliases before
 * construction. No raw peer pointer or handle may establish this view by itself.
 * All calls use the same owner as Queue/Buffers. No callbacks, waits or allocation.
 */
class Ring {
public:
    using Ledger = Queue;
    enum class Poll { accepted, empty, pressure, closed, malformed };

    struct View {
        const Submission* submissions;
        const Cursor* submit_producer;
        Cursor* submit_consumer;
        Completion* completions;
        Cursor* complete_producer;
        const Cursor* complete_consumer;
    };

    /// Fresh rings start at zero. origin is only for wrap qualification and must
    /// match every cursor and the private ledger; never reset live mappings.
    Ring(Ledger& ledger, View view, uint64_t origin = 0)
        : ledger_(ledger), view_(view), consumed_(origin), observed_(origin), published_(origin) {}

    Ring(const Ring&) = delete;
    Ring& operator=(const Ring&) = delete;

    /// Takes exactly one private SQ snapshot. Output is usable only on accepted.
    /// Admission pressure leaves the shared slot unconsumed and its bytes owned
    /// by the driver side of the protocol until CQ completion or safe retirement.
    Poll poll(Submission& result) {
        if (ledger_.closed())
            return Poll::closed;
        uint64_t producer;
        if (!cursor(*view_.submit_producer, producer) ||
            producer - observed_ > ledger_.capacity() - (observed_ - consumed_)) {
            ledger_.close();
            return Poll::malformed;
        }
        observed_ = producer;
        // A peer may consume a CQE and immediately repost that buffer. Observe
        // CQ consumption AFTER acquiring SQ publication: otherwise a stale CQ
        // sample can misclassify a legitimate repost as a duplicate live lease.
        if (!acknowledge())
            return Poll::malformed;
        if (producer == consumed_)
            return Poll::empty;
        Submission request;
        // Byte atomics make the host race harness well-defined even when a
        // hostile producer mutates a published record. Only this copy is parsed.
        const auto* from = reinterpret_cast<const uint8_t*>(
            &view_.submissions[consumed_ & (ledger_.capacity() - 1)]);
        auto* to = reinterpret_cast<uint8_t*>(&request);
        for (unsigned i = 0; i < sizeof(request); ++i)
            to[i] = __atomic_load_n(from + i, __ATOMIC_RELAXED);
        switch (ledger_.admit(request)) {
        case Ledger::Admission::accepted:
            result = request;
            __atomic_store_n(&view_.submit_consumer->sequence, ++consumed_, __ATOMIC_RELEASE);
            return Poll::accepted;
        case Ledger::Admission::pressure:
            return Poll::pressure;
        case Ledger::Admission::closed:
            return Poll::closed;
        case Ledger::Admission::malformed:
            return Poll::malformed;
        }
        ledger_.close();
        return Poll::malformed;
    }

    bool acknowledge() {
        uint64_t consumer;
        if (!cursor(*view_.complete_consumer, consumer) || !ledger_.acknowledge(consumer)) {
            ledger_.close();
            return false;
        }
        return true;
    }

    bool complete(uint64_t request, uint32_t error, uint32_t length,
                  bool require_committed = false) {
        Completion result;
        uint64_t next;
        if (!ledger_.complete(request, error, length, result, next, require_committed))
            return false;
        publish(result, next);
        return true;
    }

    int cancel(uint64_t request) {
        Completion result;
        uint64_t next;
        const auto error = ledger_.cancel(request, result, next);
        if (!error)
            publish(result, next);
        return error;
    }

private:
    static bool cursor(const Cursor& source, uint64_t& sequence) {
        sequence = __atomic_load_n(&source.sequence, __ATOMIC_ACQUIRE);
        for (const auto& value : source.reserved)
            if (__atomic_load_n(&value, __ATOMIC_RELAXED))
                return false;
        return true;
    }

    void publish(const Completion& result, uint64_t next) {
        // The ledger reserved this CQ slot before accepting the request. A peer
        // changing its cursor cannot make us overwrite any unacknowledged slot.
        view_.completions[published_ & (ledger_.capacity() - 1)] = result;
        published_ = next;
        __atomic_store_n(&view_.complete_producer->sequence, next, __ATOMIC_RELEASE);
    }

    Ledger& ledger_;
    const View view_;
    uint64_t consumed_, observed_, published_;
};
}
