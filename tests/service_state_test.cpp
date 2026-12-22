// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/reference/state.hpp"
#include "../userspace/services/reference/dependency_path.hpp"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>

using namespace service_reference;

namespace {

constexpr Identity identity{7, 11};
constexpr Usage generous{32, 1024 * 1024, 64};

Record submission(uint64_t id = 1, uint32_t slot = 0, uint64_t generation = 1) {
    Record r{};
    r.kind = Kind::submit;
    r.identity = identity;
    r.key = {id, generation, slot};
    r.code = uint32_t(Operation::transform);
    r.input_size = 64;
    r.output_size = 128;
    return r;
}

void empty(const Budget& budget) {
    const auto used = budget.usage();
    assert(!used.requests && !used.bytes && !used.responses);
}

void deliver_release(Ledger& ledger, Key key) {
    assert(ledger.acknowledge(key) == Result::ok);
    assert(ledger.deliver(key) == Result::ok);
    assert(ledger.release(key) == Result::ok);
}

void wire_validation() {
    // Deliberately unaligned storage; independently check fixed little-endian offsets.
    uint8_t storage[wire_size + max_inline + 2]{};
    auto* bytes = storage + 1;
    auto r = submission(0x0102030405060708ULL);
    assert(encode_header(r, bytes, wire_size));
    assert(bytes[0] == 1 && bytes[1] == 0 && bytes[2] == 1);
    assert(bytes[4] == 80 && bytes[8] == 7 && bytes[16] == 11);
    assert(bytes[24] == 8 && bytes[31] == 1 && bytes[32] == 1);
    assert(bytes[48] == 64 && bytes[52] == 128);
    Record decoded{};
    assert(decode_record(bytes, wire_size, identity, decoded));
    assert(decoded.key.request == r.key.request && decoded.output_size == 128);
    for (size_t length = 0; length < wire_size; ++length) {
        assert(!decode_record(bytes, length, identity, decoded));
        assert(decoded.key.request == r.key.request);
    }
    assert(!decode_record(bytes, wire_size + 1, identity, decoded));
    assert(!decode_record(bytes, wire_size, {8, 11}, decoded));
    assert(!decode_record(bytes, wire_size, {7, 12}, decoded));
    assert(!encode_header(r, bytes, wire_size - 1));
    assert(!decode_record(nullptr, wire_size, identity, decoded));

    // Mutations of reserved/unsupported fields must not update the caller's result.
    for (size_t offset : {size_t(0), size_t(2), size_t(4), size_t(40), size_t(44), size_t(51),
                          size_t(55), size_t(64), size_t(68), size_t(72), size_t(79)}) {
        const uint8_t saved = bytes[offset];
        bytes[offset] = 0xff;
        assert(!decode_record(bytes, wire_size, identity, decoded));
        assert(decoded.key.request == r.key.request);
        bytes[offset] = saved;
    }

    r.flags = inline_flag | deadline_flag;
    r.start_deadline = UINT64_MAX;
    r.input_size = r.inline_size = max_inline;
    assert(encode_header(r, bytes, wire_size));
    memset(bytes + wire_size, 0xa5, max_inline);
    assert(decode_record(bytes, wire_size + max_inline, identity, decoded));
    assert(decoded.start_deadline == UINT64_MAX && decoded.inline_size == max_inline);
    assert(!decode_record(bytes, wire_size, identity, decoded));
    ++r.inline_size;
    assert(!valid_record(r));
    r = submission();
    r.input_size = UINT32_MAX;
    assert(!valid_record(r));

    for (Kind kind :
         {Kind::cancel, Kind::release, Kind::accepted, Kind::rejected, Kind::terminal}) {
        Record control{};
        control.kind = kind;
        control.identity = identity;
        control.key = {1, 1, 0};
        if (kind == Kind::terminal) {
            control.code = uint32_t(Outcome::done);
        }
        assert(encode_header(control, bytes, wire_size));
        assert(decode_record(bytes, wire_size, identity, decoded));
        assert(decoded.kind == kind);
        control.input_size = 1;
        assert(!valid_record(control));
    }
}

void setup_validation() {
    uint8_t bytes[setup_size + 1]{};
    Setup decoded{};
    for (SetupKind kind : {SetupKind::hello, SetupKind::offer, SetupKind::ready}) {
        const Setup setup{kind, {7, kind == SetupKind::hello ? 0u : 11u}, 8, 1024};
        assert(encode_setup(setup, bytes + 1, setup_size));
        assert(decode_setup(bytes + 1, setup_size, decoded));
        assert(decoded.kind == kind && decoded.identity.connection == setup.identity.connection);
        for (size_t length = 0; length < setup_size; ++length) {
            assert(!decode_setup(bytes + 1, length, decoded));
        }
        for (size_t offset : {size_t(0), size_t(2), size_t(4), size_t(24), size_t(31), size_t(32),
                              size_t(36), size_t(40), size_t(47)}) {
            const uint8_t saved = bytes[1 + offset];
            bytes[1 + offset] = 0xff;
            assert(!decode_setup(bytes + 1, setup_size, decoded));
            assert(decoded.kind == kind);
            bytes[1 + offset] = saved;
        }
    }
    for (SetupKind kind : {SetupKind::hello, SetupKind::offer, SetupKind::ready}) {
        Setup shared{kind,
                     {7, kind == SetupKind::hello ? 0u : 11u},
                     max_slots,
                     max_slot_bytes,
                     Transport::shared};
        assert(encode_setup(shared, bytes, sizeof(bytes)));
        assert(bytes[36] == 2 && !bytes[40]);
        assert(decode_setup(bytes, setup_size, decoded));
        assert(decoded.transport == Transport::shared && decoded.payload_bytes == max_slot_bytes);
        shared.payload_bytes = max_slot_bytes + 1;
        assert(!encode_setup(shared, bytes, sizeof(bytes)));
        shared.payload_bytes = 4097; // stride is derived, not controlled by a wire offset.
        assert(encode_setup(shared, bytes, sizeof(bytes)));
        assert(decode_setup(bytes, setup_size, decoded) && decoded.payload_bytes == 4097);
        shared.transport = Transport::copied;
        assert(!encode_setup(shared, bytes, sizeof(bytes)));
        shared.transport = Transport(3);
        assert(!encode_setup(shared, bytes, sizeof(bytes)));
    }
    assert(!encode_setup({SetupKind::hello, {7, 1}, 8, 1024}, bytes, sizeof(bytes)));
    assert(!encode_setup({SetupKind::offer, {7, 0}, 8, 1024}, bytes, sizeof(bytes)));
    assert(!encode_setup({SetupKind::ready, {7, 1}, 0, 1024}, bytes, sizeof(bytes)));
}

void acceptance_and_release() {
    Budget budget(generous);
    Ledger ledger(budget, identity, 2, 256);
    auto r = submission();
    assert(ledger.prepare(r) == Result::ok);
    const auto reserved = budget.usage();
    assert(reserved.requests == 1 && reserved.responses == 2);
    assert(reserved.bytes == 64 + 128 + 2 * wire_size + sizeof(Entry));
    assert(ledger.claim(r.key, 0) == Result::wrong_state);
    assert(ledger.acknowledge(r.key) == Result::wrong_state);
    assert(ledger.accept(r.key) == Result::ok);
    assert(ledger.accept(r.key) == Result::wrong_state);
    assert(ledger.release(r.key) == Result::wrong_state);
    assert(ledger.claim(r.key, 0) == Result::ok);
    assert(ledger.claim(r.key, 0) == Result::wrong_state);
    assert(ledger.cancel(r.key) == Result::ignored);
    assert(ledger.finish(r.key, Outcome::cancelled, 0) == Result::wrong_state);
    assert(ledger.finish(r.key, Outcome::done, 129) == Result::wrong_state);
    assert(ledger.finish(r.key, Outcome::done, 64) == Result::ok);
    assert(ledger.finish(r.key, Outcome::failed, 0) == Result::wrong_state);
    assert(ledger.deliver(r.key) == Result::wrong_state);
    assert(ledger.acknowledge(r.key) == Result::ok);
    assert(ledger.acknowledge(r.key) == Result::wrong_state);
    assert(ledger.deliver(r.key) == Result::ok);
    assert(budget.usage().bytes == reserved.bytes);
    assert(ledger.release({1, 2, 0}) == Result::protocol_error);
    assert(ledger.release({1, 1, 1}) == Result::protocol_error);
    assert(ledger.release(r.key) == Result::ok);
    empty(budget);
    assert(ledger.entry(0)->generation == 2);
    assert(ledger.release(r.key) == Result::ignored);
    assert(ledger.cancel(r.key) == Result::ignored);
    assert(ledger.prepare(r) == Result::protocol_error);

    auto next = submission(2, 0, 2);
    assert(ledger.prepare(next) == Result::ok);
    assert(ledger.release(r.key) == Result::ignored);
    assert(ledger.cancel(r.key) == Result::ignored);
    assert(budget.usage().requests == 1);
    assert(ledger.reject_preparation(next.key) == Result::ok);
    assert(ledger.entry(0)->generation == 2);
    empty(budget);
}

void arbitration() {
    // Every linearization order under the caller's lock, with no timing sleeps.
    // Workers can only execute on an ok claim; cancellation/expiry cannot overwrite completion.
    for (bool cancel_first : {false, true}) {
        Budget budget(generous);
        Ledger ledger(budget, identity, 1, 256);
        const auto r = submission();
        assert(ledger.prepare(r) == Result::ok);
        assert(ledger.accept(r.key) == Result::ok);
        if (cancel_first) {
            assert(ledger.cancel(r.key) == Result::ok);
            assert(ledger.claim(r.key, 10) == Result::wrong_state);
            assert(ledger.entry(0)->outcome == Outcome::cancelled);
        } else {
            assert(ledger.claim(r.key, 10) == Result::ok);
            assert(ledger.cancel(r.key) == Result::ignored);
            assert(ledger.finish(r.key, Outcome::done, 1) == Result::ok);
        }
        assert(ledger.cancel(r.key) == Result::ignored);
        deliver_release(ledger, r.key);
        empty(budget);
    }
    for (uint64_t now : {uint64_t(9), uint64_t(10), UINT64_MAX}) {
        Budget budget(generous);
        Ledger ledger(budget, identity, 1, 256);
        auto r = submission();
        r.flags = deadline_flag;
        r.start_deadline = 10;
        assert(ledger.prepare(r) == Result::ok);
        assert(ledger.accept(r.key) == Result::ok);
        assert(ledger.claim(r.key, now) == (now < 10 ? Result::ok : Result::ignored));
        if (now < 10) {
            assert(ledger.finish(r.key, Outcome::failed, 0) == Result::ok);
        } else {
            assert(ledger.entry(0)->outcome == Outcome::expired);
        }
        deliver_release(ledger, r.key);
        empty(budget);
    }
}

void admission_and_rollback() {
    const uint64_t cost = 64 + 128 + 2 * wire_size + sizeof(Entry);
    for (Usage limit :
         {Usage{1, UINT64_MAX, UINT64_MAX}, Usage{32, cost, 64}, Usage{32, 4096, 2}}) {
        Budget budget(limit);
        Ledger first(budget, identity, 2, 256);
        Ledger second(budget, {7, 12}, 2, 256);
        const auto r = submission();
        auto other = submission();
        other.identity.connection = 12;
        assert(first.prepare(r) == Result::ok);
        assert(second.prepare(other) == Result::rejected);
        assert(second.high_water() == 1);
        assert(budget.usage().requests == 1);
        assert(first.reject_preparation(r.key) == Result::ok);
        assert(first.reject_preparation(r.key) == Result::ignored);
        empty(budget);
        assert(second.prepare(other) == Result::protocol_error);
        other.key.request = 2;
        assert(second.prepare(other) == Result::ok);
        assert(second.accept(other.key) == Result::ok);
        assert(second.cancel(other.key) == Result::ok);
        assert(first.prepare(submission(2)) == Result::rejected);
        assert(second.acknowledge(other.key) == Result::ok);
        assert(second.deliver(other.key) == Result::ok);
        assert(first.prepare(submission(3)) == Result::rejected);
        assert(second.release(other.key) == Result::ok);
        empty(budget);
        assert(first.prepare(submission(4)) == Result::ok);
        assert(first.reject_preparation({4, 1, 0}) == Result::ok);
        empty(budget);
    }
    Budget zero({0, 0, 0});
    Ledger ledger(zero, identity, 1, 256);
    assert(ledger.prepare(submission()) == Result::rejected);
    empty(zero);
}

void disconnect_retention() {
    Budget budget(generous);
    Ledger ledger(budget, identity, 5, 256);
    for (uint32_t slot = 0; slot < 5; ++slot) {
        const auto r = submission(slot + 1, slot);
        assert(ledger.prepare(r) == Result::ok);
        if (slot) {
            assert(ledger.accept(r.key) == Result::ok);
        }
        if (slot >= 2) {
            assert(ledger.claim(r.key, 0) == Result::ok);
        }
        if (slot >= 3) {
            assert(ledger.finish(r.key, Outcome::done, 64) == Result::ok);
        }
        if (slot == 4) {
            assert(ledger.acknowledge(r.key) == Result::ok);
            assert(ledger.deliver(r.key) == Result::ok);
        }
    }
    const auto before = budget.usage();
    assert(ledger.discard({1, 1, 0}) == Result::wrong_state);
    ledger.disconnect();
    assert(budget.usage().bytes == before.bytes);
    assert(ledger.prepare(submission(6)) == Result::closed);
    assert(ledger.accept({1, 1, 0}) == Result::closed);
    assert(ledger.claim({2, 1, 1}, 0) == Result::closed);
    assert(ledger.acknowledge({4, 1, 3}) == Result::closed);
    for (uint32_t slot = 0; slot < 5; ++slot) {
        const Key key{slot + 1, 1, slot};
        if (slot == 2) {
            assert(ledger.discard(key) == Result::wrong_state);
            assert(ledger.finish(key, Outcome::done, 64) == Result::ok);
        }
        assert(ledger.discard(key) == Result::ok);
        assert(ledger.discard(key) == Result::ignored);
    }
    empty(budget);
}

void bounds_and_ids() {
    Budget budget(generous);
    Ledger invalid(budget, identity, max_slots + 1, 256);
    assert(invalid.closed() && invalid.entry(0) == nullptr);
    assert(invalid.prepare(submission()) == Result::closed);
    Ledger ledger(budget, identity, 2, 256);
    auto r = submission();
    r.output_size = 257;
    assert(ledger.prepare(r) == Result::protocol_error);
    assert(ledger.high_water() == 0);
    r = submission(1, 2);
    assert(ledger.prepare(r) == Result::protocol_error);
    r = submission(1, 0, 2);
    assert(ledger.prepare(r) == Result::protocol_error);
    r = submission();
    r.identity.instance++;
    assert(ledger.prepare(r) == Result::protocol_error);
    assert(ledger.prepare(submission()) == Result::ok);
    assert(ledger.prepare(submission(2)) == Result::protocol_error);
    assert(ledger.prepare(submission(3, 0, 2)) == Result::protocol_error);
    assert(ledger.cancel({UINT64_MAX, 1, 0}) == Result::protocol_error);
    assert(ledger.reject_preparation({1, 1, 0}) == Result::ok);
    r = submission(UINT64_MAX);
    assert(ledger.prepare(r) == Result::ok);
    assert(ledger.reject_preparation(r.key) == Result::ok);
    assert(ledger.prepare(submission()) == Result::protocol_error);
    assert(ledger.high_water() == UINT64_MAX);
    uint64_t next = 99;
    assert(!next_generation(0, next) && next == 99);
    assert(!next_generation(UINT64_MAX, next) && next == 99);
    assert(next_generation(UINT64_MAX - 1, next) && next == UINT64_MAX);
    empty(budget);
}

void out_of_order_and_capacity() {
    Budget budget(generous);
    Ledger ledger(budget, identity, max_slots, max_slot_bytes);
    for (uint32_t slot = 0; slot < max_slots; ++slot) {
        auto r = submission(slot + 1, slot);
        assert(ledger.prepare(r) == Result::ok);
        assert(ledger.accept(r.key) == Result::ok);
        assert(ledger.claim(r.key, 0) == Result::ok);
    }
    assert(budget.usage().requests == max_slots);
    for (uint32_t remaining = max_slots; remaining; --remaining) {
        const uint32_t slot = remaining - 1;
        const Key key{slot + 1, 1, slot};
        assert(ledger.finish(key, Outcome::done, slot) == Result::ok);
        deliver_release(ledger, key);
        assert(budget.usage().requests == slot);
    }
    empty(budget);
}

}

