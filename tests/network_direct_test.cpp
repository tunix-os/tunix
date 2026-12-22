// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "userspace/services/network/direct/owner.hpp"
#include <algorithm>
#include <assert.h>
#include <stdio.h>
#include <vector>

using namespace network;

static void multiplexed_memberships() {
    direct::Owner owner;
    constexpr unsigned members = 2112;
    tunix_service_control_page controls[members]{};
    direct::Request requests[2]{};
    direct::Response responses[2]{};
    unsigned calls = 0;
    uint64_t selected = 0;
    auto run = [&](socket::Message& m) {
        ++calls;
        selected = m.request.endpoint;
        m.reply = {socket::version,
                   m.request.operation,
                   socket::Outcome::completed,
                   m.request.request,
                   m.request.endpoint,
                   44,
                   m.request.cookie,
                   0,
                   0,
                   0,
                   0};
    };
    socket::Message command;
    command.request.operation = socket::Operation::attach_direct;
    command.request.incarnation = 44;
    command.request.payload_bytes = sizeof(direct::Attachment);
    for (unsigned i = 0; i < members; ++i) {
        controls[i].open = 1;
        controls[i].rights = i == 2 ? 0 : TU_RIGHT_WRITE;
        const unsigned group = i == 511 ? 1 : 0;
        direct::Attachment a{uintptr_t(&controls[i]),
                             uintptr_t(&requests[group]),
                             uintptr_t(&responses[group]),
                             i + 1,
                             2,
                             0};
        memcpy(command.data, &a, sizeof(a));
        command.request.endpoint = i + 100;
        command.request.cookie = i + 200;
        assert(owner.control(command, run));
        assert(!command.reply.error);
    }
    auto poll = [&] {
        return owner.poll([] { return uint64_t(1); }, run, [](const socket::Message&) {});
    };
    // A valid membership of another group is not admitted on this group's page.
    requests[0].identity = 512;
    requests[0].sequence = 1;
    requests[0].operation = direct::Operation::send;
    requests[0].count = 1;
    assert(!poll() && !calls);
    requests[0].identity = 1;
    assert(poll() && calls == 1 && selected == 100 && responses[0].identity == 1);
    assert(!poll() && calls == 1); // No re-execution when the publication is unchanged.
    requests[0].identity = 3;
    requests[0].sequence = 2;
    assert(poll() && calls == 1 && responses[0].result == -TU_EPERM);
    command.request.operation = socket::Operation::detach_direct;
    command.request.argument[0] = 1;
    command.request.endpoint = 100;
    command.request.cookie = 200;
    assert(owner.control(command, run) && !command.reply.error);
    requests[0].identity = 1;
    requests[0].sequence = 3;
    assert(!poll() && calls == 1); // Retained closed member never retargets.
    requests[0].identity = 2;
    assert(poll() && calls == 2 && selected == 101 && responses[0].identity == 2);
    requests[1].identity = 512;
    requests[1].sequence = 1;
    requests[1].operation = direct::Operation::send;
    requests[1].count = 1;
    assert(poll() && calls == 3 && selected == 611 && responses[1].identity == 512);
    requests[0].identity = members;
    requests[0].sequence = 4;
    assert(poll() && calls == 4 && selected == members + 99 && responses[0].identity == members);
}

static void bounded_round_robin() {
    direct::Owner owner;
    tunix_service_control_page controls[3]{};
    direct::Request requests[3]{};
    direct::Response responses[3]{};
    auto run = [](socket::Message& m) {
        m.reply = {};
        m.reply.outcome = socket::Outcome::completed;
    };
    for (unsigned i = 0; i < 3; ++i) {
        controls[i].open = 1;
        controls[i].rights = TU_RIGHT_WRITE;
        socket::Message m;
        m.request.operation = socket::Operation::attach_direct;
        m.request.incarnation = 44;
        m.request.endpoint = 100 + i;
        m.request.cookie = 200 + i;
        m.request.payload_bytes = sizeof(direct::Attachment);
        direct::Attachment a{uintptr_t(&controls[i]),
                             uintptr_t(&requests[i]),
                             uintptr_t(&responses[i]),
                             i + 1,
                             2,
                             0};
        memcpy(m.data, &a, sizeof(a));
        assert(owner.control(m, run) && !m.reply.error);
        requests[i].identity = i + 1;
        requests[i].operation = direct::Operation::send;
        requests[i].count = 1;
        requests[i].sequence = 1;
    }
    for (unsigned turn = 0; turn < 30; ++turn) {
        const unsigned selected = turn % 3;
        controls[selected].waiter = turn % 2;
        bool wake = false;
        assert(owner.poll([] { return uint64_t(1); }, run, [](socket::Message&) {}, 1, &wake));
        assert(wake == bool(controls[selected].waiter));
        assert(responses[selected].sequence == turn / 3 + 1);
        requests[selected].sequence = responses[selected].sequence + 1;
        for (unsigned i = 0; i < 3; ++i)
            assert(responses[i].sequence <= turn / 3 + 1);
    }
}

