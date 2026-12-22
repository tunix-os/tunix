// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/device_contract.hpp>
#include <algorithm>
#include <cassert>
#include <cstdio>

using namespace kernel::device;

namespace {
void bounds() {
    Range output{17, 23};
    assert(!Range::from_size(UINT64_MAX, 1, output));
    assert(!Range::from_size(1, UINT64_MAX, output));
    assert(!Range::from_size(0, 0, output));
    assert(output.begin == 17 && output.end == 23);
    assert(Range::from_size(UINT64_MAX - 4096, 4096, output));
    assert(output.end == UINT64_MAX);
    assert(Range::from_size(0, 4096, output));
    assert(output.contains({0, 4096}) && output.contains({128, 256}));
    assert(!output.contains({4096, 8192}) && !output.contains({1, 1}));
    assert(output.overlaps({4095, 8192}) && !output.overlaps({4096, 8192}));
    assert(!(Range{9, 3}).overlaps(output));

    const uint8_t data[]{1, 2, 3, 4, 5, 6, 7, 8, 9};
    for (size_t size = 0; size <= sizeof(data); ++size) {
        Bytes bytes{data, size};
        for (unsigned width : {1, 2, 4, 8}) {
            for (size_t offset = 0; offset <= sizeof(data) + 1; ++offset) {
                uint64_t value = 0xdeadbeef;
                const bool fits = offset + width <= size;
                assert(bytes.little_endian(offset, width, value) == fits);
                if (fits) {
                    uint64_t expected = 0;
                    for (unsigned i = width; i; --i) {
                        expected = (expected << 8) | data[offset + i - 1];
                    }
                    assert(value == expected);
                } else {
                    assert(value == 0xdeadbeef);
                }
            }
        }
    }
    uint64_t value = 123;
    assert(!(Bytes{nullptr, 8}).little_endian(0, 8, value));
    assert(!(Bytes{data, sizeof(data)}).little_endian(SIZE_MAX, 8, value));
    assert(!(Bytes{data, sizeof(data)}).little_endian(0, 3, value));
    assert(value == 123);
    RecordCursor cursor({data, sizeof(data)});
    Bytes record{nullptr, 99};
    assert(!cursor.take(0, record) && !cursor.take(SIZE_MAX, record));
    assert(record.data == nullptr && record.size == 99 && cursor.remaining() == sizeof(data));
    assert(cursor.take(4, record) && record.data == data && record.size == 4);
    assert(!cursor.take(6, record) && cursor.remaining() == 5);
    assert(cursor.take(5, record) && record.data == data + 4);
    assert(!cursor.take(1, record) && !cursor.remaining());
    RecordCursor inaccessible({nullptr, 8});
    assert(!inaccessible.take(8, record));
}

Stamp activating(Lifecycle& lifecycle) {
    Stamp transaction;
    assert(lifecycle.begin_activation(transaction));
    Pending command;
    assert(lifecycle.enroll(command, Work::activation));
    assert(lifecycle.publish_hardware(command));
    assert(!lifecycle.activate(transaction, activation_required));
    assert(lifecycle.finish(command));
    return transaction;
}

void evidence_gates() {
    // Missing any individual admission fact must leave MMIO inaccessible.
    for (unsigned bit = 0; bit < 7; ++bit) {
        Lifecycle lifecycle({1 + bit, 1});
        const auto transaction = activating(lifecycle);
        assert(!lifecycle.activate(transaction, activation_required & ~(1u << bit)));
        assert(lifecycle.phase() == Phase::activating);
        assert(!lifecycle.activate(transaction, activation_required | (1u << 31)));
        assert(lifecycle.activate(transaction, activation_required));
        assert(!lifecycle.activate(transaction, activation_required));
    }
    // Exercise every subset, not just one assumed hardware completion order.
    for (uint32_t facts = 0; facts <= retirement_known; ++facts) {
        Lifecycle lifecycle({100 + facts, 1});
        const auto activation = activating(lifecycle);
        assert(lifecycle.activate(activation, activation_required));
        Stamp retirement;
        assert(lifecycle.revoke(retirement));
        assert(!lifecycle.record_retirement(activation, retirement_known));
        assert(!lifecycle.record_retirement(retirement, 1u << 31));
        assert(lifecycle.record_retirement(retirement, facts));
        const bool safe = (facts & hardware_retirement) == hardware_retirement;
        assert(lifecycle.retire(retirement) == safe);
        assert(lifecycle.reclaimable() == safe);
        assert(lifecycle.reusable() == (safe && bool(facts & device_reusable)));
    }
}

void rollback_and_pending() {
    Lifecycle first({1, 1}), other({2, 1});
    Pending setup;
    Stamp transaction{77, 88};
    assert(first.enroll(setup, Work::setup));
    assert(!other.enroll(setup, Work::setup));
    assert(!first.begin_activation(transaction) && transaction == (Stamp{77, 88}));
    assert(first.revoke(transaction));
    assert(!first.may_publish(setup) && !first.publish_hardware(setup));
    assert(!other.finish(setup));
    assert(!first.record_retirement(transaction, retirement_known));
    assert(!first.retire(transaction));
    assert(first.finish(setup) && !first.finish(setup));
    assert(first.record_retirement(transaction, software_retirement));
    assert(first.retire(transaction) && first.reusable());
    assert(!first.enroll(setup, Work::setup) && !first.begin_activation(transaction));

    // A preparation write forces real hardware retirement even without ACTIVE.
    Lifecycle published({3, 1});
    assert(published.enroll(setup, Work::setup));
    assert(published.publish_hardware(setup));
    assert(published.finish(setup));
    assert(published.revoke(transaction));
    assert(published.record_retirement(transaction, software_retirement));
    assert(!published.retire(transaction));
    assert(published.record_retirement(transaction, hardware_retirement));
    assert(published.retire(transaction) && !published.reusable());
}

void recovery() {
    Lifecycle lifecycle({19, 1});
    const auto activation = activating(lifecycle);
    assert(lifecycle.activate(activation, activation_required));
    Stamp retirement, repeat;
    assert(lifecycle.revoke(retirement));
    assert(lifecycle.revoke(repeat) && repeat == retirement);
    assert(!lifecycle.quarantine(retirement));
    assert(lifecycle.record_retirement(retirement, requesters_blocked));
    assert(lifecycle.quarantine(retirement));
    assert(!lifecycle.reclaimable() && !lifecycle.reusable());
    assert(lifecycle.revoke(repeat) && repeat == retirement);
    assert(!lifecycle.record_retirement(retirement, retirement_known));
    assert(lifecycle.recover(repeat) && repeat != retirement);
    assert(!lifecycle.evidence());
    assert(!lifecycle.record_retirement(retirement, retirement_known));
    assert(lifecycle.record_retirement(repeat, hardware_retirement));
    Pending cleanup;
    assert(lifecycle.enroll(cleanup, Work::retirement));
    assert(!lifecycle.evidence() && !lifecycle.retire(repeat));
    assert(lifecycle.finish(cleanup));
    assert(!lifecycle.retire(repeat));
    assert(lifecycle.record_retirement(repeat, retirement_known));
    assert(lifecycle.retire(repeat) && lifecycle.reusable());

    Lifecycle failed({20, 1});
    activating(failed);
    assert(failed.revoke(retirement));
    assert(failed.containment_failed(retirement));
    assert(failed.phase() == Phase::failed && !failed.reclaimable());
    assert(!failed.record_retirement(retirement, retirement_known));
    assert(!failed.recover(repeat) && !failed.revoke(repeat));
}

void identities() {
    Lifecycle zero_generation({0, 1}), zero_serial({1, 0});
    assert(zero_generation.phase() == Phase::failed && zero_serial.phase() == Phase::failed);
    Lifecycle last({UINT64_MAX, UINT64_MAX - 1});
    Stamp transaction, untouched{1, 2};
    assert(last.begin_activation(transaction) && transaction.serial == UINT64_MAX);
    Pending command;
    assert(last.enroll(command, Work::activation));
    assert(last.publish_hardware(command));
    assert(!last.revoke(untouched) && untouched == (Stamp{1, 2}));
    assert(last.phase() == Phase::failed && !last.reclaimable());
    assert(!last.may_publish(command));
    assert(last.finish(command));
    assert(!last.activate(transaction, activation_required));

    Lifecycle a({30, 1}), b({31, 1});
    auto aa = activating(a), bb = activating(b);
    assert(!a.activate(bb, activation_required) && !b.activate(aa, activation_required));
    assert(a.activate(aa, activation_required) && b.activate(bb, activation_required));
}

// Model external resource effects independently of lifecycle fields. Enumerate
// all orderings of completion, owner death and attempted activation. A command
// already issued before revoke can still take effect, so its pin is mandatory.
void delayed_hardware() {
    unsigned order[]{0, 1, 2};
    do {
        Lifecycle lifecycle({1000, 1});
        Stamp activation, retirement;
        assert(lifecycle.begin_activation(activation));
        Pending command;
        assert(lifecycle.enroll(command, Work::activation));
        assert(lifecycle.publish_hardware(command));
        bool device_can_dma = false;
        bool command_completed = false;
        bool owner_dead = false;
        unsigned pinned_frames = 8;
        for (unsigned action : order) {
            if (action == 0) {
                device_can_dma = true; // Hardware effect, even after owner loss.
                command_completed = true;
                assert(lifecycle.finish(command));
            } else if (action == 1) {
                owner_dead = true;
                assert(lifecycle.revoke(retirement));
            } else {
                const bool became_active = lifecycle.activate(activation, activation_required);
                assert(became_active == (command_completed && !owner_dead));
            }
            if (owner_dead && !command_completed) {
                assert(!lifecycle.record_retirement(retirement, retirement_known));
                assert(!lifecycle.retire(retirement));
            }
            assert(!lifecycle.reclaimable() && pinned_frames == 8);
        }
        assert(owner_dead && command_completed && device_can_dma);
        // The cleanup adapter now blocks hardware and proves drain before freeing.
        device_can_dma = false;
        assert(lifecycle.record_retirement(retirement, hardware_retirement));
        assert(lifecycle.retire(retirement));
        assert(!device_can_dma && !lifecycle.reusable());
        pinned_frames = 0;
        assert(!pinned_frames);
    } while (std::next_permutation(order, order + 3));
}

void mapping_race() {
    // Either publication wins before revoke observes it, or revoke stops it.
    for (bool publication_wins : {false, true}) {
        Lifecycle lifecycle({2000, 1});
        auto activation = activating(lifecycle);
        assert(lifecycle.activate(activation, activation_required));
        Pending mapping;
        assert(lifecycle.enroll(mapping, Work::active));
        bool alias_visible = false;
        if (publication_wins) {
            assert(lifecycle.may_publish(mapping));
            alias_visible = true;
        }
        Stamp retirement;
        assert(lifecycle.revoke(retirement));
        assert(!lifecycle.may_publish(mapping));
        assert(alias_visible == publication_wins);
        assert(!lifecycle.record_retirement(retirement, retirement_known));
        assert(lifecycle.finish(mapping));
        // Completing enrollment alone does not revoke a published PTE.
        assert(lifecycle.record_retirement(retirement, hardware_retirement & ~cpu_access_retired));
        assert(!lifecycle.retire(retirement));
        alias_visible = false; // Fake topology removal plus acknowledged shootdown.
        assert(lifecycle.record_retirement(retirement, cpu_access_retired));
        assert(lifecycle.retire(retirement) && !alias_visible);
    }
}
}

int main() {
    bounds();
    evidence_gates();
    rollback_and_pending();
    recovery();
    identities();
    delayed_hardware();
    mapping_race();
    std::puts(
        "device contract: bounds, publication, stale completion, revoke/quarantine and reuse passed");
}
