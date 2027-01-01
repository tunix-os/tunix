// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/internal/doh.h>
#include "funded.hpp"
#include <tunix/network_receive.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/user_iovecs.hpp>
#include <kernel/network_socket.hpp>
#include <kernel/ipc.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/preempt.hpp>
#include <kernel/ram_copy.hpp>
#include <kernel/tuning.hpp>
#include <tunix/network_socket.hpp>
#include <tunix/socket_options.h>
#include <tunix/network_management.h>
#include <tunix/network_context.h>
#include <tunix/service.h>
#include <tunix/network_direct.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::network_socket {
namespace {
namespace wire = ::network::socket;
SpinLock lock;
thread::WaitQueue events;
uint64_t next_endpoint = 1, next_request = 1;
// Kernel-owned advisory generation, never writable by clients. It intentionally
// covers all providers: a spurious scan grants no authority. Saturation fails
// enrollment rather than wrapping a waiter into an indistinguishable epoch.
uint64_t event_sequence = 1;
constexpr uint64_t readiness_mask = TU_POLLIN | TU_POLLOUT | TU_POLLERR | TU_POLLHUP | TU_POLLRDHUP;

void signal_provider() {
    auto value = __atomic_load_n(&event_sequence, __ATOMIC_RELAXED);
    while (value != INT64_MAX &&
           !__atomic_compare_exchange_n(&event_sequence, &value, value + 1, false, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
    }
    events.wake_all();
}

constexpr bool ipv6(unsigned kind) {
    return kind == 5 || kind == 6;
}

constexpr bool stream(unsigned kind) {
    return kind == 1 || kind == 5;
}

/** Canonical private address, never copied as a native wire envelope. */
struct AddressValue : wire::Address6 {
    bool ipv6{};
};

size_t address_bytes(unsigned kind) {
    return ipv6(kind) ? sizeof(wire::Address6) : sizeof(wire::Address);
}

size_t datagram_bytes(unsigned kind) {
    return ipv6(kind) ? sizeof(wire::Datagram6) : sizeof(wire::Datagram);
}

size_t maximum_data(unsigned kind) {
    if (!stream(kind))
        return ipv6(kind) ? wire::ipv6_udp_payload : wire::ipv4_udp_payload;
    const auto capacity = wire::maximum_payload - datagram_bytes(kind);
    return capacity < 8164 ? capacity : 8164;
}

void store_address(void* bytes, const AddressValue& address) {
    if (address.ipv6) {
        x86::copy_ram(bytes, static_cast<const wire::Address6*>(&address), sizeof(wire::Address6));
    } else {
        wire::Address value{};
        x86::copy_ram(value.address, address.address, 4);
        x86::copy_ram(value.port, address.port, 2);
        x86::copy_ram(bytes, &value, sizeof(value));
    }
}

bool load_address(unsigned kind, const void* bytes, AddressValue& address) {
    address = {};
    address.ipv6 = ipv6(kind);
    if (address.ipv6) {
        x86::copy_ram(static_cast<wire::Address6*>(&address), bytes, sizeof(wire::Address6));
    } else {
        wire::Address value;
        x86::copy_ram(&value, bytes, sizeof(value));
        x86::copy_ram(address.address, value.address, 4);
        x86::copy_ram(address.port, value.port, 2);
        x86::copy_ram(address.reserved, value.reserved, 2);
    }
    return !address.reserved[0] && !address.reserved[1];
}

struct Endpoint;
struct Rpc;

struct Provider {
    ObjectNode index;
    user::Process* process = nullptr;
    uint64_t incarnation = 0;
    bool active = false;
    unsigned owners = 2;
    Rpc *rpc_head{}, *rpc_tail{}, *rpc_pending{};
    Endpoint *release_head{}, *release_tail{}, *release_unfetched{};
    bool prefer_release = false; // Bounded alternation against continuous RPC admission.
    unsigned families = 0;

    struct Lane {
        unsigned next = 0;
        bool queued = false;
    };

    OwnedArray<Lane> direct_lanes;
    unsigned direct_head = 0, direct_tail = 0; // One-based indices.
    size_t queued_commands = 0;
    bool takes_work = false;

    bool kick(unsigned owner) {
        auto& lane = direct_lanes[owner];
        if (lane.queued)
            return false;
        lane.queued = true;
        if (direct_tail)
            direct_lanes[direct_tail - 1].next = owner + 1;
        else
            direct_head = owner + 1;
        direct_tail = owner + 1;
        return true;
    }

    unsigned take_owner() {
        const auto owner = direct_head - 1;
        auto& lane = direct_lanes[owner];
        direct_head = lane.next;
        if (!direct_head)
            direct_tail = 0;
        lane = {};
        return owner;
    }
};

ObjectIndex providers;

struct Endpoint {
    service_binding::FlagMirror* mirrors = nullptr; // Protected by binding_authority.
    thread::Mutex operation;
    ipc::PollSource poll;
    thread::WaitQueue changes; // Mediated readiness and read-lease sequence waiters.
    ObjectNode identity_node, remote_node;
    Endpoint *release_previous{}, *release_next{};
    uint64_t provider = 0, number = 0, remote = 0, ready_sequence = 0, release_request = 0;
    uint32_t ready = 0, type = 2;
    uint64_t receive_timeout = 0, send_timeout = 0;
    unsigned references = 1; // Registry owner and transient wake pins.
    bool alive = false, closing = false;
    bool dns_https = false; // Outbound TCP to the parent provider's approved DNS destinations.
};

ObjectIndex endpoints, remote_endpoints; // Both protected by the broker lock.
ipc::SocketMemoryBudget endpoint_memory;
ipc::SocketMemoryBudget datagram_memory;
constexpr size_t endpoint_charge = sizeof(Endpoint) + sizeof(vfs::File);
using EndpointKey = unsigned __int128;

EndpointKey endpoint_key(uint64_t provider, uint64_t number) {
    return (EndpointKey{provider} << 64) | number;
}

Endpoint* lookup_endpoint(const ObjectIndex& index, uint64_t provider, uint64_t number) {
    auto* node = index.find(endpoint_key(provider, number));
    return node ? static_cast<Endpoint*>(node->object) : nullptr;
}

bool publish_remote(Endpoint& e, uint64_t remote) {
    if (!remote_endpoints.insert(e.remote_node, endpoint_key(e.provider, remote), &e))
        return false;
    e.remote = remote;
    return true;
}

void forget_remote(Endpoint& e) {
    if (e.remote) {
        if (!remote_endpoints.remove(e.remote_node))
            debug::panic("network", "lost socket remote index");
        e.remote = 0;
    }
}

void retain_endpoint(Endpoint& e) {
    __atomic_add_fetch(&e.references, 1u, __ATOMIC_RELAXED);
}

void put_endpoint(Endpoint& e) {
    if (__atomic_sub_fetch(&e.references, 1u, __ATOMIC_ACQ_REL))
        return;
    e.~Endpoint();
    ipc::funded::deallocate(&e);
    endpoint_memory.uncharge(endpoint_charge);
}

// Under the broker lock, drop index ownership. Free after unlocking, including
// disconnects that retire many prepaid RELEASE records at once.
struct RetiredEndpoints {
    Endpoint* head{};
    Endpoint* disconnected{};

    void add(Endpoint& e) {
        forget_remote(e);
        if (!endpoints.remove(e.identity_node))
            debug::panic("network", "lost socket identity");
        e.release_next = head;
        head = &e;
    }

    void detach_releases(Provider& p) {
        disconnected = p.release_head;
        p.release_head = p.release_tail = p.release_unfetched = nullptr;
    }

    ~RetiredEndpoints() {
        // The provider is already inactive. Unlink one record at a time so a
        // large disconnect does not hold IRQ exclusion across the entire FIFO.
        while (disconnected) {
            auto* e = disconnected;
            disconnected = e->release_next;
            LockedIrq guard(lock);
            add(*e);
        }
        while (head) {
            auto* e = head;
            head = e->release_next;
            put_endpoint(*e);
        }
    }
};

void queue_release(Provider& p, Endpoint& e) {
    // Keep fetched entries in the same list until their exact replies arrive.
    // Only NEXT advances the first-unfetched cursor in the normal path.
    e.release_previous = p.release_tail;
    if (p.release_tail)
        p.release_tail->release_next = &e;
    else
        p.release_head = &e;
    p.release_tail = &e;
    if (!p.release_unfetched)
        p.release_unfetched = &e;
    ++p.queued_commands;
}

void remove_release(Provider& p, Endpoint& e) {
    if (e.release_previous)
        e.release_previous->release_next = e.release_next;
    else
        p.release_head = e.release_next;
    if (e.release_next)
        e.release_next->release_previous = e.release_previous;
    else
        p.release_tail = e.release_previous;
    if (p.release_unfetched == &e)
        p.release_unfetched = e.release_next;
    e.release_previous = e.release_next = nullptr;
}

/** Large datagram backing can outlive the sleeping RPC during provider copyout. */
struct BulkDatagram {
    size_t size;
    unsigned refs;

    uint8_t* data() {
        return reinterpret_cast<uint8_t*>(this + 1);
    }

    void retain() {
        __atomic_add_fetch(&refs, 1, __ATOMIC_RELAXED);
    }

    void put() {
        if (!__atomic_sub_fetch(&refs, 1, __ATOMIC_ACQ_REL)) {
            const auto charge = sizeof(*this) + size;
            ipc::funded::deallocate(this);
            datagram_memory.uncharge(charge);
        }
    }
};

struct DatagramLease {
    BulkDatagram* data{};
    DatagramLease() = default;
    DatagramLease(const DatagramLease&) = delete;
    DatagramLease& operator=(const DatagramLease&) = delete;

    ~DatagramLease() {
        if (data)
            data->put();
    }

    long allocate(size_t bytes) {
        const auto charge = sizeof(BulkDatagram) + bytes;
        if (!datagram_memory.charge(charge))
            return -TU_ENOBUFS;
        auto* storage = ipc::funded::allocate(charge, alignof(BulkDatagram));
        if (!storage) {
            datagram_memory.uncharge(charge);
            return -TU_ENOMEM;
        }
        data = new (storage) BulkDatagram{bytes, 1};
        return 0;
    }
};

struct Rpc {
    // One record lives on each sleeping caller's kernel stack. The caller
    // owns its existing wire envelope until reply or retirement wakes it.
    wire::Message& message;
    DatagramLease* datagram;
    size_t receive_limit, receive_prefix;
    ObjectNode index;
    thread::WaitQueue completion;
    Rpc *queue_next{}, *pending_previous{}, *pending_next{};
    bool fetched{}, done{}, copying{};

    Rpc(wire::Message& input, DatagramLease* bulk, size_t limit, size_t prefix)
        : message(input), datagram(bulk), receive_limit(limit), receive_prefix(prefix) {}
};

ObjectIndex requests;

bool matches_reply(const Rpc& rpc, const wire::Reply& reply) {
    const auto& request = rpc.message.request;
    return reply.abi_version == wire::version && reply.operation == request.operation &&
           reply.request == request.request && reply.endpoint == request.endpoint &&
           reply.incarnation == request.incarnation && reply.cookie == request.cookie &&
           reply.error <= 4095 && reply.payload_bytes <= rpc.receive_limit &&
           unsigned(reply.outcome) >= 1 && unsigned(reply.outcome) <= 4;
}

// Broker lock held. The wait predicate takes no locks, and the caller
// reacquires the broker lock before its stack record can go out of scope.
void complete_rpc(Rpc& rpc) {
    __atomic_store_n(&rpc.done, true, __ATOMIC_RELEASE);
    rpc.completion.wake_one();
}

void queue_rpc(Provider& p, Rpc& rpc) {
    const auto id = rpc.message.request.request;
    if (!requests.insert(rpc.index, endpoint_key(p.incarnation, id), &rpc))
        debug::panic("network", "duplicate copied RPC identity");
    rpc.pending_next = p.rpc_pending;
    if (p.rpc_pending)
        p.rpc_pending->pending_previous = &rpc;
    p.rpc_pending = &rpc;
    if (p.rpc_tail)
        p.rpc_tail->queue_next = &rpc;
    else
        p.rpc_head = &rpc;
    p.rpc_tail = &rpc;
    ++p.queued_commands;
}

void unlink_rpc(Provider& p, Rpc& rpc) {
    if (rpc.pending_previous)
        rpc.pending_previous->pending_next = rpc.pending_next;
    else
        p.rpc_pending = rpc.pending_next;
    if (rpc.pending_next)
        rpc.pending_next->pending_previous = rpc.pending_previous;
    if (!requests.remove(rpc.index))
        debug::panic("network", "lost copied RPC identity");
}

struct ProviderRetirement {
    RetiredEndpoints endpoints;
    Rpc* requests_to_fail{};

    void fail_requests() {
        while (auto* rpc = requests_to_fail) {
            requests_to_fail = rpc->pending_next;
            LockedIrq guard(lock);
            if (!requests.remove(rpc->index))
                debug::panic("network", "lost retiring RPC identity");
            rpc->message.reply = {};
            rpc->message.reply.error = TU_EIO;
            rpc->message.reply.outcome = wire::Outcome::unknown;
            complete_rpc(*rpc);
        }
    }

    ~ProviderRetirement() {
        fail_requests();
    }
};

struct Buffer {
    wire::Message* message;

    Buffer()
        : message(static_cast<wire::Message*>(memory::allocate_zeroed(1, sizeof(wire::Message)))) {}

    ~Buffer() {
        memory::deallocate(message);
    }
};

Provider* registered_provider(uint64_t identity) {
    auto* node = providers.find(identity);
    return node ? static_cast<Provider*>(node->object) : nullptr;
}

Provider* provider(uint64_t identity) {
    auto* p = registered_provider(identity);
    return p && p->active ? p : nullptr;
}

// Readiness waiters can reenter the broker. Hold each endpoint alive across
// its wake, and walk only the affected provider's live identities.
void wake_endpoint(Endpoint* e, bool notify_poll = true) {
    if (!e)
        return;
    e->changes.wake_all();
    if (notify_poll)
        e->poll.notify();
    put_endpoint(*e);
}

void notify(uint64_t identity) {
    events.wake_all();
    bindings.wake();
    uint64_t next = 1, last;
    {
        LockedIrq guard(lock);
        last = next_endpoint - 1;
    }
    for (;;) {
        Endpoint* e;
        {
            LockedIrq guard(lock);
            const auto* node = endpoints.lower_bound(endpoint_key(identity, next));
            if (!node || uint64_t(node->key >> 64) != identity || uint64_t(node->key) > last)
                return;
            e = static_cast<Endpoint*>(node->object);
            next = e->number + 1;
            if (e->alive)
                retain_endpoint(*e);
            else
                e = nullptr;
        }
        wake_endpoint(e);
        if (!next)
            return;
    }
}

void disconnect(uint64_t identity, ProviderRetirement& retired) {
    auto* p = provider(identity);
    if (!p)
        return;
    bindings.disconnected(identity);
    p->active = false;
    // Keep the one-shot claim until role retirement. Exact replies already
    // published win over a later disconnect. Fail the detached pending RPCs
    // individually after dropping the broker lock.
    retired.requests_to_fail = p->rpc_pending;
    p->rpc_pending = p->rpc_head = p->rpc_tail = nullptr;
    retired.endpoints.detach_releases(*p);
    p->queued_commands = 0;
}

void disconnect_provider(uint64_t identity) {
    ProviderRetirement retired;
    {
        LockedIrq guard(lock);
        disconnect(identity, retired);
    }
    retired.fail_requests();
    notify(identity);
}

Endpoint* publish_readiness(Endpoint& e, uint64_t sequence, uint64_t ready, bool& notify_poll) {
    if (sequence <= e.ready_sequence)
        return nullptr;
    // A lease waiter needs every sequence advance. A poll subscriber needs a
    // new ready bit, not another writable edge on each unsuccessful read.
    // If publications coalesced or arrived out of order a transition may be
    // hidden in the gap, so recheck the current level in that case too.
    notify_poll = (ready & ~e.ready) || (ready && sequence != e.ready_sequence + 1);
    e.ready = ready;
    e.ready_sequence = sequence;
    retain_endpoint(e);
    return &e;
}

bool completed(void* p) {
    return __atomic_load_n(&static_cast<Rpc*>(p)->done, __ATOMIC_ACQUIRE);
}

long call_once(Endpoint& endpoint, wire::Message& message, DatagramLease* datagram = nullptr,
               size_t receive_limit = wire::maximum_payload) {
    if (!preempt::can_block())
        return -TU_EINVAL;
    const auto prefix = message.request.operation == wire::Operation::receive &&
                                receive_limit > wire::maximum_payload
                            ? datagram_bytes(endpoint.type)
                            : 0;
    Rpc rpc(message, datagram, receive_limit, prefix);
    {
        LockedIrq guard(lock);
        auto* current = provider(endpoint.provider);
        if (!current)
            return -TU_EIO;
        if (!next_request || next_request >= (uint64_t(1) << 63))
            return -TU_EOVERFLOW;
        message.request.abi_version = wire::version;
        message.request.request = next_request++;
        message.request.endpoint =
            message.request.operation == wire::Operation::create ? 0 : endpoint.remote;
        message.request.incarnation = endpoint.provider;
        message.request.cookie = endpoint.number;
        message.reply = {};
        queue_rpc(*current, rpc);
    }
    signal_provider();
    rpc.completion.wait(completed, &rpc, clock::now() + 5000000000ull);
    ProviderRetirement retired;
    {
        LockedIrq guard(lock);
        if (rpc.done) {
            return message.reply.outcome == wire::Outcome::unknown ? -TU_EIO
                   : message.reply.error                           ? -long(message.reply.error)
                                                                   : 0;
        }
#if TUNIX_PERF_TESTS
        KLOG(warning, "network", "RPC timeout op=%u request=%u endpoint=%u cookie=%u fetched=%u",
             uint64_t(message.request.operation), message.request.request, message.request.endpoint,
             message.request.cookie, uint64_t(rpc.fetched));
#endif
        disconnect(endpoint.provider, retired);
    }
    retired.fail_requests();
    notify(endpoint.provider);

    // A concurrent retirement can already own this request. After disconnect
    // no progress from userspace is needed, but the stack must stay live until
    // the kernel unlinks and completes it.
    rpc.completion.wait(completed, &rpc, UINT64_MAX);
    {
        LockedIrq guard(lock);
        if (!rpc.done)
            debug::panic("network", "copied RPC escaped retirement");
    }
    return -TU_EIO;
}

// Direct receive leases live outside the mediated operation mutex. A copied
// control request may wait for that exact owner's publication to advance, but
// only after the provider explicitly proves that its rejected command had no
// effects. Direct ACK/cancel never needs this mutex and can release the lease.
long call(Endpoint& endpoint, wire::Message& message, DatagramLease* datagram = nullptr,
          size_t receive_limit = wire::maximum_payload) {
    const auto deadline = clock::now() + 5000000000ull;
    for (;;) {
        const auto result = call_once(endpoint, message, datagram, receive_limit);
        if (result != -TU_EBUSY || message.reply.outcome != wire::Outcome::rejected_no_effect)
            return result;

        struct State {
            Endpoint* endpoint;
            uint64_t sequence;
        } state{&endpoint, message.state_sequence};

        const auto changed = [](void* pointer) {
            const auto& state = *static_cast<State*>(pointer);
            LockedIrq guard(lock);
            return !provider(state.endpoint->provider) || state.endpoint->closing ||
                   state.endpoint->ready_sequence > state.sequence;
        };
        user::InterruptWait registration(endpoint.changes);
        const auto waited = endpoint.changes.wait(changed, &state, deadline, true);
        if (waited != thread::WaitResult::ready)
            return waited == thread::WaitResult::interrupted ? -TU_EINTR : -TU_EAGAIN;
        {
            LockedIrq guard(lock);
            if (!provider(endpoint.provider) || endpoint.closing)
                return -TU_EIO;
        }
        if (clock::now() >= deadline)
            return -TU_EAGAIN;
    }
}

long finish(Endpoint& endpoint, wire::Message& message, bool success) {
    const auto original = message.reply;
    message.request = {};
    message.request.operation = success ? wire::Operation::acknowledge : wire::Operation::cancel;
    message.request.argument[0] = original.request;
    message.request.argument[1] = original.token;
    auto result = call(endpoint, message);
    if (!result && (message.reply.outcome != wire::Outcome::completed ||
                    message.reply.payload_bytes || message.reply.token || message.reply.result))
        result = -TU_EIO;
    if (result) {
        disconnect_provider(endpoint.provider);
    }
    return result;
}

unsigned ready(vfs::File& file) {
    auto& e = *static_cast<Endpoint*>(file.context);
    LockedIrq guard(lock);
    return !provider(e.provider) || e.closing ? TU_POLLERR | TU_POLLHUP : e.ready;
}

long wait(Endpoint& e, vfs::File& file, bool writing, unsigned flags, uint64_t deadline) {
    if ((__atomic_load_n(&file.flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK) ||
        (flags & TU_MSG_DONTWAIT))
        return -TU_EAGAIN;

    struct State {
        Endpoint* endpoint;
        unsigned bit;
    } state{&e, writing ? TU_POLLOUT : TU_POLLIN};

    const auto predicate = [](void* p) {
        auto& s = *static_cast<State*>(p);
        LockedIrq guard(lock);
        return !provider(s.endpoint->provider) || s.endpoint->closing ||
               (s.endpoint->ready & (s.bit | TU_POLLERR | TU_POLLHUP));
    };
    user::InterruptWait registration(e.changes);
    const auto result = e.changes.wait(predicate, &state, deadline, true);
    if (result == thread::WaitResult::ready) {
        LockedIrq guard(lock);
        // close_last wakes pinned operations before final File reclamation.
        // A blocked accept/connect must leave, not reissue EAGAIN in a busy loop
        // while its own File pin prevents the provider RELEASE from running.
        if (e.closing || !provider(e.provider))
            return -TU_EIO;
    }
    return result == thread::WaitResult::interrupted ? -TU_EINTR
           : result == thread::WaitResult::ready     ? 0
                                                     : -TU_EAGAIN;
}

void close_last(vfs::File& file) {
    auto& e = *static_cast<Endpoint*>(file.context);
    {
        LockedIrq guard(lock);
        e.closing = true;
    }
    e.changes.wake_all();
    e.poll.notify();
}

void release(vfs::File& file) {
    auto& e = *static_cast<Endpoint*>(file.context);
    RetiredEndpoints retired;
    bool queued = false;
    {
        LockedIrq guard(lock);
        e.alive = false;
        e.closing = true;
        auto* current = provider(e.provider);
        if (!e.remote || !current)
            retired.add(e);
        else {
            queue_release(*current, e);
            queued = true;
        }
    }
    if (queued)
        signal_provider(); // Final RELEASE storage was funded by endpoint admission.
}

long transfer(vfs::File& file, vfs::Transfer& bytes, size_t capacity, unsigned flags, bool send,
              const AddressValue* destination = nullptr, AddressValue* source = nullptr,
              bool (*metadata)(void*, const AddressValue&, unsigned) = nullptr,
              void* metadata_context = nullptr) {
    if (flags & ~unsigned(TU_MSG_DONTWAIT | TU_MSG_NOSIGNAL | TU_MSG_PEEK | TU_MSG_TRUNC))
        return -TU_ENOTSUP;
    if (send && (flags & (TU_MSG_PEEK | TU_MSG_TRUNC)))
        return -TU_ENOTSUP;
    auto& e = *static_cast<Endpoint*>(file.context);
    if (stream(e.type) && (flags & TU_MSG_TRUNC))
        return -TU_ENOTSUP;
    if (send && capacity > maximum_data(e.type)) {
        if (!stream(e.type))
            return -TU_EMSGSIZE;
        capacity = maximum_data(e.type); // Stream writes may accept a bounded prefix.
    }
    e.operation.lock();
    const auto timeout = send ? e.send_timeout : e.receive_timeout;
    e.operation.unlock();
    const auto now = clock::now();
    const auto deadline = timeout && timeout < UINT64_MAX - now ? now + timeout : UINT64_MAX;
    for (;;) {
        e.operation.lock();
        bool closing;
        {
            LockedIrq guard(lock);
            closing = e.closing;
        }
        if (closing) {
            e.operation.unlock();
            return -TU_EIO;
        }
        Buffer storage;
        if (!storage.message) {
            e.operation.unlock();
            return -TU_ENOMEM;
        }
        auto& m = *storage.message;
        DatagramLease datagram;
        size_t receive_limit = wire::maximum_payload;
        m.uid = user::credentials(*user::current_task()->process).user.effective;
        m.request.operation = send ? wire::Operation::send : wire::Operation::receive;
        if (send) {
            m.request.argument[0] = 1 | ((flags & TU_MSG_NOSIGNAL) ? 2 : 0);
            m.request.argument[1] = destination ? 1 : 0;
            const size_t prefix = destination ? address_bytes(e.type) : 0;
            m.request.payload_bytes = prefix + capacity;
            auto* payload = m.data;
            if (m.request.payload_bytes > wire::maximum_payload) {
                if (const auto error = datagram.allocate(m.request.payload_bytes)) {
                    e.operation.unlock();
                    return error;
                }
                payload = datagram.data->data();
            }
            if (destination)
                store_address(payload, *destination);
            if (capacity && !bytes.in(bytes.context, 0, payload + prefix, capacity)) {
                e.operation.unlock();
                return -TU_EFAULT;
            }
        } else {
            m.request.argument[0] =
                capacity < maximum_data(e.type) ? capacity : maximum_data(e.type);
            if (!stream(e.type))
                receive_limit = datagram_bytes(e.type) + m.request.argument[0];
            if (receive_limit > wire::maximum_payload) {
                if (const auto error = datagram.allocate(receive_limit)) {
                    e.operation.unlock();
                    return error;
                }
            }
            m.request.argument[1] =
                1 | ((flags & TU_MSG_PEEK) ? 2 : 0) | ((flags & TU_MSG_TRUNC) ? 4 : 0);
        }
        auto result = call(e, m, &datagram, receive_limit);
        if (result == -TU_EAGAIN) {
            e.operation.unlock();
            result = wait(e, file, send, flags, deadline);
            if (result)
                return result;
            continue;
        }
        if (result) {
            e.operation.unlock();
            if (send && result == -TU_EPIPE && stream(e.type) && !(flags & TU_MSG_NOSIGNAL)) {
                auto& task = *user::current_task();
                user::signal_send(task.process->pid, TU_SIGPIPE, task.tid);
            }
            return result;
        }
        if (send) {
            result = (m.reply.result == capacity ||
                      (stream(e.type) && m.reply.result && m.reply.result < capacity)) &&
                             m.reply.outcome == wire::Outcome::completed &&
                             !m.reply.payload_bytes && !m.reply.token
                         ? long(m.reply.result)
                         : -TU_EIO;
            e.operation.unlock();
            return result;
        }
        if (m.reply.outcome == wire::Outcome::completed && !m.reply.result &&
            !m.reply.payload_bytes) {
            e.operation.unlock();
            return 0;
        }
        AddressValue peer{};
        uint32_t original{}, received_flags{};
        const auto prefix = datagram_bytes(e.type);
        const auto* payload =
            m.reply.payload_bytes > wire::maximum_payload ? datagram.data->data() : m.data;
        bool valid = m.reply.outcome == wire::Outcome::offered && m.reply.token &&
                     m.reply.payload_bytes >= prefix;
        if (valid) {
            valid = load_address(e.type, payload, peer);
            x86::copy_ram(&original, payload + address_bytes(e.type), 4);
            x86::copy_ram(&received_flags, payload + address_bytes(e.type) + 4, 4);
        }
        const size_t count = valid ? m.reply.payload_bytes - prefix : 0;
        valid = valid && count <= capacity && original <= maximum_data(e.type) &&
                count <= original && received_flags <= 1 &&
                received_flags == unsigned(count < original) &&
                m.reply.result == ((flags & TU_MSG_TRUNC) ? original : count);
        if (!valid) {
            disconnect_provider(e.provider);
            e.operation.unlock();
            return -TU_EIO;
        }
        const auto delivered = long(m.reply.result);
        const bool copied =
            (!count || bytes.out(bytes.context, 0, payload + prefix, count)) &&
            (!metadata || metadata(metadata_context, peer, received_flags ? TU_MSG_TRUNC : 0));
        if (source && copied)
            *source = peer;
        const auto ack = finish(e, m, copied);
        e.operation.unlock();
        return copied ? delivered : (ack ? -TU_EIO : -TU_EFAULT);
    }
}

long read(vfs::File& f, vfs::Transfer& t, size_t n) {
    return transfer(f, t, n, 0, false);
}

long write(vfs::File& f, vfs::Transfer& t, size_t n) {
    return transfer(f, t, n, 0, true);
}

long resolver_read(vfs::File& f, vfs::Transfer& t, size_t n) {
    const auto& e = *static_cast<Endpoint*>(f.context);
    const auto bytes = e.type == wire::resolver_paged_kind ? sizeof(tunix_resolve_address_page)
                       : e.type == wire::resolver_target_pages_kind
                           ? sizeof(tunix_resolve_target_page)
                       : e.type == 4 ? sizeof(tunix_resolve_addresses_result)
                                     : sizeof(tunix_resolve_result);
    if (n < bytes)
        return -TU_EMSGSIZE;
    return transfer(f, t, bytes, 0, false);
}

const vfs::Operations resolver_operations{
    .read = resolver_read,
    .write = nullptr,
    .ioctl = nullptr,
    .release = release,
    .ready = ready,
    .source = [](vfs::File& f) { return &static_cast<Endpoint*>(f.context)->poll; },
    .transferable = true,
    .close_last = close_last,
    .mandatory_cloexec = true};

long create_endpoint(unsigned kind, unsigned flags, const tunix_resolve_query* query = nullptr);

const vfs::Operations operations{
    .read = read,
    .write = write,
    .ioctl = nullptr,
    .release = release,
    .ready = ready,
    .source = [](vfs::File& f) { return &static_cast<Endpoint*>(f.context)->poll; },
    .stat =
        [](vfs::File&, tunix_stat& s) {
            s = {};
            s.st_mode = 0140000 | 0600;
            s.st_nlink = 1;
        },
    .write_empty = true,
    .transferable = true,
    .close_last = close_last};

struct Sockaddr {
    uint16_t family;
    uint8_t port[2], address[4], zero[8];
};

struct Sockaddr6 {
    uint16_t family;
    uint8_t port[2];
    uint32_t flow;
    uint8_t address[16];
    uint32_t scope;
};

static_assert(sizeof(Sockaddr6) == 28);

long decode_address(unsigned kind, uintptr_t address, size_t length, AddressValue& value,
                    bool disconnect = false) {
    auto& p = *user::current_task()->process;
    uint16_t family;
    if (length < sizeof(family))
        return -TU_EINVAL;
    if (!user::copy_from(*p.space, &family, address, sizeof(family)))
        return -TU_EFAULT;
    value = {};
    value.ipv6 = ipv6(kind);
    if (disconnect && family == 0)
        return 0;
    if (family != (value.ipv6 ? 10 : 2))
        return -TU_EAFNOSUPPORT;
    if (value.ipv6) {
        Sockaddr6 in{};
        if (length < sizeof(in))
            return -TU_EINVAL;
        if (!user::copy_from(*p.space, &in, address, sizeof(in)))
            return -TU_EFAULT;
        x86::copy_ram(value.address, in.address, 16);
        x86::copy_ram(value.port, in.port, 2);
        value.scope = in.scope;
    } else {
        Sockaddr in{};
        if (length < sizeof(in))
            return -TU_EINVAL;
        if (!user::copy_from(*p.space, &in, address, sizeof(in)))
            return -TU_EFAULT;
        x86::copy_ram(value.address, in.address, 4);
        x86::copy_ram(value.port, in.port, 2);
    }
    return 0;
}

bool export_address(user::Space& space, uintptr_t address, uint32_t supplied,
                    const AddressValue& value, uint32_t& actual) {
    Sockaddr out{};
    Sockaddr6 out6{};
    const void* bytes;
    if (value.ipv6) {
        out6.family = 10;
        x86::copy_ram(out6.address, value.address, 16);
        x86::copy_ram(out6.port, value.port, 2);
        out6.scope = value.scope;
        bytes = &out6;
        actual = sizeof(out6);
    } else {
        out.family = 2;
        x86::copy_ram(out.address, value.address, 4);
        x86::copy_ram(out.port, value.port, 2);
        bytes = &out;
        actual = sizeof(out);
    }
    const auto copied = supplied < actual ? supplied : actual;
    return !copied || user::copy_to(space, address, bytes, copied);
}

bool copy_address(uintptr_t address, uintptr_t length, const AddressValue& value) {
    auto& p = *user::current_task()->process;
    uint32_t supplied, actual;
    return user::copy_from(*p.space, &supplied, length, 4) &&
           export_address(*p.space, address, supplied, value, actual) &&
           user::copy_to(*p.space, length, &actual, 4);
}

long allocate_endpoint(uint64_t context, unsigned kind, Endpoint*& result) {
    if (!context)
        return -TU_ENETUNREACH;
    if (!endpoint_memory.charge(endpoint_charge))
        return -TU_ENOBUFS;
    auto* storage = ipc::funded::allocate(sizeof(Endpoint), alignof(Endpoint));
    if (!storage) {
        endpoint_memory.uncharge(endpoint_charge);
        return -TU_ENOMEM;
    }
    auto& e = *new (storage) Endpoint{};
    long error = -TU_ENETUNREACH;
    {
        LockedIrq guard(lock);
        if (provider(context)) {
            if (!next_endpoint)
                error = -TU_EOVERFLOW;
            else {
                e.alive = true;
                e.provider = context;
                e.number = next_endpoint++;
                e.type = kind;
                if (!endpoints.insert(e.identity_node, endpoint_key(context, e.number), &e))
                    debug::panic("network", "duplicate socket identity");
                result = &e;
                return 0;
            }
        }
    }
    put_endpoint(e);
    return error;
}

void abort_endpoint(Endpoint& e) {
    RetiredEndpoints retired;
    LockedIrq guard(lock);
    retired.add(e);
}

// Only lifecycle RPC uses this prepaid envelope, under the backend authority
// mutex. Withdrawal remains allocation-free even when heap admission fails.
thread::Mutex binding_authority;
wire::Message binding_message;

bool eligible(user::Process&, vfs::File& file) {
    auto& e = *static_cast<Endpoint*>(file.context);
    LockedIrq guard(lock);
    return e.alive && !e.closing && e.remote && provider(e.provider);
}

user::Space* pin_owner(vfs::File& file, uint64_t& incarnation) {
    auto& e = *static_cast<Endpoint*>(file.context);
    LockedIrq guard(lock);
    auto* p = provider(e.provider);
    if (!p || !p->process || e.closing)
        return nullptr;
    incarnation = p->incarnation;
    user::retain_space(*p->process->space);
    return p->process->space;
}

long attach(vfs::File& file, uint64_t identity, uint64_t incarnation,
            const uintptr_t (&addresses)[3]) {
    auto& e = *static_cast<Endpoint*>(file.context);
    if (e.provider != incarnation)
        return -TU_EIO;
    binding_message = {};
    binding_message.request.operation = wire::Operation::attach_direct;
    const ::network::direct::Attachment a{addresses[0], addresses[1], addresses[2],
                                          identity,     e.type,       0};
    x86::copy_ram(binding_message.data, &a, sizeof(a));
    binding_message.request.payload_bytes = sizeof(a);
    const auto result = call(e, binding_message);
    const auto& reply = binding_message.reply;
    return result ? result
                  : (reply.outcome == wire::Outcome::completed && !reply.token && !reply.result &&
                             !reply.payload_bytes
                         ? 0
                         : -TU_EIO);
}

bool detach(vfs::File& file, uint64_t identity, uint64_t incarnation) {
    auto& e = *static_cast<Endpoint*>(file.context);
    if (e.provider != incarnation)
        return false;
    binding_message = {};
    binding_message.request.operation = wire::Operation::detach_direct;
    binding_message.request.argument[0] = identity;
    const auto result = call(e, binding_message);
    const auto& reply = binding_message.reply;
    return !result && reply.outcome == wire::Outcome::completed && !reply.token && !reply.result &&
           !reply.payload_bytes;
}

const service_binding::Backend binding_backend{
    TU_INTERFACE_NETWORK,
    [] {
        if (!binding_authority.lock())
            debug::panic("network", "binding gate outside thread");
    },
    [] { binding_authority.unlock(); },
    matches,
    eligible,
    pin_owner,
    attach,
    detach,
    [](uint64_t incarnation, uint32_t* open) {
        LockedIrq guard(lock);
        if (!provider(incarnation))
            return false;
        __atomic_store_n(open, 1u, __ATOMIC_RELEASE);
        return true;
    },
    [] { signal_provider(); },
    [](const vfs::File& file) { return static_cast<Endpoint*>(file.context)->type; },
    [](const vfs::File& file, unsigned& lane) -> unsigned {
        const auto& e = *static_cast<Endpoint*>(file.context);
        LockedIrq guard(lock);
        auto* p = provider(e.provider);
        if (!p || !e.remote)
            return 0;
        lane = unsigned(e.remote & (p->owners - 1));
        return p->owners;
    },
    nullptr,
    nullptr,
    nullptr,
    [](uint64_t incarnation, unsigned lane) {
        {
            LockedIrq guard(lock);
            auto* p = provider(incarnation);
            if (!p || lane >= p->owners || (!p->kick(lane) && p->takes_work))
                return;
        }
        signal_provider();
    },
    [](vfs::File& file) -> service_binding::FlagMirror*& {
        return static_cast<Endpoint*>(file.context)->mirrors;
    },
    [](vfs::File& file, uint64_t id, uintptr_t cursor, uintptr_t data, unsigned pages,
       bool transmit) -> long {
        auto& e = *static_cast<Endpoint*>(file.context);
        binding_message = {};
        binding_message.request.operation = transmit ? wire::Operation::attach_transmit_window
                                                     : wire::Operation::attach_receive_window;
        const ::network::receive::Attachment attachment{id, cursor, data, pages, 0};
        x86::copy_ram(binding_message.data, &attachment, sizeof(attachment));
        binding_message.request.payload_bytes = sizeof(attachment);
        const long result = call(e, binding_message);
        if (result)
            return result;
        const auto& reply = binding_message.reply;
        return reply.outcome == wire::Outcome::completed && !reply.token && !reply.result &&
                       !reply.payload_bytes
                   ? 0
                   : -TU_EIO;
    }};

struct Management {
    uint64_t provider;
    unsigned rights;
};

const vfs::Operations management_operations{
    .read = nullptr,
    .write = nullptr,
    .ioctl = nullptr,
    .release = [](vfs::File& file) { memory::deallocate(file.context); },
    .stat =
        [](vfs::File&, tunix_stat& value) {
            value = {};
            value.st_mode = TU_S_IFREG | 0600;
            value.st_nlink = 1;
        },
    .transferable = true};

long open_management(unsigned rights) {
    auto& process = *user::current_task()->process;
    if (!(rights & TUNIX_NET_INSPECT) || rights & ~(TUNIX_NET_INSPECT | TUNIX_NET_CONFIGURE))
        return -TU_EINVAL;
    if (rights & TUNIX_NET_CONFIGURE ? !user::may_administer_machine(process)
                                     : user::capability_mode(process))
        return -TU_EPERM;
    const auto identity = __atomic_load_n(&process.network_context, __ATOMIC_ACQUIRE);
    {
        LockedIrq guard(lock);
        if (!provider(identity))
            return -TU_ENETUNREACH;
    }
    auto* context = static_cast<Management*>(memory::allocate(sizeof(Management)));
    auto* backing = memory::allocate(sizeof(vfs::File));
    if (!context || !backing) {
        memory::deallocate(context);
        memory::deallocate(backing);
        return -TU_ENOMEM;
    }
    *context = {identity, rights};
    auto* file = new (backing) vfs::File;
    file->operations = &management_operations;
    file->context = context;
    file->flags = rights & TUNIX_NET_CONFIGURE ? TU_O_RDWR : TU_O_RDONLY;
    const auto result = vfs::install_reference(*process.files, *file, true);
    vfs::put(file);
    return result;
}

long management_request(int descriptor, uintptr_t address) {
    auto& process = *user::current_task()->process;
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& envelope = *storage.message;
    auto* input = reinterpret_cast<tunix_net_message*>(envelope.data);
    static_assert(sizeof(*input) <= sizeof(envelope.data));
    if (!user::copy_from(*process.space, input, address, sizeof(*input)))
        return -TU_EFAULT;
    if (input->version != TUNIX_NET_VERSION || input->size != sizeof(*input) || input->flags ||
        input->reserved || input->count > 64 || input->operation < TU_NET_SNAPSHOT ||
        input->operation > TU_NET_RESOLVER_DUMP)
        return -TU_EINVAL;
    const bool mutation =
        input->operation == TU_NET_REPLACE || input->operation == TU_NET_FLUSH_NEIGHBORS ||
        (input->operation == TU_NET_TUNING && input->tuning.operation == TU_SYSCTL_WRITE) ||
        (input->operation == TU_NET_RESOLVER && input->resolver.operation != 0) ||
        (input->operation == TU_NET_DHCP4 && input->dhcp4.operation != TU_NET_DHCP4_SHOW &&
         input->dhcp4.operation != TU_NET_DHCP4_SHOW_DNS) ||
        (input->operation == TU_NET_IPV6 && input->ipv6.operation != TU_NET_IPV6_SHOW) ||
        (input->operation == TU_NET_RESOLVER6 && input->resolver6.policy.operation != 0);
    vfs::File* file = nullptr;
    auto result =
        vfs::get(*process.files, descriptor, TU_RIGHT_READ | (mutation ? TU_RIGHT_WRITE : 0), file);
    if (result)
        return result;
    if (file->operations != &management_operations) {
        vfs::put(file);
        return -TU_EBADF;
    }
    const auto capability = *static_cast<Management*>(file->context);
    if (mutation && !(capability.rights & TUNIX_NET_CONFIGURE))
        result = -TU_EPERM;
    if (!result && input->provider && input->provider != capability.provider)
        result = -TU_EAGAIN;
    if (!result) {
        // The open-file pin and nonrecycled incarnation identify authority. This
        // ephemeral endpoint carries no socket state or provider-owned pointer.
        Endpoint endpoint;
        endpoint.provider = capability.provider;
        {
            LockedIrq guard(lock);
            if (!next_endpoint)
                result = -TU_EOVERFLOW;
            else
                endpoint.number = next_endpoint++;
        }
        if (!result) {
            input->provider = capability.provider;
            envelope.request.operation = wire::Operation::management;
            envelope.request.payload_bytes = sizeof(*input);
            envelope.request.argument[0] = capability.rights;
            envelope.uid = user::credentials(process).user.effective;
            result = call_once(endpoint, envelope);
            if (!result &&
                (envelope.reply.outcome != wire::Outcome::completed ||
                 envelope.reply.payload_bytes != sizeof(*input) || envelope.reply.token ||
                 envelope.reply.result || input->provider != capability.provider ||
                 input->version != TUNIX_NET_VERSION || input->size != sizeof(*input) ||
                 input->count > 64))
                result = -TU_EIO;
            if (!result && !user::copy_to(*process.space, address, input, sizeof(*input)))
                result = -TU_EFAULT;
        }
    }
    vfs::put(file);
    return result;
}

long management_vector(int descriptor, uintptr_t address) {
    auto& process = *user::current_task()->process;
    tunix_net_vector input{};
    if (!user::copy_from(*process.space, &input, address, sizeof(input)))
        return -TU_EFAULT;
    const bool ipv4 = input.kind == TU_NET_VECTOR_IPV4, dns = input.kind == TU_NET_VECTOR_DNS;
    if (input.version != TUNIX_NET_VERSION || input.size != sizeof(input) || input.reserved ||
        !input.generation ||
        (ipv4 || dns ? (!input.count || input.interface_id || input.attachment || input.mode)
                     : (input.kind != TU_NET_VECTOR_IPV6 || input.interface_id <= 1 ||
                        !input.attachment || input.mode > TU_NET_DHCP6_ADDRESSES)) ||
        (input.count ? input.records_fd < 0 : input.records_fd != -1))
        return -TU_EINVAL;
    const auto record_bytes = ipv4  ? sizeof(tunix_net_record)
                              : dns ? 1
                                    : sizeof(tunix_net_ipv6_record);
    // DNS includes variable-length URLs. The sealed vector and mapping
    // budgets bound storage. Only the provider knows the record layout.
    constexpr size_t page_mask = 4095;
    if (input.count > (SIZE_MAX - page_mask) / record_bytes)
        return -TU_EOVERFLOW;
    const size_t bytes = (input.count * record_bytes + page_mask) & ~page_mask;

    vfs::File* file = nullptr;
    auto result = vfs::get(*process.files, descriptor, TU_RIGHT_READ | TU_RIGHT_WRITE, file);
    if (result)
        return result;
    if (file->operations != &management_operations) {
        vfs::put(file);
        return -TU_EBADF;
    }
    const auto capability = *static_cast<Management*>(file->context);
    vfs::put(file);
    if (!(capability.rights & TUNIX_NET_CONFIGURE))
        return -TU_EPERM;
    if (input.provider && input.provider != capability.provider)
        return -TU_EAGAIN;

    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    Endpoint endpoint;
    endpoint.provider = capability.provider;
    user::Space* target = nullptr;
    {
        LockedIrq guard(lock);
        auto* current = provider(endpoint.provider);
        if (!current)
            return -TU_EIO;
        if (!next_endpoint)
            return -TU_EOVERFLOW;
        endpoint.number = next_endpoint++;
        target = current->process->space;
        user::retain_space(*target);
    }
    uint64_t identity = 0;
    const long mapped =
        bytes ? ipc::map_sealed_shared(input.records_fd, *target, bytes, identity) : 0;
    if (mapped < 0) {
        user::release_space(*target);
        return mapped;
    }
    auto& envelope = *storage.message;
    envelope.request.operation = wire::Operation::management_vector;
    envelope.request.payload_bytes = sizeof(wire::ManagementVector);
    const wire::ManagementVector command{uint64_t(mapped), input.generation, input.interface_id,
                                         input.attachment, input.count,      input.kind,
                                         input.mode};
    x86::copy_ram(envelope.data, &command, sizeof(command));
    result = call_once(endpoint, envelope);
    // An uncertain reply retires the provider. It might still hold the pointer
    // on its stack, so leave the mapping pinned until that address space exits.
    if (bytes && envelope.reply.outcome != wire::Outcome::unknown)
        user::unmap_shared_if(*target, mapped, bytes, identity);
    user::release_space(*target);
    if (!result && (envelope.reply.outcome != wire::Outcome::completed ||
                    envelope.reply.payload_bytes || envelope.reply.result || envelope.reply.token))
        return -TU_EIO;
    return result;
}

struct Pinned {
    vfs::File* file = nullptr;
    long error;

    Pinned(int fd, uint64_t rights)
        : error(vfs::get(*user::current_task()->process->files, fd, rights, file)) {
        if (!error && !matches(*file))
            error = -TU_ENOTSOCK;
    }

    ~Pinned() {
        vfs::put(file);
    }
};
}

constinit service_binding::Pool bindings{binding_backend};

bool matches(const vfs::File& file) {
    return file.operations == &operations;
}

void retire(user::Process& process) {
    ProviderRetirement retired;
    const auto identity = process.incarnation;
    Provider* record;
    {
        LockedIrq guard(lock);
        record = registered_provider(identity);
        if (!record || record->process != &process)
            return;
        disconnect(identity, retired);
        providers.remove(record->index); // Role loss precedes Process destruction.
    }
    retired.fail_requests();
    record->~Provider();
    memory::deallocate(record);
    notify(identity);
}

uint64_t pending_requests() {
    LockedIrq guard(lock);
    return requests.count();
}

long control(unsigned command, uintptr_t address, uint64_t scope) {
    auto& process = *user::current_task()->process;
    if (command == unsigned(wire::Control::resolver_start)) {
        if (scope)
            return -TU_EINVAL;
        tunix_resolve_query q{};
        if (!user::copy_from(*process.space, &q, address, sizeof(q)))
            return -TU_EFAULT;
        if (q.version != TUNIX_RESOLVE_VERSION || q.size != sizeof(q) ||
            (q.flags & ~(TUNIX_RESOLVE_NONBLOCK | TUNIX_RESOLVE_SEARCH | TUNIX_RESOLVE_PAGED)) ||
            !q.name_bytes || q.name_bytes > 255 ||
            (q.type != 1 && q.type != 5 && q.type != 12 && q.type != 28 &&
             q.type != TU_RESOLVE_ADDRESSES) ||
            q.deadline_ns == UINT64_MAX)
            return -TU_EINVAL;
        unsigned at = 0;
        bool terminated = false;
        while (at < q.name_bytes) {
            const unsigned n = q.name[at++];
            if (n > 63 || n > q.name_bytes - at)
                return -TU_EINVAL;
            if (!n) {
                terminated = true;
                break;
            }
            at += n;
        }
        if (!terminated || at != q.name_bytes)
            return -TU_EINVAL;
        return create_endpoint(
            wire::resolver_kind(q),
            TU_O_CLOEXEC | ((q.flags & TUNIX_RESOLVE_NONBLOCK) ? TU_O_NONBLOCK : 0), &q);
    }
    if (command == unsigned(wire::Control::management_open)) {
        if (address || scope > UINT32_MAX)
            return -TU_EINVAL;
        return open_management(unsigned(scope));
    }
    if (command == unsigned(wire::Control::management_request)) {
        if (scope >= vfs::max_descriptors)
            return -TU_EBADF;
        return management_request(int(scope), address);
    }
    if (command == unsigned(wire::Control::management_vector)) {
        if (scope >= vfs::max_descriptors)
            return -TU_EBADF;
        return management_vector(int(scope), address);
    }
    if (command == unsigned(wire::Control::families)) {
        if (address || scope)
            return -TU_EINVAL;
        const auto context = __atomic_load_n(&process.network_context, __ATOMIC_ACQUIRE);
        LockedIrq guard(lock);
        const auto* current = provider(context);
        return current ? current->families : 0;
    }
    if (command == unsigned(wire::Control::context)) {
        if (address || scope >= vfs::max_descriptors)
            return -TU_EINVAL;
        if (user::capability_mode(process))
            return -TU_EPERM;
        if (auto error = user::require_context_owner(process))
            return error;
        const auto role = user::active_service_role(process);
        if (role != service_image::Role::none && role != service_image::Role::init)
            return -TU_EPERM;
        user::Process* target = nullptr;
        auto result =
            ipc::service_provider(int(scope), uint32_t(service_image::Role::network), target);
        if (result)
            return result;
        {
            LockedIrq guard(lock);
            if (!provider(target->incarnation))
                result = -TU_ECONNREFUSED;
            else
                __atomic_store_n(&process.network_context, target->incarnation, __ATOMIC_RELEASE);
        }
        user::put(*target);
        return result;
    }
    if (user::active_service_role(process) != service_image::Role::network)
        return -TU_EPERM;
    if (command == unsigned(wire::Control::publish_families)) {
        if (address || (scope & ~uint64_t(TUNIX_NET_FAMILY_IPV4 | TUNIX_NET_FAMILY_IPV6)))
            return -TU_EINVAL;
        LockedIrq guard(lock);
        auto* current = provider(process.incarnation);
        if (!current)
            return -TU_EIO;
        current->families = unsigned(scope);
        return 0;
    }
    if (command == unsigned(wire::Control::capture_event) ||
        command == unsigned(wire::Control::wait_event)) {
        if (address || (command == unsigned(wire::Control::capture_event) && scope) ||
            scope >= INT64_MAX)
            return -TU_EINVAL;

        struct State {
            uint64_t incarnation, expected;
        } state{process.incarnation, scope};

        const auto changed = [](void* pointer) {
            const auto& state = *static_cast<State*>(pointer);
            LockedIrq guard(lock);
            return !provider(state.incarnation) ||
                   __atomic_load_n(&event_sequence, __ATOMIC_ACQUIRE) != state.expected;
        };
        if (command == unsigned(wire::Control::wait_event)) {
            user::InterruptWait registration(events);
            if (events.wait(changed, &state, UINT64_MAX, true) == thread::WaitResult::interrupted)
                return -TU_EINTR;
        }
        LockedIrq guard(lock);
        if (!provider(process.incarnation))
            return -TU_EIO;
        const auto sequence = __atomic_load_n(&event_sequence, __ATOMIC_ACQUIRE);
        return sequence == INT64_MAX ? -TU_EOVERFLOW : long(sequence);
    }
    if (command == unsigned(wire::Control::fetch_datagram)) {
        wire::Request given;
        if (!scope || !user::copy_from(*process.space, &given, address, sizeof(given)))
            return -TU_EFAULT;
        DatagramLease lease;
        {
            LockedIrq guard(lock);
            if (!provider(process.incarnation))
                return -TU_EIO;
            auto* node = requests.find(endpoint_key(process.incarnation, given.request));
            const auto* rpc = node ? static_cast<Rpc*>(node->object) : nullptr;
            if (!rpc || !rpc->fetched || !rpc->datagram || !rpc->datagram->data)
                return -TU_ENOENT;
            const auto& request = rpc->message.request;
            if (request.operation != wire::Operation::send ||
                given.operation != request.operation || given.endpoint != request.endpoint ||
                given.cookie != request.cookie || given.incarnation != request.incarnation ||
                given.payload_bytes != request.payload_bytes ||
                request.payload_bytes <= wire::maximum_payload)
                return -TU_EINVAL;
            lease.data = rpc->datagram->data;
            lease.data->retain();
        }
        return user::copy_to(*process.space, scope, lease.data->data(), lease.data->size)
                   ? 0
                   : -TU_EFAULT;
    }
    if (scope && command != unsigned(wire::Control::bind_provider) &&
        command != unsigned(wire::Control::reply))
        return -TU_EINVAL;
    if (command == unsigned(wire::Control::bind_provider)) {
        const unsigned owners = scope ? unsigned(scope) : 2;
        if (address || scope > wire::ipv4_identification_values || !owners ||
            (owners & (owners - 1)))
            return -TU_EINVAL;
        auto* storage = memory::allocate(sizeof(Provider), alignof(Provider));
        if (!storage)
            return -TU_ENOMEM;
        auto& record = *new (storage) Provider{};
        record.process = &process;
        record.incarnation = process.incarnation;
        record.active = true;
        record.owners = owners;
        if (record.direct_lanes.allocate(owners)) {
            LockedIrq guard(lock);
            if (providers.insert(record.index, record.incarnation, &record))
                return 0;
        } else {
            record.~Provider();
            memory::deallocate(&record);
            return -TU_ENOMEM;
        }
        record.~Provider();
        memory::deallocate(&record);
        return -TU_EBUSY;
    }
    if (command == unsigned(wire::Control::unbind_provider)) {
        if (address)
            return -TU_EINVAL;
        disconnect_provider(process.incarnation);
        return 0;
    }
    if (command == unsigned(wire::Control::take_work)) {
        if (address)
            return -TU_EINVAL;
        LockedIrq guard(lock);
        auto* p = provider(process.incarnation);
        if (!p)
            return -TU_EIO;
        if (p->owners > wire::legacy_owners)
            return -TU_EINVAL;
        p->takes_work = true;
        auto work = p->queued_commands ? wire::copied_work : 0u;
        while (p->direct_head)
            work |= 1u << p->take_owner();
        return work;
    }
    if (command == unsigned(wire::Control::take_work_batch)) {
        wire::WorkBatch work;
        {
            LockedIrq guard(lock);
            auto* p = provider(process.incarnation);
            if (!p)
                return -TU_EIO;
            p->takes_work = true;
            while (p->direct_head && work.count < wire::WorkBatch::maximum)
                work.owners[work.count++] = p->take_owner();
            work.flags = (p->direct_head ? wire::WorkBatch::more : 0u) |
                         (p->queued_commands ? wire::WorkBatch::copied : 0u);
        }
        if (user::copy_to(*process.space, address, &work, sizeof(work)))
            return 0;
        {
            LockedIrq guard(lock);
            if (auto* p = provider(process.incarnation))
                for (unsigned i = 0; i < work.count; ++i)
                    p->kick(work.owners[i]);
        }
        if (work.count)
            signal_provider();
        return -TU_EFAULT;
    }
    if (command == unsigned(wire::Control::wake)) {
        signal_provider();
        notify(process.incarnation);
        return 0;
    }
    if (command == unsigned(wire::Control::direct_complete)) {
        if (address)
            return -TU_EINVAL;
        bindings.wake();
        return 0;
    }
    if (command == unsigned(wire::Control::readiness)) {
        // No datagram is transferred. Snapshot only the contiguous state fields
        // of the v1 envelope and preserve sequence-only wakeups for RPC retries.
        struct State {
            uint64_t ready, endpoint, sequence, reserved;
        } state;

        constexpr auto offset = offsetof(wire::Message, readiness);
        static_assert(offset + sizeof(State) == offsetof(wire::Message, data));
        if (address > UINTPTR_MAX - offset ||
            !user::copy_from(*process.space, &state, address + offset, sizeof(state)))
            return -TU_EFAULT;
        if (state.reserved || state.ready & ~readiness_mask)
            return -TU_EINVAL;
        Endpoint* changed = nullptr;
        bool notify_poll = false;
        {
            LockedIrq guard(lock);
            if (!provider(process.incarnation))
                return -TU_EIO;
            auto* e = lookup_endpoint(remote_endpoints, process.incarnation, state.endpoint);
            if (!e)
                return -TU_ENOENT;
            changed = publish_readiness(*e, state.sequence, state.ready, notify_poll);
        }
        wake_endpoint(changed, notify_poll);
        return 0;
    }
    if (command > unsigned(wire::Control::readiness))
        return -TU_EINVAL;
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    constexpr auto header_bytes = offsetof(wire::Message, data);
    DatagramLease copied_datagram;
    if (command != unsigned(wire::Control::next)) {
        // The header is the authority for the used prefix. Keep it in this
        // snapshot while copying payload from the provider outside the lock.
        if (address > UINTPTR_MAX - header_bytes ||
            !user::copy_from(*process.space, &m, address, header_bytes))
            return -TU_EFAULT;
        const auto bytes = m.reply.payload_bytes;
        if (scope && bytes <= wire::maximum_payload)
            return -TU_EINVAL;
        if (bytes && bytes <= wire::maximum_payload &&
            !user::copy_from(*process.space, m.data, address + header_bytes, bytes))
            return -TU_EFAULT;
        if (scope && bytes > wire::maximum_payload && bytes <= wire::maximum_datagram_record) {
            size_t prefix;
            {
                LockedIrq guard(lock);
                if (!provider(process.incarnation))
                    return -TU_EIO;
                auto* node = requests.find(endpoint_key(process.incarnation, m.reply.request));
                auto* rpc = node ? static_cast<Rpc*>(node->object) : nullptr;
                if (!rpc || !rpc->fetched || rpc->copying || !rpc->datagram ||
                    !rpc->datagram->data || !rpc->receive_prefix || !matches_reply(*rpc, m.reply) ||
                    m.reply.operation != wire::Operation::receive ||
                    m.reply.outcome != wire::Outcome::offered || m.reply.error || !m.reply.token ||
                    bytes > rpc->datagram->data->size)
                    return -TU_EINVAL;
                rpc->copying = true;
                prefix = rpc->receive_prefix;
                copied_datagram.data = rpc->datagram->data;
                copied_datagram.data->retain();
            }
            // Retirement can remove the request during copyin. The lease
            // pins only its backing. The reply path below looks up the exact
            // request again before publishing any result.
            auto* data = copied_datagram.data->data();
            if (!user::copy_from(*process.space, data, address + header_bytes, prefix) ||
                !user::copy_from(*process.space, data + prefix, scope, bytes - prefix)) {
                disconnect_provider(process.incarnation);
                return -TU_EFAULT;
            }
        }
    }
    if (command == unsigned(wire::Control::next)) {
        bool have_message = false;
        {
            LockedIrq guard(lock);
            auto* current = provider(process.incarnation);
            if (!current)
                return -TU_EIO;
            auto* found = current->rpc_head;
            // Final descriptor releases have prepaid storage. Continuous RPCs
            // must not starve them and exhaust otherwise reusable socket slots.
            // Alternate when both classes are ready; neither class waits for
            // the other to become empty.
            if (!found || current->prefer_release) {
                if (auto* e = current->release_unfetched) {
                    if (!next_request || next_request >= (uint64_t(1) << 63))
                        return -TU_EOVERFLOW;
                    current->release_unfetched = e->release_next;
                    m.request.abi_version = wire::version;
                    m.request.operation = wire::Operation::release;
                    m.request.incarnation = e->provider;
                    m.request.endpoint = e->remote;
                    m.request.cookie = e->number;
                    m.request.request = next_request++;
                    e->release_request = m.request.request;
                    have_message = true;
                    current->prefer_release = false;
                }
            }
            if (!have_message && found) {
                const auto bytes = found->message.request.payload_bytes;
                if (bytes > wire::maximum_payload && (!found->datagram || !found->datagram->data ||
                                                      found->datagram->data->size != bytes))
                    debug::panic("network", "copied RPC request exceeds message backing");
                x86::copy_ram(&m, &found->message,
                              header_bytes + (bytes <= wire::maximum_payload ? bytes : 0));
                found->fetched = true;
                current->rpc_head = found->queue_next;
                if (!current->rpc_head)
                    current->rpc_tail = nullptr;
                have_message = true;
                current->prefer_release = true;
            }
            if (have_message)
                --current->queued_commands;
        }
        if (!have_message)
            return -TU_EAGAIN;
        const auto bytes = m.request.payload_bytes;
        if (!user::copy_to(*process.space, address, &m,
                           header_bytes + (bytes <= wire::maximum_payload ? bytes : 0))) {
            disconnect_provider(process.incarnation);
            return -TU_EFAULT;
        }
        return 0;
    }
    long result = 0;
    Endpoint* changed = nullptr;
    bool notify_poll = false;
    ProviderRetirement retired;
    {
        LockedIrq guard(lock);
        auto* current = provider(process.incarnation);
        if (!current)
            return -TU_EIO;
        if (m.reserved || m.readiness & ~readiness_mask)
            return -TU_EINVAL;
        auto* node = requests.find(endpoint_key(process.incarnation, m.reply.request));
        auto* found = node ? static_cast<Rpc*>(node->object) : nullptr;
        if (!found || !found->fetched) {
            auto* e = lookup_endpoint(endpoints, process.incarnation, m.reply.cookie);
            if (e && !e->alive && e->release_request && e->release_request == m.reply.request &&
                e->remote == m.reply.endpoint && m.reply.operation == wire::Operation::release &&
                !m.reply.error && m.reply.abi_version == wire::version &&
                m.reply.incarnation == process.incarnation &&
                m.reply.outcome == wire::Outcome::completed && !m.reply.token && !m.reply.result &&
                !m.reply.payload_bytes) {
                remove_release(*current, *e);
                retired.endpoints.add(*e);
            } else {
                result = -TU_EINVAL;
            }
        } else {
            const auto& r = found->message.request;
            const bool large = m.reply.payload_bytes > wire::maximum_payload;
            if (!matches_reply(*found, m.reply) || large != bool(copied_datagram.data) ||
                found->copying != large) {
                disconnect(process.incarnation, retired);
                result = -TU_EIO;
            } else {
                found->message.reply = m.reply;
                found->message.state_sequence = m.state_sequence;
                if (!large)
                    x86::copy_ram(found->message.data, m.data, m.reply.payload_bytes);
                unlink_rpc(*current, *found);
                complete_rpc(*found);
                if (auto* e = lookup_endpoint(endpoints, process.incarnation, r.cookie))
                    changed = publish_readiness(*e, m.state_sequence, m.readiness, notify_poll);
            }
        }
    }
    retired.fail_requests();
    wake_endpoint(changed, notify_poll);
    if (result == -TU_EIO)
        notify(process.incarnation);
    return result;
}

long create(int domain, int type, int protocol) {
    if (domain != 2 && domain != 10)
        return -TU_EAFNOSUPPORT;
    const auto kind = unsigned(type) & ~unsigned(TU_O_NONBLOCK | TU_O_CLOEXEC);
    if ((kind != 1 && kind != 2) || (protocol && protocol != (kind == 1 ? 6 : 17)))
        return -TU_EPROTONOSUPPORT;
    return create_endpoint(domain == 10 ? kind + 4 : kind, unsigned(type), nullptr);
}

namespace {
long create_endpoint(unsigned kind, unsigned flags, const tunix_resolve_query* query) {
    auto& p = *user::current_task()->process;
    const auto context = __atomic_load_n(&p.network_context, __ATOMIC_ACQUIRE);
    const bool https = user::active_service_role(p) == service_image::Role::dns_https;
    if (https && (query || !stream(kind)))
        return -TU_EPERM; // No DNS recursion or plaintext UDP from the helper.
    Endpoint* e = nullptr;
    const auto allocation = allocate_endpoint(context, kind, e);
    if (allocation)
        return allocation;
    e->dns_https = https;
    Buffer storage;
    auto* memory_file = memory::allocate(sizeof(vfs::File));
    if (!storage.message || !memory_file) {
        memory::deallocate(memory_file);
        abort_endpoint(*e);
        return -TU_ENOMEM;
    }
    auto* file = new (memory_file) vfs::File;
    file->operations = query ? &resolver_operations : &operations;
    file->context = e;
    file->flags = (query ? TU_O_RDONLY : TU_O_RDWR) | (flags & TU_O_NONBLOCK);
    auto& m = *storage.message;
    m.uid = user::credentials(p).user.effective;
    m.request.operation = wire::Operation::create;
    m.request.argument[0] = kind;
    if (query) {
        x86::copy_ram(m.data, query, sizeof(*query));
        m.request.payload_bytes = sizeof(*query);
    } else if (!stream(kind)) {
        const wire::DatagramBuffers buffers{unsigned(tuning::get(tuning::socket_rmem_default)),
                                            unsigned(tuning::get(tuning::socket_wmem_default))};
        x86::copy_ram(m.data, &buffers, sizeof(buffers));
        m.request.payload_bytes = sizeof(buffers);
    }
    // A sibling may discover/transfer the installed FD before socket() returns.
    // Keep its operations behind the CREATE acknowledgement publication fence.
    e->operation.lock();
    auto result = call(*e, m);
    if (!result && (m.reply.outcome != wire::Outcome::offered || !m.reply.token || !m.reply.result))
        result = -TU_EIO;
    if (!result) {
        {
            LockedIrq guard(lock);
            if (!publish_remote(*e, m.reply.result))
                result = -TU_EIO;
        }
        if (!result)
            result = vfs::install_reference(*p.files, *file, flags & TU_O_CLOEXEC);
        const auto ack = finish(*e, m, result >= 0);
        if (result < 0) {
            if (ack)
                result = -TU_EIO;
            else {
                LockedIrq guard(lock);
                forget_remote(*e);
            }
        }
    }
    if (result == -TU_EIO) {
        disconnect_provider(e->provider);
    }
    e->operation.unlock();
    vfs::put(file);
    return result;
}
} // namespace

long listen(int descriptor, int backlog) {
    Pinned pin(descriptor, TU_RIGHT_SOCKET_CONTROL);
    if (pin.error)
        return pin.error;
    auto& e = *static_cast<Endpoint*>(pin.file->context);
    if (e.dns_https)
        return -TU_EPERM;
    if (!stream(e.type))
        return -TU_ENOTSUP;
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    m.request.operation = wire::Operation::listen;
    m.request.argument[0] = ipc::listen_backlog(unsigned(backlog));
    e.operation.lock();
    const auto result = call(e, m);
    e.operation.unlock();
    return result;
}

long accept(int descriptor, uintptr_t address, uintptr_t length, unsigned flags) {
    if (flags & ~unsigned(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    Pinned pin(descriptor, TU_RIGHT_SOCKET_CONTROL);
    if (pin.error)
        return pin.error;
    auto& listener = *static_cast<Endpoint*>(pin.file->context);
    if (!stream(listener.type))
        return -TU_ENOTSUP;
    auto& process = *user::current_task()->process;
    Endpoint* child = nullptr;
    auto result = allocate_endpoint(listener.provider, listener.type, child);
    if (result)
        return result;
    Buffer storage;
    auto* memory_file = memory::allocate(sizeof(vfs::File));
    if (!storage.message || !memory_file) {
        memory::deallocate(memory_file);
        abort_endpoint(*child);
        return -TU_ENOMEM;
    }
    auto* file = new (memory_file) vfs::File;
    file->operations = &operations;
    file->context = child;
    file->flags = TU_O_RDWR | (flags & TU_O_NONBLOCK);
    auto& m = *storage.message;
    listener.operation.lock();
    const auto timeout = listener.receive_timeout;
    listener.operation.unlock();
    const auto now = clock::now();
    const auto deadline = timeout && timeout < UINT64_MAX - now ? now + timeout : UINT64_MAX;
    for (;;) {
        listener.operation.lock();
        m.request = {};
        m.request.operation = wire::Operation::accept;
        m.request.argument[0] = child->number;
        result = call(listener, m);
        if (result != -TU_EAGAIN)
            break;
        listener.operation.unlock();
        result = wait(listener, *pin.file, false, 0, deadline);
        if (result) {
            vfs::put(file);
            return result;
        }
    }
    if (!result) {
        AddressValue peer{};
        if (m.reply.outcome != wire::Outcome::offered || !m.reply.token || !m.reply.result ||
            m.reply.payload_bytes != address_bytes(listener.type))
            result = -TU_EIO;
        else {
            if (!load_address(listener.type, m.data, peer))
                result = -TU_EIO;
            else {
                LockedIrq guard(lock);
                if (!publish_remote(*child, m.reply.result))
                    result = -TU_EIO;
            }
        }
        if (!result) {
            // Sibling operations cannot reach the provisional child until the
            // listener's offer has been committed. Failed copyout cancels it.
            child->operation.lock();
            if (address && !copy_address(address, length, peer))
                result = -TU_EFAULT;
            if (!result)
                result = vfs::install_reference(*process.files, *file, flags & TU_O_CLOEXEC);
            const auto finished = finish(listener, m, result >= 0);
            if (result < 0) {
                if (finished)
                    result = -TU_EIO;
                else {
                    LockedIrq guard(lock);
                    forget_remote(*child);
                }
            }
            child->operation.unlock();
        }
    }
    if (result == -TU_EIO) {
        disconnect_provider(listener.provider);
    }
    listener.operation.unlock();
    vfs::put(file);
    return result;
}

long address(int descriptor, unsigned operation, uintptr_t address, uintptr_t length) {
    Pinned pin(descriptor, TU_RIGHT_SOCKET_CONTROL);
    if (pin.error)
        return pin.error;
    auto& e = *static_cast<Endpoint*>(pin.file->context);
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    m.uid = user::credentials(*user::current_task()->process).user.effective;
    m.request.operation = wire::Operation(operation);
    if (operation == unsigned(wire::Operation::bind) ||
        operation == unsigned(wire::Operation::connect)) {
        if (e.dns_https) {
            if (operation != unsigned(wire::Operation::connect))
                return -TU_EPERM;
            // A private marker on broker-only CONNECT. The network service
            // checks the current endpoint set before admitting a SYN.
            m.request.argument[1] = TU_ROLE_DOH;
        }
        AddressValue value{};
        auto error = decode_address(e.type, address, length, value, operation == 3);
        if (error)
            return error;
        if (operation == unsigned(wire::Operation::bind) && stream(e.type)) {
            const auto& process = *user::current_task()->process;
            const auto* grant = process.space->cap_generation;
            const unsigned port = unsigned(value.port[0]) * 256 + value.port[1];
            if (grant && grant->admits(m.uid) && process.space->cap_network == e.provider && port &&
                port < 1024 &&
                (grant->spec.tcp_bind[value.ipv6 ? 1 : 0][port / 64] &
                 (UINT64_C(1) << (port % 64))))
                // Only the copied broker constructs BIND requests. Reuse the
                // operation-specific argument without changing the v1 envelope.
                m.request.argument[1] = port;
        }
        store_address(m.data, value);
        m.request.payload_bytes = address_bytes(e.type);
    }
    e.operation.lock();
    auto result = call(e, m);
    if (!result && (operation == 9 || operation == 10)) {
        AddressValue value{};
        if (m.reply.payload_bytes != address_bytes(e.type))
            result = -TU_EIO;
        else {
            if (!load_address(e.type, m.data, value))
                result = -TU_EIO;
            else if (!copy_address(address, length, value))
                result = -TU_EFAULT;
        }
    }
    const auto timeout = e.send_timeout;
    e.operation.unlock();
    if (operation == unsigned(wire::Operation::connect) && stream(e.type) &&
        result == -TU_EINPROGRESS &&
        !(__atomic_load_n(&pin.file->flags, __ATOMIC_ACQUIRE) & TU_O_NONBLOCK)) {
        const auto now = clock::now();
        const auto deadline = timeout && timeout < UINT64_MAX - now ? now + timeout : UINT64_MAX;
        do {
            result = wait(e, *pin.file, true, 0, deadline);
            if (result)
                return result == -TU_EAGAIN ? -TU_EINPROGRESS : result;
            e.operation.lock();
            m.request = {};
            m.request.operation = wire::Operation::connect;
            m.request.argument[0] = 1; // Status query never starts/replays a SYN.
            result = call(e, m);
            e.operation.unlock();
        } while (result == -TU_EINPROGRESS);
    }
    return result;
}

long shutdown(int descriptor, int how) {
    if (how < 0 || how > 2)
        return -TU_EINVAL;
    Pinned pin(descriptor, TU_RIGHT_SOCKET_CONTROL);
    if (pin.error)
        return pin.error;
    auto& e = *static_cast<Endpoint*>(pin.file->context);
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    m.request.operation = wire::Operation::shutdown;
    m.request.argument[0] = how;
    e.operation.lock();
    const auto result = call(e, m);
    e.operation.unlock();
    return result;
}

long option(int descriptor, int level, int option, uintptr_t value, uintptr_t length, bool set) {
    Pinned pin(descriptor, TU_RIGHT_SOCKET_CONTROL);
    if (pin.error)
        return pin.error;
    if (level == 41 && option == 26 && ipv6(static_cast<Endpoint*>(pin.file->context)->type)) {
        auto& process = *user::current_task()->process;
        if (set) {
            if (length != 4)
                return -TU_EINVAL;
            uint32_t enabled;
            if (!user::copy_from(*process.space, &enabled, value, 4))
                return -TU_EFAULT;
            return enabled == 1 ? 0
                                : -TU_ENOTSUP; // Mapped dual-stack endpoints are not implemented.
        }
        uint32_t capacity;
        if (!user::copy_from(*process.space, &capacity, length, 4))
            return -TU_EFAULT;
        const uint32_t enabled = 1, actual = 4;
        const auto copied = capacity < actual ? capacity : actual;
        return (!copied || user::copy_to(*process.space, value, &enabled, copied)) &&
                       user::copy_to(*process.space, length, &actual, 4)
                   ? 0
                   : -TU_EFAULT;
    }
    const bool tcp_nodelay =
        level == 6 && option == 1 && stream(static_cast<Endpoint*>(pin.file->context)->type);
    if (level != TU_SOL_SOCKET && !tcp_nodelay)
        return -TU_ENOPROTOOPT;
    if (!set && level == TU_SOL_SOCKET && option == TU_SO_TYPE) {
        uint32_t bytes;
        const int type = stream(static_cast<Endpoint*>(pin.file->context)->type) ? 1 : 2;
        auto& p = *user::current_task()->process;
        if (!user::copy_from(*p.space, &bytes, length, 4))
            return -TU_EFAULT;
        if (bytes > 4)
            bytes = 4;
        const uint32_t actual = 4;
        return (!bytes || user::copy_to(*p.space, value, &type, bytes)) &&
                       user::copy_to(*p.space, length, &actual, 4)
                   ? 0
                   : -TU_EFAULT;
    }
    if (option == 20 || option == 21) {
        auto& p = *user::current_task()->process;
        auto& e = *static_cast<Endpoint*>(pin.file->context);
        tunix_timeval time{};
        if (set) {
            if (length != sizeof(time))
                return -TU_EINVAL;
            if (!user::copy_from(*p.space, &time, value, sizeof(time)))
                return -TU_EFAULT;
            if (time.tv_sec < 0 || time.tv_usec < 0 || time.tv_usec >= 1000000 ||
                uint64_t(time.tv_sec) > (UINT64_MAX - 999999000) / 1000000000)
                return -TU_EINVAL;
        }
        e.operation.lock();
        auto& interval = option == 20 ? e.receive_timeout : e.send_timeout;
        if (set)
            interval = uint64_t(time.tv_sec) * 1000000000 + uint64_t(time.tv_usec) * 1000;
        else {
            time.tv_sec = interval / 1000000000;
            time.tv_usec = interval % 1000000000 / 1000;
        }
        e.operation.unlock();
        if (set)
            return 0;
        uint32_t supplied;
        const uint32_t actual = sizeof(time);
        if (!user::copy_from(*p.space, &supplied, length, 4))
            return -TU_EFAULT;
        const auto count = supplied < actual ? supplied : actual;
        return (!count || user::copy_to(*p.space, value, &time, count)) &&
                       user::copy_to(*p.space, length, &actual, 4)
                   ? 0
                   : -TU_EFAULT;
    }
    unsigned mapped = tcp_nodelay             ? 5
                      : option == TU_SO_ERROR ? 1
                      : option == 8           ? 2
                      : option == 7           ? 3
                      : option == 2           ? 6
                      : option == 9           ? 4
                                              : 0;
    if (!mapped || (set && mapped == 1))
        return -TU_ENOPROTOOPT;
    auto& e = *static_cast<Endpoint*>(pin.file->context);
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    m.request.operation = set ? wire::Operation::set_option : wire::Operation::get_option;
    m.request.argument[0] = mapped;
    auto& p = *user::current_task()->process;
    if (set) {
        int supplied;
        const bool udp_buffer = !stream(e.type) && (mapped == 2 || mapped == 3);
        if (length < 4 || (!udp_buffer && length != 4))
            return -TU_EINVAL;
        if (!user::copy_from(*p.space, &supplied, value, 4))
            return -TU_EFAULT;
        if (supplied < 0 && !udp_buffer)
            return -TU_EINVAL;
        const uint64_t v = !udp_buffer   ? unsigned(supplied)
                           : mapped == 2 ? ipc::socket_receive_buffer(supplied)
                                         : ipc::socket_send_buffer(supplied);
        m.request.payload_bytes = (mapped >= 4 && mapped <= 6) ? 4 : 8;
        x86::copy_ram(m.data, &v, m.request.payload_bytes);
    }
    e.operation.lock();
    auto result = call(e, m);
    if (!result && !set) {
        uint32_t bytes = 0;
        uint64_t data = 0;
        if (m.reply.payload_bytes != (mapped == 1 || (mapped >= 4 && mapped <= 6) ? 4u : 8u))
            result = -TU_EIO;
        else {
            x86::copy_ram(&data, m.data, m.reply.payload_bytes);
            const int out = int(data);
            const uint32_t actual = 4;
            bool copied = user::copy_from(*p.space, &bytes, length, 4);
            if (bytes > 4)
                bytes = 4;
            copied = copied && (!bytes || user::copy_to(*p.space, value, &out, bytes)) &&
                     user::copy_to(*p.space, length, &actual, 4);
            if (m.reply.outcome == wire::Outcome::offered) {
                const auto ack = finish(e, m, copied);
                if (!copied)
                    result = ack ? -TU_EIO : -TU_EFAULT;
            } else if (!copied)
                result = -TU_EFAULT;
        }
    }
    e.operation.unlock();
    return result;
}

long buffer(int fd, uintptr_t address, size_t bytes, unsigned flags, bool sending, uintptr_t peer,
            uintptr_t peer_length) {
    Pinned pin(fd, sending ? TU_RIGHT_WRITE : TU_RIGHT_READ);
    if (pin.error)
        return pin.error;
    auto& process = *user::current_task()->process;

    struct UserBuffer {
        user::Space* space;
        uintptr_t address, peer, length;
    } context{process.space, address, peer, peer_length};

    vfs::Transfer transfer{&context,
                           [](void* p, size_t off, const void* data, size_t count) {
                               auto& b = *static_cast<UserBuffer*>(p);
                               return off <= UINTPTR_MAX - b.address &&
                                      user::copy_to(*b.space, b.address + off, data, count);
                           },
                           [](void* p, size_t off, void* data, size_t count) {
                               auto& b = *static_cast<UserBuffer*>(p);
                               return off <= UINTPTR_MAX - b.address &&
                                      user::copy_from(*b.space, data, b.address + off, count);
                           }};
    AddressValue destination{};
    if (sending && peer) {
        auto error = decode_address(static_cast<Endpoint*>(pin.file->context)->type, peer,
                                    peer_length, destination);
        if (error)
            return error;
    }
    const auto meta = [](void* p, const AddressValue& a, unsigned) {
        auto& b = *static_cast<UserBuffer*>(p);
        return !b.peer || copy_address(b.peer, b.length, a);
    };
    return ::kernel::network_socket::transfer(*pin.file, transfer, bytes, flags, sending,
                                              sending && peer ? &destination : nullptr, nullptr,
                                              meta, &context);
}

long message(int fd, uintptr_t address, unsigned flags, bool sending) {
    Pinned pin(fd, sending ? TU_RIGHT_WRITE : TU_RIGHT_READ);
    if (pin.error)
        return pin.error;
    auto& p = *user::current_task()->process;

    struct Vectors {
        user::Space* space;
        uintptr_t address;
        tunix_msghdr header;
        user::IoVectors vectors;
    } v{p.space, address, {}, {}};

    if (!user::copy_from(*p.space, &v.header, address, sizeof(v.header)))
        return -TU_EFAULT;
    if (v.header.padding || v.header.reserved || v.header.iovlen > TU_IOV_MAX)
        return -TU_EINVAL;
    if (v.header.controllen)
        return -TU_ENOTSUP;
    if (auto error = v.vectors.snapshot(*p.space, v.header.iov, v.header.iovlen))
        return error;
    size_t total = 0;
    for (unsigned i = 0; i < v.header.iovlen; ++i) {
        if (v.vectors[i].length > INT64_MAX - total)
            return -TU_EINVAL;
        total += v.vectors[i].length;
    }
    const auto copy = [](Vectors& v, size_t offset, void* bytes, size_t length, bool out) {
        auto* data = static_cast<uint8_t*>(bytes);
        for (unsigned i = 0; i < v.header.iovlen && length; ++i) {
            auto& item = v.vectors[i];
            if (offset >= item.length) {
                offset -= item.length;
                continue;
            }
            const auto count = length < item.length - offset ? length : item.length - offset;
            if (offset > UINTPTR_MAX - item.base)
                return false;
            if (out ? !user::copy_to(*v.space, item.base + offset, data, count)
                    : !user::copy_from(*v.space, data, item.base + offset, count))
                return false;
            data += count;
            length -= count;
            offset = 0;
        }
        return !length;
    };

    struct Adapter {
        Vectors* vectors;
        decltype(copy)* function;
    } adapter{&v, &copy};

    vfs::Transfer t{&adapter,
                    [](void* p, size_t o, const void* data, size_t n) {
                        auto& a = *static_cast<Adapter*>(p);
                        return (*a.function)(*a.vectors, o, const_cast<void*>(data), n, true);
                    },
                    [](void* p, size_t o, void* data, size_t n) {
                        auto& a = *static_cast<Adapter*>(p);
                        return (*a.function)(*a.vectors, o, data, n, false);
                    }};
    AddressValue destination{};
    if (sending && v.header.name) {
        auto error = decode_address(static_cast<Endpoint*>(pin.file->context)->type, v.header.name,
                                    v.header.namelen, destination);
        if (error)
            return error;
    }
    const auto meta = [](void* p, const AddressValue& a, unsigned flags) {
        auto& v = *static_cast<Vectors*>(p);
        if (v.header.name) {
            uint32_t actual;
            if (!export_address(*v.space, v.header.name, v.header.namelen, a, actual))
                return false;
            v.header.namelen = actual;
        }
        v.header.flags = flags;
        v.header.controllen = 0;
        return user::copy_to(*v.space, v.address, &v.header, sizeof(v.header));
    };
    return transfer(*pin.file, t, total, flags, sending,
                    sending && v.header.name ? &destination : nullptr, nullptr,
                    sending ? nullptr : meta, &v);
}
}
