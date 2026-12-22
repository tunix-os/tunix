// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/nic_ring.hpp"
#include "userspace/services/network/nic_control.hpp"
#include "userspace/services/network/nic_receive_target.hpp"
#include <assert.h>
#include <stdio.h>
#include <pthread.h>

namespace {
using namespace network::nic;
using Registry = Buffers;
using Ledger = Queue;
using Admission = Ledger::Admission;
constexpr Identity identity{7, 11, 19};

Submission submission(unsigned id, uint64_t request, Operation operation = Operation::transmit) {
    return {request,   request + 100,
            request,   id,
            0,         operation == Operation::transmit ? 60u : 1514u,
            operation, 0,
            {0, 0, 0}};
}

void populate(Registry& buffers, unsigned count, unsigned access = 1) {
    for (unsigned i = 1; i <= count; ++i)
        assert(!buffers.add({i, access, 0, 2048, 0}, i, 2048));
}

void control() {
    // Deliberately unaligned wire storage; decoder takes private, typed copies.
    uint8_t storage[sizeof(Control) + sizeof(Setup) + 2]{};
    auto* wire = storage + 1;
    Control header{version, ControlOperation::setup, 0, 1, identity, sizeof(Setup), 0, {0, 0}};
    Setup setup{16, 1, 1514, 16, 0, 0};
    memcpy(wire, &header, sizeof(header));
    memcpy(wire + sizeof(header), &setup, sizeof(setup));
    ControlDecoder::Request decoded;
    ControlDecoder decoder(identity);
    assert(decoder.decode(wire, sizeof(header) + sizeof(setup), 0, decoded));
    assert(decoded.setup.entries == 16 && decoded.header.request == 1);
    assert(!decoder.decode(wire, sizeof(header) + sizeof(setup), 0, decoded) && decoder.closed());
    for (unsigned fault = 0; fault < 10; ++fault) {
        ControlDecoder bad(identity);
        auto damaged = header;
        unsigned handles = 0;
        size_t bytes = sizeof(header) + sizeof(setup);
        switch (fault) {
        case 0:
            damaged.identity.driver_instance++;
            break;
        case 1:
            damaged.identity.attachment++;
            break;
        case 2:
            damaged.identity.queue++;
            break;
        case 3:
            damaged.flags = 1;
            break;
        case 4:
            damaged.reserved[1] = 1;
            break;
        case 5:
            handles = 7;
            break;
        case 6:
            ++bytes;
            break;
        case 7:
            --bytes;
            break;
        case 8:
            damaged.operation = static_cast<ControlOperation>(99);
            break;
        case 9:
            damaged.error = EIO;
            break;
        }
        memcpy(wire, &damaged, sizeof(damaged));
        assert(!bad.decode(wire, bytes, handles, decoded) && bad.closed());
    }
    ControlDecoder empty_drain(identity);
    header.operation = ControlOperation::drain;
    header.payload_bytes = sizeof(Cancel);
    Cancel fence{};
    memcpy(wire, &header, sizeof(header));
    memcpy(wire + sizeof(header), &fence, sizeof(fence));
    assert(empty_drain.decode(wire, sizeof(header) + sizeof(fence), 0, decoded));
    assert(!decoded.cancel.target_request);
    header.operation = ControlOperation::close;
    header.payload_bytes = 0;
    header.request = UINT64_MAX;
    memcpy(wire, &header, sizeof(header));
    assert(empty_drain.decode(wire, sizeof(header), 0, decoded));
    header.request = 2;
    memcpy(wire, &header, sizeof(header));
    assert(!empty_drain.decode(wire, sizeof(header), 0, decoded));
}

void registration() {
    Registry buffers{32};
    assert(!buffers.add({1, 1, 0, 2048, 0}, 99, 4096));
    assert(buffers.add({2, 2, 1024, 2048, 0}, 99, 4096) == EEXIST);
    assert(!buffers.add({2, 2, 2048, 2048, 0}, 99, 4096));
    assert(buffers.add({3, 1, UINT64_MAX, 2, 0}, 100, UINT64_MAX) == EINVAL);
    assert(buffers.add({3, 1, 0, 0, 0}, 100, 4096) == EINVAL);
    assert(buffers.add({3, 1, 0, 1, 1}, 100, 4096) == EINVAL);
    assert(!buffers.remove(1));
    assert(buffers.add({1, 1, 0, 2048, 0}, 99, 4096) == EINVAL);
    assert(!buffers.add({3, 1, 0, 2048, 0}, 99, 4096));
    assert(buffers.remove(1) == ENOENT);
}

void credits() {
    Registry buffers{32};
    populate(buffers, 17);
    Ledger ledger(identity, Operation::transmit, 1514, buffers, 16, UINT64_MAX - 7);
    for (unsigned i = 1; i <= 16; ++i)
        assert(ledger.admit(submission(i, i)) == Admission::accepted);
    assert(ledger.admit(submission(17, 17)) == Admission::pressure);
    Completion result{};
    uint64_t cursor{};
    for (unsigned i = 16; i; --i) {
        assert(ledger.commit(i));
        assert(ledger.complete(i, 0, 60, result, cursor));
        assert(result.request == i && result.lease == i && result.cookie == i + 100 &&
               result.buffer == i && result.length == 60 && !result.error && !result.flags);
        assert(buffers.remove(i) == EBUSY);
        assert(!ledger.complete(i, 0, 60, result, cursor));
    }
    assert(ledger.admit(submission(17, 17)) == Admission::pressure);
    assert(ledger.acknowledge(cursor) && !ledger.outstanding());
    assert(ledger.admit(submission(17, 17)) == Admission::accepted);
    assert(!ledger.seal(17) && !ledger.drained());
    assert(ledger.admit(submission(1, 18)) == Admission::closed);
    assert(!ledger.cancel(17, result, cursor) && result.error == ECANCELED && !result.length);
    assert(ledger.acknowledge(cursor) && ledger.drained());
    for (unsigned i = 1; i <= 17; ++i)
        assert(!buffers.remove(i));
}

void adaptive_receive_target() {
    ReceiveTarget shallow_rx(min_entries);
    TransmitTarget shallow_tx(min_entries);
    assert(shallow_rx.slots() == min_entries && shallow_tx.slots() == min_entries);
    shallow_rx.configure(1);
    shallow_rx.configure(0);
    shallow_rx.observe(0, min_entries, min_entries);
    assert(shallow_rx.slots() == min_entries && shallow_rx.deadline() == UINT64_MAX);

    ReceiveTarget rx(256);
    rx.observe(0, 3, 8);
    rx.observe(1, 0, 8); // Cancelled completions provide no frames.
    assert(rx.slots() == 8);
    rx.observe(ReceiveTarget::burst_ns, 1, 8); // Previous burst expired.
    assert(rx.slots() == 8);
    uint64_t now = ReceiveTarget::burst_ns + 1;
    rx.observe(now++, 3, 8); // Four arrivals, across two turns, before exhaustion.
    assert(rx.slots() == 16);
    for (unsigned funded = 16; funded < 256; funded *= 2) {
        rx.observe(now++, funded / 2, funded - 1);
        assert(rx.slots() == funded);
        rx.observe(now++, 1, funded);
        assert(rx.slots() == funded * 2);
    }
    // A sustained quarter-window burst keeps its headroom across a decay deadline.
    now = rx.deadline();
    rx.observe(now, 64, 256);
    rx.tick(now);
    assert(rx.slots() == 256 && rx.deadline() == now + ReceiveTarget::quiet_ns);
    rx.tick(rx.deadline() - 1);
    assert(rx.slots() == 256);
    for (unsigned expected = 128; expected >= 8; expected /= 2) {
        const auto expiry = rx.deadline();
        rx.observe(expiry, 1, rx.slots()); // Trickle traffic still permits reclamation.
        rx.tick(expiry);
        assert(rx.slots() == expected);
    }
    assert(rx.deadline() == UINT64_MAX);
    rx.configure(4096);
    assert(rx.slots() == 256);
    rx.configure(17);
    rx.observe(5, 17, 18);
    assert(rx.slots() == 17 && rx.deadline() == UINT64_MAX);
    rx.configure(0);
    rx.observe(now, 1, 8); // Fixed-mode samples must not seed AUTO.
    assert(rx.slots() == 8);
    TransmitTarget tx(256);
    tx.observe(now, 3, 4, true);
    assert(tx.slots() == 4);
    tx.observe(now, 4, 4, true);
    assert(tx.slots() == 8);
}

void negotiated_depth() {
    const unsigned depths[]{min_entries, 32, 64, 256, max_entries};
    for (const unsigned depth : depths) {
        Registry buffers(depth);
        Ledger ledger(identity, Operation::transmit, 1514, buffers, depth, UINT64_MAX - 8);
        const unsigned slots_per_bank = depth < 32 ? depth : 32;
        for (unsigned first = 1; first <= depth; first += slots_per_bank)
            assert(buffers.add_bank({first, slots_per_bank}, 1, first));
        for (unsigned id = 1; id <= depth; ++id)
            assert(ledger.admit(submission(id, id)) == Admission::accepted);
        const Bank tail{depth - slots_per_bank + 1, slots_per_bank};
        assert(buffers.remove_bank(tail) == EBUSY);
        Completion result{};
        uint64_t cursor{};
        for (unsigned id = depth; id; --id)
            assert(ledger.complete(id, 0, 60, result, cursor));
        assert(buffers.remove_bank(tail) == EBUSY);
        assert(ledger.acknowledge(cursor) && !buffers.remove_bank(tail));
        assert(buffers.add_bank(tail, 1, depth + 1));
        assert(ledger.admit(submission(depth, depth + 1)) == Admission::accepted);
    }
}

void cancellation_and_loss() {
    Registry buffers{32};
    populate(buffers, 3);
    Ledger ledger(identity, Operation::transmit, 1514, buffers, 16);
    Completion result{};
    uint64_t cursor{};
    assert(ledger.cancel(1, result, cursor) == ENOENT);
    assert(ledger.admit(submission(1, 1)) == Admission::accepted);
    assert(!ledger.cancel(1, result, cursor));
    assert(ledger.cancel(1, result, cursor) == EALREADY && !ledger.commit(1));
    assert(buffers.remove(1) == EBUSY);
    assert(ledger.admit(submission(2, 2)) == Admission::accepted && ledger.commit(2));
    assert(ledger.cancel(2, result, cursor) == EALREADY);
    assert(ledger.admit(submission(3, 3)) == Admission::accepted);
    // A bogus consumer cursor cannot authorize release of uncompleted requests.
    assert(!ledger.acknowledge(2) && ledger.closed());
    assert(ledger.outstanding() == 3 && buffers.remove(2) == EBUSY);
    assert(!ledger.commit(3));
    ledger.close();
    assert(buffers.remove(1) == EBUSY && buffers.remove(3) == EBUSY);
    // Model the separately proved device/CPU retirement gate, never a timeout.
    assert(ledger.reclaim_retired() && !ledger.outstanding());
    for (unsigned i = 1; i <= 3; ++i)
        assert(!buffers.remove(i));
}

void segmentation_admission() {
    for (unsigned trial = 0; trial < 4; ++trial) {
        Registry buffers{16};
        assert(buffers.add_bank({1, 2}, 1, 11, tso_stride));
        Ledger ledger(identity, Operation::transmit, 1514, buffers, 16);
        if (trial)
            ledger.enable_tso();
        auto sq = submission(1, 1);
        sq.flags = tcp4_segmentation;
        sq.length = trial == 2 ? tso_stride + 1 : 8192;
        sq.reserved[0] = trial == 1 ? 0 : 1400;
        if (trial != 3) {
            assert(ledger.admit(sq) == Admission::malformed);
            continue;
        }
        assert(ledger.admit(sq) == Admission::accepted && ledger.commit(1));
        Completion completion{};
        uint64_t cursor{};
        assert(ledger.complete(1, 0, sq.length, completion, cursor));
        assert(completion.length == sq.length && !completion.flags && ledger.acknowledge(cursor));
    }
}

void malformed() {
    for (unsigned fault = 0; fault < 12; ++fault) {
        Registry buffers{32};
        populate(buffers, 2);
        Ledger ledger(identity, Operation::transmit, 1514, buffers, 16);
        assert(ledger.admit(submission(1, 1)) == Admission::accepted);
        auto request = submission(2, 2);
        switch (fault) {
        case 0:
            request.request = 0;
            break;
        case 1:
            request.request = 1;
            break;
        case 2:
            request.lease = 0;
            break;
        case 3:
            request.lease = 1;
            break;
        case 4:
            request.buffer = 99;
            break;
        case 5:
            request.buffer = 1;
            break;
        case 6:
            request.offset = UINT32_MAX;
            break;
        case 7:
            request.length = 59;
            break;
        case 8:
            request.length = 1515;
            break;
        case 9:
            request.operation = Operation::receive_post;
            break;
        case 10:
            request.flags = 1;
            break;
        case 11:
            request.reserved[2] = 1;
            break;
        }
        assert(ledger.admit(request) == Admission::malformed);
        assert(ledger.closed() && ledger.outstanding() == 1 && buffers.remove(1) == EBUSY);
        assert(ledger.reclaim_retired());
    }
}

void receive_and_isolation() {
    Registry first(32), second(32);
    populate(first, 2, 2);
    populate(second, 2, 2);
    Ledger a(identity, Operation::receive_post, 1514, first, 16);
    Ledger b({8, 12, 20}, Operation::receive_post, 1514, second, 16);
    assert(a.matches(identity) && !b.matches(identity));
    auto request = submission(1, 1, Operation::receive_post);
    assert(a.admit(request) == Admission::accepted && b.admit(request) == Admission::accepted);
    // One attachment's failure retains only its own backing and credits.
    a.close();
    Completion result{};
    uint64_t cursor{};
    assert(b.commit(1) && b.complete(1, 0, 100, result, cursor));
    assert(result.length == 100 && b.acknowledge(cursor));
    assert(first.remove(1) == EBUSY && !second.remove(1));
    assert(a.reclaim_retired() && !first.remove(1));
    request = submission(2, 2, Operation::receive_post);
    request.length = 1513;
    assert(b.admit(request) == Admission::malformed);
    Registry replacement(32);
    populate(replacement, 1, 2);
    Ledger c({8, 13, 21}, Operation::receive_post, 1514, replacement, 16);
    assert(!c.matches({8, 12, 20}) && !c.outstanding());
}

void rings() {
    using Transport = Ring;
    Registry buffers{32};
    populate(buffers, 17);
    constexpr uint64_t origin = UINT64_MAX - 7;
    Ledger ledger(identity, Operation::transmit, 1514, buffers, 16, origin);
    Submission sq[16]{};
    Completion cq[16]{};
    Cursor sp{origin, {}}, sc{origin, {}}, cp{origin, {}}, cc{origin, {}};
    Transport transport(ledger, {sq, &sp, &sc, cq, &cp, &cc}, origin);
    Submission request{};
    assert(transport.poll(request) == Transport::Poll::empty);
    for (unsigned i = 0; i < 16; ++i)
        sq[(origin + i) & 15] = submission(i + 1, i + 1);
    __atomic_store_n(&sp.sequence, origin + 16, __ATOMIC_RELEASE);
    for (unsigned i = 1; i <= 16; ++i) {
        assert(transport.poll(request) == Transport::Poll::accepted && request.request == i);
        assert(ledger.commit(i));
    }
    assert(sc.sequence == origin + 16);
    // Refill SQ while all terminal credits remain held by in-flight requests.
    sq[(origin + 16) & 15] = submission(17, 17);
    __atomic_store_n(&sp.sequence, origin + 17, __ATOMIC_RELEASE);
    assert(transport.poll(request) == Transport::Poll::pressure);
    for (unsigned i = 16; i; --i)
        assert(transport.complete(i, 0, 60));
    assert(cp.sequence == origin + 16);
    for (unsigned i = 0; i < 16; ++i)
        assert(cq[(origin + i) & 15].request == 16 - i);
    assert(transport.poll(request) == Transport::Poll::pressure);
    __atomic_store_n(&cc.sequence, cp.sequence, __ATOMIC_RELEASE);
    assert(transport.poll(request) == Transport::Poll::accepted && request.request == 17);
    assert(!transport.cancel(17));
    __atomic_store_n(&cc.sequence, cp.sequence, __ATOMIC_RELEASE);
    assert(transport.acknowledge() && !ledger.outstanding());
    // Producer rewind is not a new ringful of work, even across wrap.
    __atomic_store_n(&sp.sequence, sp.sequence - 1, __ATOMIC_RELEASE);
    assert(transport.poll(request) == Transport::Poll::malformed && ledger.closed());
}

struct ConcurrentRing {
    Registry buffers{32};
    Ledger ledger{identity, Operation::transmit, 1514, buffers, 16};
    Submission sq[16]{};
    Completion cq[16]{};
    Cursor sp{}, sc{}, cp{}, cc{};
    Ring transport{ledger, {sq, &sp, &sc, cq, &cp, &cc}};
    static constexpr unsigned count = 4096;

