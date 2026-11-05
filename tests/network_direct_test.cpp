#include "userspace/services/network/direct/owner.hpp"
#include <assert.h>
#include <stdio.h>
#include <vector>

using namespace network;

int main() {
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
    auto run = [&](socket::Message& m) {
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
            if (remaining > 0)
                --remaining;
            accepted.insert(accepted.end(), m.data, m.data + m.request.payload_bytes);
            m.reply.result = m.request.payload_bytes;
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
    assert(response.result == 8 && response.completed == 4 && calls == 4 && publications == 1);
    assert(accepted.size() == 8 && !memcmp(accepted.data(), "abcdefgh", 8));
    assert(!owner.poll([&] { return uint64_t(1); }, run, publish) &&
           calls == 4); // Same publication is never replayed.
    request.lengths[0] = UINT32_MAX;
    submit();
    assert(response.result == -TU_EINVAL && calls == 4);
    request.lengths[0] = 2;
    control.rights = TU_RIGHT_READ;
    submit();
    assert(response.result == -TU_EPERM && calls == 4);
    control.rights |= TU_RIGHT_WRITE;
    full = true;
    submit();
    assert(response.result == -TU_EAGAIN && accepted.size() == 8);
    full = false;
    remaining = 1;
    submit();
    assert(response.result == 2 && response.completed == 1 && accepted.size() == 10);
    assert(!owner.poll([&] { return uint64_t(1); }, run, publish) && accepted.size() == 10);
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
    request.sequence = 1;
    const auto before_wrap = calls;
    assert(exhausted.poll([] { return uint64_t(1); }, run, publish) && !response.result &&
           calls == before_wrap + 1);
    assert(exhausted.control(detach, run) && !detach.reply.error);
    request.sequence = 0;
    assert(exhausted.control(attach, run) && !attach.reply.error);
    request.sequence = 1;
    assert(exhausted.poll([] { return uint64_t(2); }, run, publish) &&
           response.result == -TU_EOVERFLOW && calls == before_wrap + 1);
    assert(exhausted.control(detach, run) && !detach.reply.error);
    puts("PASS: direct socket batching, snapshots, rights, no-replay and read retirement");
}
