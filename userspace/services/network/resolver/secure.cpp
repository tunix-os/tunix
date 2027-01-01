// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#include "secure.hpp"
#include <resolver/anchors.hpp>
#include "../../doh/protocol.hpp"
#include <tunix/dns_text.hpp>
#include <tunix/service.h>
#include <tunix/ipc.h>
#include <tunix/internal/account_ids.hpp>
#include <sys/socket.h>
#include <arpa/inet.h>
#include <pthread.h>
#include <time.h>
#include <stdio.h>
#include <unistd.h>
#include <unbound.h>
#include <unbound-event.h>

namespace network::resolver {
namespace {
using Bytes = configuration::Buffer<uint8_t>;

// Set up before starting workers. The supervisor owns this private directory
// and never replaces it under a live owner. A dead helper fails only its DNS jobs.
int helper_scope = -1;
uint64_t helper_instance{};
pthread_mutex_t setup = PTHREAD_MUTEX_INITIALIZER;

uint64_t current_helper() {
    return __atomic_load_n(&helper_instance, __ATOMIC_ACQUIRE);
}

bool stamp(uint64_t instance) {
    tunix_service_endpoint endpoint{};
    return helper_scope >= 0 && instance && !tunix_service_query(helper_scope, &endpoint) &&
           endpoint.instance == instance && current_helper() == instance &&
           endpoint.uid == tunix::accounts::core::doh;
}

int connect_helper(uint64_t instance) {
    if (!stamp(instance))
        return -1;
    const int fd = tunix_service_connect(helper_scope, tunix::doh::name, SOCK_NONBLOCK);
    if (fd >= 0 && !stamp(instance)) {
        close(fd);
        return -1;
    }
    return fd;
}

bool decode_question(View packet, Question& q) {
    size_t at = 12;
    if (packet.size < at || !Name::decode(packet.data, packet.size, at, q.name) ||
        packet.size - at < 4 || read16(packet.data + at + 2) != 1)
        return false;
    q.id = read16(packet.data);
    q.type = Type(read16(packet.data + at));
    return true;
}

// Only caches created within the same wall-clock epoch may answer. Monotonic
// retry clocks are unchanged when a user adjusts the date or SNTP steps time.
int64_t clock_epoch(uint64_t now) {
    timespec ts{};
    if (clock_gettime(CLOCK_REALTIME, &ts))
        return INT64_MIN;
    return ts.tv_sec - int64_t(now / 1000000000);
}
} // namespace

void start_protection(int directory, uint64_t instance) {
    helper_scope = directory;
    publish_helper(instance);
}

void publish_helper(uint64_t instance) {
    __atomic_store_n(&helper_instance, instance, __ATOMIC_RELEASE);
}

struct ProtectedTransport::Client {
    uint64_t id{};
    Client *next{}, *previous{}, *hash_next{};
    Attempt attempt{};
    Transport transport{};
    Context* context{};
    int ticket{};
    uint16_t local_id{};
    unsigned mode{};
    bool done{}, published{};
    Bytes answer;

    // The validator may call back synchronously on a cache hit. Copy its
    // borrowed packet, then let the next owner poll publish the result.
    static void complete(void* data, int rcode, void* wire, int size, int trust, char*, int) {
        auto& c = *static_cast<Client*>(data);
        c.done = true;
        c.ticket = 0;
        if ((rcode != 0 && rcode != 3) || !wire || size < 12 || size > UINT16_MAX ||
            (trust != 2 && !(trust == 0 && c.mode == TU_DNSSEC_VALIDATE)) ||
            !c.answer.reserve(size_t(size)))
            return;
        memcpy(c.answer.entries, wire, size_t(size));
        c.answer.count = size_t(size);
        write16(c.answer.entries, c.local_id);
    }
};

// Every subquery uses a fresh non-recycled ID from the same namespace as
// ordinary UDP/TCP events. The library owns entry until its stop callback.
struct ProtectedTransport::Exchange {
    Exchange *next{}, *previous{}, *hash_next{};
    uint64_t id{};
    uint64_t retry_at{};
    Context* context{};
    outbound_entry* entry{};
    Client* direct{};
    Question question;
    Transport mode = Transport::udp;
    bool sent{}, retired{};
    uint8_t wire[12 + 255 + 4 + 11]{};
    size_t size{};