    static void* driver(void* argument) {
        auto& self = *static_cast<ConcurrentRing*>(argument);
        using Poll = Ring::Poll;
        for (unsigned done = 0; done < count;) {
            Submission request{};
            const auto result = self.transport.poll(request);
            if (result == Poll::empty || result == Poll::pressure)
                continue;
            assert(result == Poll::accepted && request.request == done + 1);
            assert(self.ledger.commit(request.request));
            assert(self.transport.complete(request.request, 0, request.length));
            ++done;
        }
        while (self.ledger.outstanding())
            assert(self.transport.acknowledge());
        assert(!self.ledger.seal(count) && self.ledger.drained());
        return nullptr;
    }
};

void concurrent_ring() {
    ConcurrentRing state;
    populate(state.buffers, 16);
    pthread_t driver;
    assert(!pthread_create(&driver, nullptr, ConcurrentRing::driver, &state));
    unsigned submitted = 0, collected = 0;
    while (collected < ConcurrentRing::count) {
        // A buffer cannot be reposted until its terminal CQE was consumed.
        while (submitted < ConcurrentRing::count && submitted - collected < 16) {
            state.sq[submitted & 15] = submission((submitted & 15) + 1, submitted + 1);
            __atomic_store_n(&state.sp.sequence, ++submitted, __ATOMIC_RELEASE);
        }
        const auto produced = __atomic_load_n(&state.cp.sequence, __ATOMIC_ACQUIRE);
        while (collected != produced) {
            const auto result = state.cq[collected & 15];
            assert(result.request == collected + 1 && result.cookie == collected + 101 &&
                   result.length == 60 && !result.error);
            __atomic_store_n(&state.cc.sequence, ++collected, __ATOMIC_RELEASE);
        }
    }
    assert(!pthread_join(driver, nullptr));
    for (unsigned i = 1; i <= 16; ++i)
        assert(!state.buffers.remove(i));
}

void corrupt_cursors() {
    using Transport = Ring;
    for (unsigned fault = 0; fault < 4; ++fault) {
        Registry buffers{32};
        populate(buffers, 1);
        Ledger ledger(identity, Operation::transmit, 1514, buffers, 16);
        Submission sq[16]{};
        Completion cq[16]{};
        Cursor sp{}, sc{}, cp{}, cc{};
        Transport transport(ledger, {sq, &sp, &sc, cq, &cp, &cc});
        sq[0] = submission(1, 1);
        sp.sequence = 1;
        switch (fault) {
        case 0:
            sp.sequence = 17;
            break;
        case 1:
            cc.sequence = 1;
            break;
        case 2:
            sp.reserved[6] = 1;
            break;
        case 3:
            cc.reserved[0] = 1;
            break;
        }
        Submission result{};
        assert(transport.poll(result) == Transport::Poll::malformed && ledger.closed());
        assert(!ledger.outstanding() && !sc.sequence && !cp.sequence);
    }
}

void completion_errors() {
    for (unsigned fault = 0; fault < 3; ++fault) {
        Registry buffers{32};
        populate(buffers, 1);
        Ledger ledger(identity, Operation::transmit, 1514, buffers, 16);
        assert(ledger.admit(submission(1, 1)) == Admission::accepted && ledger.commit(1));
        Completion result{};
        uint64_t cursor{};
        assert(!ledger.complete(1, fault == 0 ? EIO : 0, fault == 1 ? 0 : 61, result, cursor));
        assert(ledger.closed() && buffers.remove(1) == EBUSY);
        assert(ledger.reclaim_retired());
    }
    Registry buffers{32};
    populate(buffers, 1);
    Ledger ledger(identity, Operation::transmit, 1514, buffers, 16);
    auto request = submission(1, UINT64_MAX);
    assert(ledger.admit(request) == Admission::accepted);
    Completion result{};
    uint64_t cursor{};
    assert(ledger.complete(UINT64_MAX, EIO, 0, result, cursor) && ledger.acknowledge(cursor));
    assert(ledger.admit(submission(1, 1)) == Admission::malformed);
}
}

extern "C" int tunix_network_nic_queue_test() {
    control();
    registration();
    credits();
    adaptive_receive_target();
    negotiated_depth();
    cancellation_and_loss();
    segmentation_admission();
    malformed();
    receive_and_isolation();
    completion_errors();
    rings();
    corrupt_cursors();
    concurrent_ring();
    puts("network-nic: registration, credits, cancellation and retirement passed");
    return 0;
}
#ifdef NETWORK_HOST_TEST
int main() {
    return tunix_network_nic_queue_test();
}
#endif
