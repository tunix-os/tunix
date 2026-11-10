// Host-only nonblocking transport adapter for the production transaction engine.
// This is qualification infrastructure, not the network-srv socket implementation.
#include "userspace/services/network/resolver/transaction.hpp"
#include "userspace/services/network/resolver/answer.hpp"
#include "userspace/services/network/resolver/tcp_frame.hpp"
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <poll.h>
#include <errno.h>
#include <stdlib.h>
#include <assert.h>
#include <chrono>
#include <optional>
#include <stdio.h>

using namespace network::resolver;

namespace {
uint64_t now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

struct Random {
    uint32_t operator()() {
        uint32_t value;
        // Host test entropy only; native integration uses Tunix's CSPRNG.
        assert(getentropy(&value, sizeof(value)) == 0);
        return value;
    }
};

struct Io {
    int fd = -1;
    Attempt key;
    Server server;
    Transport transport{};
    bool connecting{}, completed{};
    unsigned starts{}, stops{};
    Resolution result{};
    unsigned rcode{};
    uint8_t tx[284]{};
    size_t tx_size{}, tx_at{};
    uint8_t message[65535]{};
    std::optional<TcpFrame> frame;
    AnswerWorkspace workspace;
    Selection selection;

    Submission start(Attempt attempt, Transport mode, const Server& target, View query) {
        assert(fd == -1 && query.size <= 282);
        const int opened = socket(
            AF_INET,
            (mode == Transport::udp ? SOCK_DGRAM : SOCK_STREAM) | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
        if (opened < 0)
            return Submission::failed;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(target.address);
        address.sin_port = htons(target.port);
        const auto connected =
            connect(opened, reinterpret_cast<sockaddr*>(&address), sizeof(address));
        if (connected && errno != EINPROGRESS) {
            close(opened);
            return Submission::failed;
        }
        fd = opened;
        key = attempt;
        server = target;
        transport = mode;
        connecting = connected != 0;
        tx_at = 0;
        ++starts;
        if (mode == Transport::tcp) {
            tx[0] = query.size >> 8;
            tx[1] = query.size;
            memcpy(tx + 2, query.data, query.size);
            tx_size = query.size + 2;
            frame.emplace(message, sizeof(message));
        } else {
            memcpy(tx, query.data, query.size);
            tx_size = query.size;
        }
        return Submission::accepted;
    }

    void stop(Attempt attempt) {
        assert(fd >= 0 && attempt == key);
        close(fd);
        fd = -1;
        ++stops;
        frame.reset();
    }

    Acceptance classify(const Response& response) {
        const auto result = select_answer(response, workspace, selection);
        if (result == SelectionStatus::capacity)
            return Acceptance::capacity;
        return result == SelectionStatus::okay ? Acceptance::accept : Acceptance::next_server;
    }

    void complete(uint64_t request, Resolution outcome, const Response* response) {
        assert(request && !completed);
        completed = true;
        result = outcome;
        if (outcome == Resolution::answer) {
            assert(response);
            rcode = response->rcode;
            const auto& result = selection.answer;
            assert(result.kind == AnswerKind::nxdomain ||
                   (result.kind == AnswerKind::positive && result.count == 1));
            if (result.kind == AnswerKind::positive) {
                const uint8_t expected[]{192, 0, 2, 42};
                assert(!memcmp(result.addresses[0], expected, 4));
            }
        } else
            assert(!response);
    }

    void turn(Transaction& transaction) {
        if (fd < 0)
            return;
        pollfd p{fd, short(POLLIN | ((connecting || tx_at < tx_size) ? POLLOUT : 0)), 0};
        const auto polled = poll(&p, 1, 5);
        if (polled < 0) {
            assert(errno == EINTR);
            return;
        }
        if (!polled)
            return;
        if (connecting && p.revents & (POLLOUT | POLLERR | POLLHUP)) {
            int error = 0;
            socklen_t length = sizeof(error);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) || error) {
                transaction.failed(key, now(), *this);
                return;
            }
            connecting = false;
        }
        if (!connecting && tx_at < tx_size && (p.revents & POLLOUT)) {
            const auto sent = send(fd, tx + tx_at, tx_size - tx_at, MSG_NOSIGNAL);
            if (sent < 0) {
                if (errno == EAGAIN || errno == EINTR)
                    return;
                transaction.failed(key, now(), *this);
                return;
            }
            if (transport == Transport::udp && size_t(sent) != tx_size) {
                transaction.failed(key, now(), *this);
                return;
            }
            tx_at += size_t(sent);
        }
        if (!(p.revents & (POLLIN | POLLERR | POLLHUP)))
            return;
        uint8_t input[2048];
        const auto received = recv(fd, input, sizeof(input), 0);
        if (received < 0) {
            if (errno == EAGAIN || errno == EINTR)
                return;
            transaction.failed(key, now(), *this);
            return;
        }
        if (transport == Transport::udp) {
            // Connected UDP filters foreign endpoints; identity is socket-bound.
            transaction.receive(key, transport, server, {input, size_t(received)}, now(), *this);
            return;
        }
        if (!received) {
            transaction.failed(key, now(), *this);
            return;
        }
        size_t at = 0;
        while (at < size_t(received)) {
            size_t used = 0;
            const auto state = frame->feed({input + at, size_t(received) - at}, used);
            at += used;
            if (state == TcpFrame::State::malformed || state == TcpFrame::State::capacity) {
                transaction.failed(key, now(), *this);
                return;
            }
            if (state == TcpFrame::State::complete) {
                transaction.receive(key, transport, server, frame->message(), now(), *this);
                if (fd < 0)
                    return; // Completion/retry retired this frame/socket.
                assert(frame->release());
            } else
                assert(used);
        }
    }
};
}

int main(int argc, char** argv) {
    assert(argc == 3);
    const Server servers[]{{0x7f000001, uint16_t(atoi(argv[1])), 0, 0},
                           {0x7f000001, uint16_t(atoi(argv[2])), 0, 0}};
    const char* cases[]{"plain.example",     "tc.example",    "edns.example", "failover.example",
                        "malformed.example", "eof.example",   "nx.example",   "referral.example",
                        "poison.example",    "alias.example", "drop.example"};
    uint64_t request = 1;
    for (const auto* text : cases) {
        Name name;
        assert(Name::parse(text, strlen(text), name));
        Transaction transaction;
        Io io;
        Random random;
        RetryPolicy policy;
        policy.retry_ns = 150000000;
        policy.retry_cap_ns = 300000000;
        policy.timeout_ns = 2000000000;
        policy.rounds = 2;
        assert(transaction.begin(request++, name, Type::a, servers, 2, policy, now()));
        const auto bound = now() + 4000000000;
        while (!transaction.done()) {
            assert(now() < bound);
            transaction.drive(now(), io, random);
            io.turn(transaction);
            if (io.fd < 0 && !transaction.done()) {
                // A ready retry is local work; it must not wait for another edge.
                assert(transaction.next_deadline() == 0);
            }
        }
        assert(io.completed && io.fd == -1 && io.starts == io.stops);
        assert(io.result ==
               (!strcmp(text, "drop.example") ? Resolution::timeout : Resolution::answer));
        assert(io.rcode == (!strcmp(text, "nx.example") ? 3u : 0u));
        printf("DNS peer: %s attempts=%u retired=%u passed\n", text, io.starts, io.stops);
    }
}