void dependency_policy() {
    DependencyPath path{3, {{10, 1}, {20, 2}, {30, 3}}};
    assert(path.valid({10, 1}, {20, 2}));
    assert(!path.valid({10, 2}, {20, 2}));
    assert(!path.valid({10, 1}, {20, 3}));
    path.nodes[2] = {10, 4}; // Even another instance in the same process is a cycle.
    assert(!path.valid({10, 1}, {20, 2}));
    path.count = DependencyPath::limit + 1;
    assert(!path.valid({10, 1}, {20, 2}));
    path.count = 1;
    assert(!path.valid({10, 1}, {20, 2}));

    Budget budget(generous);
    Ledger ledger(budget, identity, 2, 256);
    const auto request = submission();
    assert(ledger.prepare(request) == Result::ok);
    assert(ledger.accept(request.key) == Result::ok);
    assert(ledger.requeue_unstarted(request.key) == Result::wrong_state);
    assert(ledger.claim(request.key, 0) == Result::ok);
    const auto charge = budget.usage();
    assert(ledger.requeue_unstarted(request.key) == Result::ok);
    assert(budget.usage().requests == charge.requests && budget.usage().bytes == charge.bytes);
    assert(ledger.cancel(request.key) == Result::ok);
    assert(ledger.requeue_unstarted(request.key) == Result::wrong_state);
    deliver_release(ledger, request.key);
    const auto second = submission(2, 1);
    assert(ledger.prepare(second) == Result::ok && ledger.accept(second.key) == Result::ok);
    assert(ledger.claim(second.key, 0) == Result::ok);
    ledger.disconnect();
    assert(ledger.requeue_unstarted(second.key) == Result::wrong_state);
    assert(ledger.finish(second.key, Outcome::failed, 0) == Result::ok);
    assert(ledger.discard(second.key) == Result::ok);
    empty(budget);
}

int main() {
    dependency_policy();
    wire_validation();
    setup_validation();
    acceptance_and_release();
    arbitration();
    admission_and_rollback();
    disconnect_retention();
    bounds_and_ids();
    out_of_order_and_capacity();
    puts("service state: wire bounds, lifecycle, arbitration, credits and disconnect passed");
}