    Attempt identity() const {
        return {id, mode == Transport::udp ? 1u : 2u};
    }
};

struct ProtectedTransport::Queue {
    socket::SocketTable<Client, &Client::id> clients;
    socket::SocketTable<Exchange, &Exchange::id> exchanges;
    Context* contexts{};
    Context* warm{};
    int fd = -1;
    uint64_t instance{};
    unsigned inflight{};
    bool blocked{};
    Bytes incoming;
};

struct ProtectedTransport::Context {
    ProtectedTransport* owner{};
    Context* next{};
    Server upstream;
    ResolverView view;
    uint64_t instance{};
    int64_t epoch{};
    uint64_t backpressure_ns{};
    unsigned users{}, udp_payload{};
    bool validating{}, reusable{}, accepting{true};
    ub_ctx* validator{};

    static void* begin(void* self, outbound_entry* entry, const unsigned char* name, size_t length,
                       unsigned type) {
        auto& context = *static_cast<Context*>(self);
        auto& ops = *context.owner;
        size_t at = 0;
        Question q;
        if (!entry || !type || type > UINT16_MAX || !length || length > 255 ||
            !Name::decode(name, length, at, q.name) || at != length)
            return nullptr;
        const auto id = ops.token_(ops.engine_);
        auto* e = ops.queue_->exchanges.create(id);
        if (!e)
            return nullptr;
        e->context = &context;
        e->entry = entry;
        q.type = Type(type);
        // RFC 8484 recommends ID zero over HTTPS. The private channel token
        // and HTTP stream bind the response, never just the DNS header.
        q.id = context.upstream.https.size() ? 0 : uint16_t(ops.random_(ops.engine_));
        e->question = q;
        e->size = query(q, e->wire, sizeof(e->wire), context.udp_payload, true);
        if (!e->size) {
            ops.queue_->exchanges.remove(*e);
            return nullptr;
        }
        return e;
    }

    static void end(void* handle) {
        auto& e = *static_cast<Exchange*>(handle);
        e.entry = nullptr;
        e.retired = true;
    }