int main() {
    bounded_round_robin();
    multiplexed_memberships();
    direct::Owner owner;
    tunix_service_control_page control{};
    control.open = 1;
    control.rights = TU_RIGHT_READ | TU_RIGHT_WRITE;
    direct::Request request;
    direct::Response response;
    std::vector<uint8_t> accepted;
    unsigned calls = 0, consumed = 0, cancelled = 0;
    bool full = false;
    int remaining = -1;
    auto run = [&](socket::Message& m, const uint8_t* window = nullptr) {
        ++calls;
        assert(m.request.endpoint == 22 && m.request.cookie == 33 && m.request.incarnation == 44);
        assert(m.request.request >> 63);
        m.reply = {socket::version,
                   m.request.operation,
                   socket::Outcome::completed,
                   m.request.request,
                   22,
                   44,
                   33,
                   0,
                   0,
                   0,
                   0};
        if (m.request.operation == socket::Operation::send) {
            if (full || !remaining) {
                m.reply.error = TU_EAGAIN;
                return;
            }
            const unsigned n =
                remaining < 0 ? m.request.payload_bytes
                              : std::min(unsigned(remaining), unsigned(m.request.payload_bytes));
            if (remaining > 0)
                remaining -= n;
            const auto* bytes = window ? window : m.data;
            accepted.insert(accepted.end(), bytes, bytes + n);
            m.reply.result = n;
        } else if (m.request.operation == socket::Operation::receive) {
            m.reply.outcome = socket::Outcome::offered;
            m.reply.token = 123;
            m.reply.result = 3;
            socket::Datagram d{};
            d.original_length = 3;
            memcpy(m.data, &d, sizeof(d));
            memcpy(m.data + sizeof(d), "abc", 3);
            m.reply.payload_bytes = sizeof(d) + 3;
        } else if (m.request.operation == socket::Operation::acknowledge)
            ++consumed;
        else if (m.request.operation == socket::Operation::cancel)
            ++cancelled;
        else
            assert(false);
    };
    socket::Message attach;
    attach.request.operation = socket::Operation::attach_direct;
    attach.request.endpoint = 22;
    attach.request.cookie = 33;
    attach.request.incarnation = 44;
    direct::Attachment a{uintptr_t(&control), uintptr_t(&request), uintptr_t(&response), 7, 1, 0};
    memcpy(attach.data, &a, sizeof(a));
    attach.request.payload_bytes = sizeof(a);
    assert(owner.control(attach, run) && !attach.reply.error && !calls);
    unsigned publications = 0;
    const auto publish = [&](const socket::Message&) { ++publications; };
    unsigned sequence = 0;
    auto submit = [&](uint64_t now = 1) {
        request.identity = a.identity;
        request.sequence = ++sequence;
        assert(owner.poll([&] { return uint64_t(now); }, run, publish));
        assert(response.sequence == sequence);
    };
    request.operation = direct::Operation::send;
    request.count = 4;
    request.size = 8;
    for (auto& n : request.lengths)
        n = 2;
    memcpy(request.data, "abcdefgh", 8);
    submit();
    assert(response.result == 8 && response.completed == 4 && calls == 1 && publications == 1);
    assert(accepted.size() == 8 && !memcmp(accepted.data(), "abcdefgh", 8));
    assert(!owner.poll([&] { return uint64_t(1); }, run, publish) &&
           calls == 1); // Same publication is never replayed.
    request.lengths[0] = UINT32_MAX;
    submit();
    assert(response.result == -TU_EINVAL && calls == 1);
    request.lengths[0] = 2;
    control.rights = TU_RIGHT_READ;
    submit();
    assert(response.result == -TU_EPERM && calls == 1);
    control.rights |= TU_RIGHT_WRITE;
    full = true;
    submit();
    assert(response.result == -TU_EAGAIN && accepted.size() == 8);
    full = false;
    remaining = 2;
    submit();
    assert(response.result == 2 && response.completed == 1 && accepted.size() == 10);
    assert(!owner.poll([&] { return uint64_t(1); }, run, publish) && accepted.size() == 10);
    remaining = 3;
    submit();
    assert(response.result == 3 && response.completed == 2 && accepted.size() == 13);
    // Only the copied control path can select provider memory. A partial
    // acceptance across broker envelopes must never replay the first prefix.
    std::vector<uint8_t> staging(4 * receive::page);
    for (unsigned i = 0; i < staging.size(); ++i)
        staging[i] = uint8_t(i / 256 + i);
    receive::Attachment window{7, uintptr_t(staging.data()), 0, 4, 0};
    socket::Message extension{};
    extension.request = attach.request;
    extension.request.operation = socket::Operation::attach_transmit_window;
    extension.request.payload_bytes = sizeof(window);
    memcpy(extension.data, &window, sizeof(window));
    extension.request.cookie++;
    assert(owner.control(extension, run) && extension.reply.error);
    extension.request.cookie--;
    assert(owner.control(extension, run) && !extension.reply.error);
    request = {};
    request.operation = direct::Operation::send_window;
    request.size = staging.size() + 1;
    const auto previous = accepted.size();
    submit();
    assert(response.result == -TU_EINVAL && accepted.size() == previous);
    request.size = staging.size();
    control.rights = TU_RIGHT_READ;
    submit();
    assert(response.result == -TU_EPERM && accepted.size() == previous);
    control.rights |= TU_RIGHT_WRITE;
    remaining = socket::maximum_payload + 17;
    submit();
    assert(response.result == socket::maximum_payload + 17);
    assert(!memcmp(accepted.data() + previous, staging.data(), response.result));
    assert(!owner.poll([&] { return uint64_t(1); }, run, publish));
    remaining = -1;
    request = {};
    request.operation = direct::Operation::receive;
    request.size = 3;
    submit();
    assert(response.token == 123 && response.size == 3 && !memcmp(response.data, "abc", 3));
    request = {};
    request.operation = direct::Operation::cancel;
    request.token = 124;
    submit();
    assert(response.result == -TU_EINVAL && !cancelled);
    request.token = 123;
    submit();
    assert(!response.result && cancelled == 1 && !consumed);
    request = {};
    request.operation = direct::Operation::receive;
    request.size = 3;
    submit();
    assert(response.token);
    assert(!owner.poll([&] { return uint64_t(5000000002ull); }, run, publish) &&
           consumed == 1); // Expiry consumes exposed lease.
    request = {};
    request.operation = direct::Operation::send;
    request.count = 1;
    request.sequence = ++sequence;
    assert(!owner.poll([&] { return uint64_t(5000000003ull); }, run,
                       publish)); // Expired binding cannot submit new effects.
    socket::Message detach;
    detach.request = attach.request;
    detach.request.operation = socket::Operation::detach_direct;
    detach.request.argument[0] = 7;
    assert(owner.control(detach, run) && !detach.reply.error);
    // New enrollment does not inherit sequence, lease or poisoned state.
    request = {};
    response = {};
    sequence = 0;
    assert(owner.control(attach, run) && !attach.reply.error);
    request.operation = direct::Operation::receive;
    request.size = 3;
    submit();
    assert(response.token);
    control.open = 0;
    assert(owner.control(detach, run) && consumed == 2);
    assert(!owner.poll([&] { return uint64_t(9); }, run, publish));
    direct::Owner exhausted(UINT64_MAX);
    control.open = 1;
    request = {};
    response = {};
    assert(exhausted.control(attach, run) && !attach.reply.error);
    request.operation = direct::Operation::send;
    request.count = 1;
    request.identity = a.identity;
    request.sequence = 1;
    const auto before_wrap = calls;
    assert(exhausted.poll([] { return uint64_t(1); }, run, publish) && !response.result &&
           calls == before_wrap + 1);
    assert(exhausted.control(detach, run) && !detach.reply.error);
    request.sequence = 0;
    response = {}; // Fresh group backing, not a membership on an existing lane.
    assert(exhausted.control(attach, run) && !attach.reply.error);
    request.identity = a.identity;
    request.sequence = 1;
    assert(exhausted.poll([] { return uint64_t(2); }, run, publish) &&
           response.result == -TU_EOVERFLOW && calls == before_wrap + 1);
    assert(exhausted.control(detach, run) && !detach.reply.error);
    puts("PASS: direct socket batching, snapshots, rights, no-replay and read retirement");
}