    // Use the event API on the owner thread. It has no thread pool, listening
    // socket, config-file parser or independent route to the Internet.
    bool open(const CachePolicy& policy) {
        validator = ub_ctx_create_ub_event(nullptr);
        if (!validator || ub_tunix_transport(validator, this, begin, end))
            return false;
        auto option = [&](const char* key, const char* value) {
            const int status = ub_ctx_set_option(validator, key, value);
            if (status)
                dprintf(2, "network-srv: DNSSEC option %s %s\n", key, ub_strerror(status));
            return !status;
        };
        auto scalar = [&](const char* key, uint64_t n) {
            char text[32];
            snprintf(text, sizeof(text), "%llu", (unsigned long long)n);
            return option(key, text);
        };
        // Outer transactions own retries. Suppress autonomous restarts, TA
        // telemetry, stale replies and all downgrades. The internal caches
        // expire by signature as well as TTL. Only one idle context is kept.
        const auto bytes = policy.bytes / 8;
        reusable = policy.entries && bytes && policy.positive_ttl && policy.negative_ttl;
        if (!option("module-config:", "validator iterator") ||
            !option("trust-anchor-signaling:", "no") || !option("do-not-query-localhost:", "no") ||
            !option("qname-minimisation:", "no") || !option("serve-expired:", "no") ||
            !option("harden-dnssec-stripped:", "yes") || !option("val-permissive-mode:", "no") ||
            !option("val-max-restart:", "0") || !option("val-sig-skew-min:", "0") ||
            !option("val-sig-skew-max:", "0") || !option("outgoing-range:", "1") ||
            !option("outgoing-num-tcp:", "0") || !scalar("cache-max-ttl:", policy.positive_ttl) ||
            !scalar("cache-max-negative-ttl:", policy.negative_ttl) ||
            !scalar("msg-cache-size:", bytes ? bytes * 2 : 1) ||
            !scalar("rrset-cache-size:", bytes ? bytes * 4 : 1) ||
            !scalar("key-cache-size:", bytes ? bytes : 1) ||
            !scalar("neg-cache-size:", bytes ? bytes : 1))
            return false;
        for (auto* anchor : built_in_anchors)
            if (ub_ctx_add_ta(validator, anchor))
                return false;

        const uint32_t v4 = htonl(upstream.address);
        const void* addr = upstream.ipv6 ? static_cast<const void*>(upstream.address6.bytes) : &v4;
        char address[INET6_ADDRSTRLEN];
        return inet_ntop(upstream.ipv6 ? AF_INET6 : AF_INET, addr, address, sizeof(address)) &&
               !ub_ctx_set_fwd(validator, address);
    }
};

void ProtectedTransport::cancel(Exchange& e, uint64_t now) {
    if (!e.sent)
        return;
    if (e.context->upstream.https.size()) {
        --queue_->inflight;
        // Cancellation is best effort. A late reply cannot match a new
        // request, even when the DNS ID is the same.
        if (queue_->fd >= 0) {
            const auto& view = e.context->view;
            const tunix::doh::Request abort{
                tunix::doh::version, 0, e.id, view.view, view.generation, 0, 0, 0, 0, {}};
            send(queue_->fd, &abort, sizeof(abort), MSG_NOSIGNAL | MSG_DONTWAIT);
        }
    } else if (!stop_(native_, e.identity(), now))
        __builtin_trap();
    e.sent = false;
}

void ProtectedTransport::retire(Context& context) {
    auto& q = *queue_;
    auto** link = &q.contexts;
    while (*link != &context)
        link = &(*link)->next;
    *link = context.next;
    if (q.warm == &context)
        q.warm = nullptr;
    if (context.validator)
        ub_ctx_delete(context.validator);
    // Deleting the mesh retires every remaining subquery. Keep its handles
    // alive through that call, then release them before the parent context.
    for (auto* e = q.exchanges.first(); e;) {
        auto* next = e->next;
        if (e->context == &context)
            q.exchanges.remove(*e);
        e = next;
    }
    context.~Context();
    free(&context);
}

void ProtectedTransport::clear() {
    if (!queue_)
        return;
    if (queue_->warm)
        retire(*queue_->warm);
    for (auto* ctx = queue_->contexts; ctx; ctx = ctx->next) {
        ctx->accepting = false;
        ctx->reusable = false;
    }
}

ProtectedTransport::~ProtectedTransport() {
    if (!queue_)
        return;
    while (auto* c = queue_->clients.first())
        stop(c->attempt, 0);
    clear();
    if (queue_->fd >= 0)
        close(queue_->fd);
    queue_->~Queue();
    free(queue_);
}

Submission ProtectedTransport::start(Attempt attempt, Transport mode, const Server& server,
                                     View packet, ResolverView view, unsigned dnssec,
                                     const CachePolicy& policy, const RetryPolicy& retry,
                                     uint64_t now) {
    Question question;
    if (!decode_question(packet, question) || packet.size > sizeof(Exchange::wire))
        return Submission::failed;
    if (!queue_) {
        auto* memory = malloc(sizeof(Queue));
        if (!memory)
            return Submission::blocked;
        queue_ = new (memory) Queue;
    }
    auto& q = *queue_;
    const auto instance = server.https.size() ? current_helper() : 0;
    if (server.https.size()) {
        if (q.instance && (q.fd < 0 || instance != q.instance))
            lost(now);
        if (!instance || (q.fd < 0 && (q.fd = connect_helper(instance)) < 0))
            return Submission::failed;
        q.instance = instance;
    }
    if (q.clients.find(attempt.request))
        return Submission::failed;
    auto* client = q.clients.create(attempt.request);
    if (!client)
        return Submission::blocked;
    client->mode = dnssec;
    client->local_id = question.id;
    client->attempt = attempt;
    client->transport = mode;
    const auto epoch = clock_epoch(now);
    auto* ctx = q.contexts;
    while (ctx && (!ctx->accepting || ctx->instance != instance || !(ctx->view == view) ||
                   !(ctx->upstream == server) || ctx->validating != bool(dnssec) ||
                   (dnssec && (epoch < ctx->epoch - 1 || epoch > ctx->epoch + 1))))
        ctx = ctx->next;
    const bool fresh = !ctx;
    if (!ctx) {
        auto* memory = malloc(sizeof(Context));
        if (!memory || epoch == INT64_MIN) {
            free(memory);
            q.clients.remove(*client);
            return Submission::blocked;
        }
        ctx = new (memory) Context;
        ctx->next = q.contexts;
        q.contexts = ctx;
        ctx->owner = this;
        ctx->instance = instance;
        ctx->upstream = server;
        ctx->view = view;
        ctx->epoch = epoch;
        ctx->validating = dnssec;
        ctx->udp_payload = retry.udp_payload;
        ctx->backpressure_ns = retry.backpressure_ns;
    }
    if (ctx == q.warm)
        q.warm = nullptr;
    ++ctx->users;
    client->context = ctx;

    if (dnssec) {
        char name[4 * 255 + 1];
        const bool valid =
            tunix::dns::decode(question.name.data(), question.name.size(), name, sizeof(name));
        // libunbound initializes process-wide hash and logging state on
        // first use. Exclude only new context setup, never packet delivery.
        if (fresh)
            pthread_mutex_lock(&setup);
        const bool ok = valid && (!fresh || ctx->open(policy)) &&
                        !ub_resolve_event(ctx->validator, name, unsigned(question.type), 1, client,
                                          Client::complete, &client->ticket);
        if (fresh)
            pthread_mutex_unlock(&setup);
        if (!ok) {
            ctx->reusable = false;
            stop(attempt, now);
            return Submission::failed;
        }
    } else {
        auto* exchange = q.exchanges.create(token_(engine_));
        if (!exchange) {
            stop(attempt, now);
            return Submission::blocked;
        }
        exchange->context = ctx;
        exchange->direct = client;
        exchange->question = question;
        exchange->question.id = 0;
        exchange->size = packet.size;
        memcpy(exchange->wire, packet.data, packet.size);
        write16(exchange->wire, 0);
    }
    return Submission::accepted;
}

bool ProtectedTransport::stop(Attempt attempt, uint64_t now) {
    if (!queue_)
        return false;
    auto& q = *queue_;
    auto* c = q.clients.find(attempt.request);
    if (!c || !(c->attempt == attempt))
        return false;
    auto* ctx = c->context;
    if (c->ticket)
        ub_cancel(ctx->validator, c->ticket);
    if (!c->done) {
        // Cancelling a libunbound callback can leave shared key fetches
        // running. Let the remaining readers finish, then drain this mesh
        // even if a steady stream of unrelated questions arrives.
        ctx->reusable = false;
        ctx->accepting = false;
    }
    --ctx->users;
    for (auto* e = q.exchanges.first(); e;) {
        auto* next = e->next;
        if (e->direct == c || (!ctx->users && e->context == ctx)) {
            cancel(*e, now);
            if (e->entry) {
                // Keep the cancellation handle alive until the mesh is gone.
                ctx->reusable = false;
            } else
                q.exchanges.remove(*e);
        }
        e = next;
    }
    q.clients.remove(*c);
    if (!ctx->users) {
        if (ctx->reusable) {
            if (q.warm)
                retire(*q.warm);
            q.warm = ctx;
        } else
            retire(*ctx);
    }
    return true;
}

// Match the upstream question before the validator sees any records. A
// truncated UDP answer retries the *same* question over TCP. HTTPS never
// retries over a plaintext socket, even on truncation or malformed input.
void ProtectedTransport::receive(Exchange& e, View packet, uint64_t now) {
    const bool https = e.context->upstream.https.size();
    Response checked;
    const auto match = Response::parse(packet, e.question, checked);
    if (!https && e.mode == Transport::udp && packet.size &&
        (match == Match::unrelated || match == Match::malformed))
        return;
    if (!https && e.mode == Transport::udp && match == Match::truncated) {
        cancel(e, now);
        e.mode = Transport::tcp;
        return;
    }
    if (match != Match::okay)
        packet = {};
    if (e.entry)
        ub_tunix_reply(e.entry, packet.data, packet.size);
    else if (auto* c = e.direct) {
        c->done = true;
        if (packet.size && c->answer.reserve(packet.size)) {
            memcpy(c->answer.entries, packet.data, packet.size);
            c->answer.count = packet.size;
            write16(c->answer.entries, c->local_id);
        }
    }
    // Native reply storage is borrowed from its socket. Release only once
    // both the validator and direct client have finished consuming it.
    if (https && e.sent) {
        e.sent = false;
        --queue_->inflight;
    } else
        cancel(e, now);
    queue_->exchanges.remove(e);
}

bool ProtectedTransport::intercept(const SocketEvent& event, uint64_t now) {
    if (!queue_)
        return false;
    auto* e = queue_->exchanges.find(event.attempt.request);
    if (!e)
        return false;
    if (e->sent && e->identity() == event.attempt && e->mode == event.transport &&
        e->context->upstream == event.server && !e->context->upstream.https.size())
        receive(*e, event.failed ? View{} : event.packet, now);
    return true;
}

Submission ProtectedTransport::post(Exchange& e) {
    auto& q = *queue_;
    if (q.fd < 0 || q.instance != e.context->instance || current_helper() != q.instance)
        return Submission::failed;
    const auto& server = e.context->upstream;
    const auto& url = server.https;
    const auto& view = e.context->view;
    tunix::doh::Request header{tunix::doh::version,
                               uint32_t(url.size()),
                               e.id,
                               view.view,
                               view.generation,
                               uint16_t(server.ipv6 ? AF_INET6 : AF_INET),
                               server.port,
                               uint16_t(e.size),
                               0,
                               {}};
    if (server.ipv6)
        memcpy(header.address, server.address6.bytes, 16);
    else {
        write16(header.address, server.address >> 16);
        write16(header.address + 2, server.address);
    }
    iovec iov[]{{&header, sizeof(header)},
                {const_cast<uint8_t*>(url.begin()), url.size()},
                {e.wire, e.size}};
    msghdr message{};
    message.msg_iov = iov;
    message.msg_iovlen = 3;
    const auto sent = sendmsg(q.fd, &message, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (sent == ssize_t(sizeof(header) + url.size() + e.size)) {
        ++q.inflight;
        return Submission::accepted;
    }
    if (sent < 0 && (errno == EAGAIN || errno == EINTR)) {
        q.blocked = true;
        return Submission::blocked;
    }
    // The old channel may be idle when its peer exits. Do not keep a
    // broken descriptor and let every subsequent query fail on it.
    if (sent < 0 && (errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN)) {
        close(q.fd);
        q.fd = -1;
    }
    return Submission::failed;
}

void ProtectedTransport::lost(uint64_t now) {
    auto& q = *queue_;
    if (q.fd >= 0)
        close(q.fd);
    q.fd = -1;
    q.instance = 0;
    q.blocked = false;
    for (auto* e = q.exchanges.first(); e;) {
        auto* next = e->next;
        if (e->context->upstream.https.size() && e->sent)
            receive(*e, {}, now);
        e = next;
    }
}

bool ProtectedTransport::https_input(uint64_t now) {
    auto& q = *queue_;
    if (!q.inflight)
        return false;
    // At most one DNS message plus the reply header per record.
    constexpr size_t maximum = sizeof(tunix::doh::Reply) + UINT16_MAX;
    if (!q.incoming.reserve(maximum)) {
        lost(now);
        return false;
    }
    const auto n = recv(q.fd, q.incoming.entries, maximum, MSG_DONTWAIT | MSG_TRUNC);
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
        return false;
    tunix::doh::Reply header{};
    if (n >= ssize_t(sizeof(header)))
        memcpy(&header, q.incoming.entries, sizeof(header));
    if (header.abi != tunix::doh::version || header.reserved || header.wire_bytes > UINT16_MAX ||
        n != ssize_t(sizeof(header) + header.wire_bytes)) {
        lost(now);
        return false;
    }
    auto* e = q.exchanges.find(header.token);
    if (e && e->sent && !e->retired && e->context->upstream.https.size()) {
        auto* wire = q.incoming.entries + sizeof(header);
        View packet{wire, header.wire_bytes};
        // RFC 8484 §5.1. Age applies to every RR before either cache
        // sees it. OPT uses the TTL field for flags, including the DO bit.
        Response checked;
        if (header.age && Response::parse(packet, e->question, checked) == Match::okay) {
            auto records = checked.records();
            Record r;
            while (records.next(r)) {
                if (r.type == Type::opt)
                    continue;
                const auto ttl = r.ttl > header.age ? r.ttl - header.age : 0;
                write16(wire + r.offset - 6, ttl >> 16);
                write16(wire + r.offset - 4, ttl);
            }
        }
        receive(*e, packet, now);
    }
    return true;
}

bool ProtectedTransport::poll(uint64_t now, unsigned budget, SocketEvent& event) {
    if (!queue_ || !queue_->clients.first())
        return false;
    auto& q = *queue_;
    if (q.instance && (q.fd < 0 || current_helper() != q.instance))
        lost(now);
    q.blocked = false;
    for (unsigned n = 0; n < budget && https_input(now); ++n) {
    }
    for (auto* e = q.exchanges.first(); e && budget;) {
        auto* next = e->next;
        if (e->retired) {
            cancel(*e, now);
            q.exchanges.remove(*e);
            --budget;
        } else if (!e->sent && e->retry_at <= now) {
            const auto& server = e->context->upstream;
            const auto status = server.https.size() ? post(*e)
                                                    : send_(native_, e->identity(), e->mode, server,
                                                            {e->wire, e->size}, now);
            e->sent = status == Submission::accepted;
            if (status == Submission::failed)
                receive(*e, {}, now);
            else if (status == Submission::blocked && !server.https.size()) {
                // DS and DNSKEY exchanges share the regular socket budget.
                // Retry capacity pressure on the owner's monotonic timer.
                // The original transaction deadline still bounds the wait.
                const auto delay = e->context->backpressure_ns;
                e->retry_at = delay >= UINT64_MAX - now ? UINT64_MAX - 1 : now + delay;
            }
            --budget;
        }
        e = next;
    }
    for (auto& c : q.clients) {
        if (c.done && !c.published) {
            c.published = true;
            event = {c.attempt,
                     c.transport,
                     c.context->upstream,
                     {c.answer.entries, c.answer.count},
                     !c.answer.count};
            return true;
        }
    }
    return false;
}

bool ProtectedTransport::interest(pollfd& out) const {
    if (!queue_ || queue_->fd < 0 || (!queue_->blocked && !queue_->inflight))
        return false;
    out = {queue_->fd, short(POLLIN | (queue_->blocked ? POLLOUT : 0)), 0};
    return true;
}

uint64_t ProtectedTransport::next_deadline() const {
    uint64_t next = UINT64_MAX;
    if (queue_) {
        for (const auto& c : queue_->clients)
            if (c.done && !c.published)
                return 0;
        for (const auto& e : queue_->exchanges) {
            if (e.retired)
                return 0;
            if (!e.sent && e.retry_at < next &&
                (!e.context->upstream.https.size() || !queue_->blocked))
                next = e.retry_at;
        }
    }
    return next;
}
} // namespace network::resolver
