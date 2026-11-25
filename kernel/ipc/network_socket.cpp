#include <tunix/network_receive.hpp>
#include <kernel/cap_profile.hpp>
#include <kernel/user_iovecs.hpp>
#include <kernel/network_socket.hpp>
#include <kernel/ipc.hpp>
#include <kernel/clock.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/segmented_slots.hpp>
#include <kernel/ram_copy.hpp>
#include <tunix/network_socket.hpp>
#include <tunix/network_management.h>
#include <tunix/network_context.h>
#include <tunix/network_direct.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::network_socket {
namespace {
namespace wire = ::network::socket;
constexpr unsigned providers_count = 4, endpoints_count = 2048, slots_count = 256;
constexpr unsigned endpoints_per_uid = 512;
SpinLock lock;
thread::WaitQueue events;
uint64_t next_endpoint = 1, next_request = 1;
// Kernel-owned advisory generation, never writable by clients. It intentionally
// covers all providers: a spurious scan grants no authority. Saturation fails
// enrollment rather than wrapping a waiter into an indistinguishable epoch.
uint64_t event_sequence = 1;

void signal_provider() {
    auto value = __atomic_load_n(&event_sequence, __ATOMIC_RELAXED);
    while (value != INT64_MAX &&
           !__atomic_compare_exchange_n(&event_sequence, &value, value + 1, false, __ATOMIC_RELEASE,
                                        __ATOMIC_RELAXED)) {
    }
    events.wake_all();
}

constexpr bool ipv6(unsigned kind) { return kind == 5 || kind == 6; }
constexpr bool stream(unsigned kind) { return kind == 1 || kind == 5; }

/** Canonical private address, never copied as a native wire envelope. */
struct AddressValue : wire::Address6 {
    bool ipv6{};
};

size_t address_bytes(unsigned kind) { return ipv6(kind) ? sizeof(wire::Address6) : sizeof(wire::Address); }
size_t datagram_bytes(unsigned kind) { return ipv6(kind) ? sizeof(wire::Datagram6) : sizeof(wire::Datagram); }
size_t maximum_data(unsigned kind) {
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

struct Provider {
    user::Process* process = nullptr;
    uint64_t incarnation = 0;
    bool active = false;
    unsigned owners = 2;
    unsigned rpc_cursor = 0, release_cursor = 0;
    bool prefer_release = false; // Bounded alternation against continuous RPC admission.
    unsigned families = 0;
    unsigned direct_lanes = 0, queued_commands = 0;
    bool takes_work = false;
} providers[providers_count];

struct Endpoint {
    service_binding::FlagMirror* mirrors = nullptr; // Protected by binding_authority.
    thread::Mutex operation;
    ipc::PollSource poll;
    thread::WaitQueue changes; // Mediated readiness and read-lease sequence waiters.
    uint64_t provider = 0, number = 0, remote = 0, ready_sequence = 0, release_request = 0;
    uint32_t uid = 0, ready = 0, type = 2;
    uint64_t receive_timeout = 0, send_timeout = 0;
    bool used = false, alive = false, closing = false, releasing = false;
};

SegmentedSlots<Endpoint, 32, endpoints_count> endpoints;

struct Slot {
    thread::WaitQueue completion;
    bool used = false, fetched = false, done = false;
    wire::Message message;
};

SegmentedSlots<Slot, 4, slots_count> slots;

/** One unpublished segment, discarded if a concurrent release/grower wins. */
template <class Storage> struct Growth {
    using Record = decltype(Storage::prepare());
    Record segment = nullptr;

    ~Growth() {
        Storage::discard(segment);
    }

    bool prepare() {
        segment = Storage::prepare();
        return segment != nullptr;
    }

    bool publish(Storage& storage) {
        if (!storage.publish(segment))
            return false;
        segment = nullptr;
        return true;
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

Provider* provider(uint64_t identity) {
    for (auto& p : providers)
        if (p.active && p.incarnation == identity)
            return &p;
    return nullptr;
}

void notify() {
    events.wake_all();
    bindings.wake();
    for (auto& slot : slots)
        slot.completion.wake_all();
    for (auto& e : endpoints) {
        e.changes.wake_all();
        e.poll.notify();
    }
}

void disconnect(uint64_t identity) {
    bindings.disconnected(identity);
    if (auto* p = provider(identity)) {
        p->active = false;
        // Keep the one-shot claim until role retirement. Otherwise another
        // provider could reuse this slot and let the old incarnation bind again.
    }
    for (auto& slot : slots)
        if (slot.used && slot.message.request.incarnation == identity) {
            slot.message.reply.error = TU_EIO;
            slot.message.reply.outcome = wire::Outcome::unknown;
            slot.done = true;
        }
    for (auto& e : endpoints)
        if (e.used && e.provider == identity && !e.alive)
            e.used = false;
}

bool completed(void* p) {
    LockedIrq guard(lock);
    return static_cast<Slot*>(p)->done;
}

long call_once(Endpoint& endpoint, wire::Message& message) {
    Slot* slot = nullptr;
    Growth<decltype(slots)> growth;
    for (;;) {
        {
            LockedIrq guard(lock);
            auto* current = provider(endpoint.provider);
            if (!current)
                return -TU_EIO;
            for (auto& candidate : slots)
                if (!candidate.used) {
                    slot = &candidate;
                    break;
                }
            if (!slot && growth.segment) {
                const auto index = slots.size();
                if (growth.publish(slots))
                    slot = &slots[index];
            }
            if (slot) {
                if (!next_request || next_request >= (uint64_t(1) << 63))
                    return -TU_EOVERFLOW;
                message.request.abi_version = wire::version;
                message.request.request = next_request++;
                message.request.endpoint =
                    message.request.operation == wire::Operation::create ? 0 : endpoint.remote;
                message.request.incarnation = endpoint.provider;
                message.request.cookie = endpoint.number;
                message.reply = {};
                slot->message = message;
                ++current->queued_commands;
                slot->used = true;
                slot->done = slot->fetched = false;
                break;
            }
            if (slots.size() == slots_count)
                return -TU_ENOBUFS; // No request was published.
        }
        if (!growth.prepare())
            return -TU_ENOMEM;
    }
    signal_provider();
    const auto waited = slot->completion.wait(completed, slot, clock::now() + 5000000000ull);
    long result;
    bool lost = false;
    {
        LockedIrq guard(lock);
        if (waited != thread::WaitResult::ready || !slot->done) {
#if TUNIX_PERF_TESTS
            KLOG(warning, "network", "RPC timeout op=%u request=%u endpoint=%u cookie=%u fetched=%u done=%u",
                 uint64_t(message.request.operation), message.request.request,
                 message.request.endpoint, message.request.cookie, uint64_t(slot->fetched), uint64_t(slot->done));
#endif
            disconnect(endpoint.provider);
            lost = true;
        }
        message = slot->message;
        result = message.reply.outcome == wire::Outcome::unknown ? -TU_EIO
                 : message.reply.error                           ? -long(message.reply.error)
                                                                 : 0;
        slot->used = false;
    }
    if (lost) notify();
    return result;
}

// Direct receive leases live outside the mediated operation mutex. A copied
// control request may wait for that exact owner's publication to advance, but
// only after the provider explicitly proves that its rejected command had no
// effects. Direct ACK/cancel never needs this mutex and can release the lease.
long call(Endpoint& endpoint, wire::Message& message) {
    const auto deadline = clock::now() + 5000000000ull;
    for (;;) {
        const auto result = call_once(endpoint, message);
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
        {
            LockedIrq guard(lock);
            disconnect(endpoint.provider);
        }
        notify();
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
    {
        LockedIrq guard(lock);
        e.alive = false;
        e.closing = true;
        auto* current = provider(e.provider);
        if (!e.remote || !current)
            e.used = false;
        else
            ++current->queued_commands;
    }
    signal_provider(); // Prepaid final RELEASE is new provider work.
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
        m.uid = user::credentials(*user::current_task()->process).user.effective;
        m.request.operation = send ? wire::Operation::send : wire::Operation::receive;
        if (send) {
            m.request.argument[0] = 1 | ((flags & TU_MSG_NOSIGNAL) ? 2 : 0);
            m.request.argument[1] = destination ? 1 : 0;
            const size_t prefix = destination ? address_bytes(e.type) : 0;
            if (destination)
                store_address(m.data, *destination);
            if (capacity && !bytes.in(bytes.context, 0, m.data + prefix, capacity)) {
                e.operation.unlock();
                return -TU_EFAULT;
            }
            m.request.payload_bytes = prefix + capacity;
        } else {
            m.request.argument[0] = capacity < maximum_data(e.type) ? capacity : maximum_data(e.type);
            m.request.argument[1] =
                1 | ((flags & TU_MSG_PEEK) ? 2 : 0) | ((flags & TU_MSG_TRUNC) ? 4 : 0);
        }
        auto result = call(e, m);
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
        bool valid = m.reply.outcome == wire::Outcome::offered && m.reply.token &&
                     m.reply.payload_bytes >= prefix;
        if (valid) {
            valid = load_address(e.type, m.data, peer);
            x86::copy_ram(&original, m.data + address_bytes(e.type), 4);
            x86::copy_ram(&received_flags, m.data + address_bytes(e.type) + 4, 4);
        }
        const size_t count = valid ? m.reply.payload_bytes - prefix : 0;
        valid = valid && count <= capacity && original <= maximum_data(e.type) &&
                count <= original && received_flags <= 1 &&
                received_flags == unsigned(count < original) &&
                m.reply.result == ((flags & TU_MSG_TRUNC) ? original : count);
        if (!valid) {
            {
                LockedIrq guard(lock);
                disconnect(e.provider);
            }
            notify();
            e.operation.unlock();
            return -TU_EIO;
        }
        const auto delivered = long(m.reply.result);
        const bool copied =
            (!count || bytes.out(bytes.context, 0, m.data + prefix, count)) &&
            (!metadata ||
             metadata(metadata_context, peer, received_flags ? TU_MSG_TRUNC : 0));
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
    const auto bytes =
        e.type == 4 ? sizeof(tunix_resolve_addresses_result) : sizeof(tunix_resolve_result);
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
    if (length < sizeof(family)) return -TU_EINVAL;
    if (!user::copy_from(*p.space, &family, address, sizeof(family))) return -TU_EFAULT;
    value = {};
    value.ipv6 = ipv6(kind);
    if (disconnect && family == 0) return 0;
    if (family != (value.ipv6 ? 10 : 2)) return -TU_EAFNOSUPPORT;
    if (value.ipv6) {
        Sockaddr6 in{};
        if (length < sizeof(in)) return -TU_EINVAL;
        if (!user::copy_from(*p.space, &in, address, sizeof(in))) return -TU_EFAULT;
        x86::copy_ram(value.address, in.address, 16);
        x86::copy_ram(value.port, in.port, 2);
        value.scope = in.scope;
    } else {
        Sockaddr in{};
        if (length < sizeof(in)) return -TU_EINVAL;
        if (!user::copy_from(*p.space, &in, address, sizeof(in))) return -TU_EFAULT;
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

long allocate_endpoint(uint64_t context, uint32_t uid, unsigned kind, Endpoint*& e) {
    Growth<decltype(endpoints)> growth;
    for (;;) {
        {
            LockedIrq guard(lock);
            if (!context || !provider(context))
                return -TU_ENETUNREACH;
            unsigned charged = 0;
            for (auto& item : endpoints) {
                if (item.used && item.uid == uid)
                    ++charged;
                if (!item.used && !e)
                    e = &item;
            }
            if (charged >= endpoints_per_uid)
                return -TU_ENOBUFS;
            if (!next_endpoint)
                return -TU_EOVERFLOW;
            if (!e && growth.segment) {
                const auto index = endpoints.size();
                if (growth.publish(endpoints))
                    e = &endpoints[index];
            }
            if (e) {
                e->used = e->alive = true;
                e->closing = e->releasing = false;
                e->provider = context;
                e->number = next_endpoint++;
                e->remote = 0;
                e->uid = uid;
                e->type = kind;
                e->ready = 0;
                e->receive_timeout = e->send_timeout = 0;
                e->ready_sequence = e->release_request = 0;
                return 0;
            }
            if (endpoints.size() == endpoints_count)
                return -TU_ENOBUFS;
        }
        if (!growth.prepare())
            return -TU_ENOMEM;
    }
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
    nullptr, false, nullptr, nullptr,
    [](uint64_t incarnation, unsigned lane) {
        {
            LockedIrq guard(lock);
            auto* p = provider(incarnation);
            if (!p || lane >= p->owners || (p->takes_work && (p->direct_lanes & (1u << lane))))
                return;
            p->direct_lanes |= 1u << lane;
        }
        signal_provider();
    },
    [](vfs::File& file) -> service_binding::FlagMirror*& {
        return static_cast<Endpoint*>(file.context)->mirrors;
    },
    [](vfs::File& file, uint64_t id, uintptr_t cursor, uintptr_t data, unsigned pages, bool transmit) -> long {
        auto& e = *static_cast<Endpoint*>(file.context);
        binding_message = {};
        binding_message.request.operation = transmit ? wire::Operation::attach_transmit_window : wire::Operation::attach_receive_window;
        const ::network::receive::Attachment attachment{id, cursor, data, pages, 0};
        x86::copy_ram(binding_message.data, &attachment, sizeof(attachment));
        binding_message.request.payload_bytes = sizeof(attachment);
        const long result = call(e, binding_message);
        if (result) return result;
        const auto& reply = binding_message.reply;
        return reply.outcome == wire::Outcome::completed && !reply.token && !reply.result &&
               !reply.payload_bytes ? 0 : -TU_EIO;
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
        input->operation > TU_NET_RESOLVER6)
        return -TU_EINVAL;
    const bool mutation =
        input->operation == TU_NET_REPLACE || input->operation == TU_NET_FLUSH_NEIGHBORS ||
        (input->operation == TU_NET_TUNING && input->tuning.operation == TU_SYSCTL_WRITE) ||
        (input->operation == TU_NET_RESOLVER && input->resolver.operation != 0) ||
        (input->operation == TU_NET_DHCP4 && input->dhcp4.operation != TU_NET_DHCP4_SHOW) ||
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
    {
        LockedIrq guard(lock);
        for (auto& p : providers)
            if (p.process == &process) {
                disconnect(p.incarnation);
                p.process = nullptr; // Role loss precedes Process destruction.
            }
    }
    notify();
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
            (q.flags & ~(TUNIX_RESOLVE_NONBLOCK | TUNIX_RESOLVE_SEARCH)) || !q.name_bytes ||
            q.name_bytes > 255 ||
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
            q.type == TU_RESOLVE_ADDRESSES ? 4 : 3,
            TU_O_CLOEXEC | ((q.flags & TUNIX_RESOLVE_NONBLOCK) ? TU_O_NONBLOCK : 0), &q);
    }
    if (command == unsigned(wire::Control::management_open)) {
        if (address || scope > UINT32_MAX) return -TU_EINVAL;
        return open_management(unsigned(scope));
    }
    if (command == unsigned(wire::Control::management_request)) {
        if (scope >= vfs::max_descriptors) return -TU_EBADF;
        return management_request(int(scope), address);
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
        if (__atomic_load_n(&process.task_count, __ATOMIC_ACQUIRE) != 1)
            return -TU_EBUSY;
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
    if (scope && command != unsigned(wire::Control::bind_provider))
        return -TU_EINVAL;
    if (command == unsigned(wire::Control::bind_provider)) {
        const unsigned owners = scope ? unsigned(scope) : 2;
        if (address || scope > 16 || !owners || (owners & (owners - 1)))
            return -TU_EINVAL;
        LockedIrq guard(lock);
        for (auto& p : providers)
            if (p.incarnation == process.incarnation)
                return -TU_EBUSY;
        for (auto& p : providers)
            if (!p.process) {
                p = {&process, process.incarnation, true, owners};
                return 0;
            }
        return -TU_ENOSPC;
    }
    if (command == unsigned(wire::Control::unbind_provider)) {
        if (address)
            return -TU_EINVAL;
        {
            LockedIrq guard(lock);
            disconnect(process.incarnation);
        }
        notify();
        return 0;
    }
    if (command == unsigned(wire::Control::take_work)) {
        if (address) return -TU_EINVAL;
        LockedIrq guard(lock);
        auto* p = provider(process.incarnation);
        if (!p) return -TU_EIO;
        p->takes_work = true;
        const auto work = p->direct_lanes | (p->queued_commands ? wire::copied_work : 0u);
        p->direct_lanes = 0;
        return work;
    }
    if (command == unsigned(wire::Control::wake)) {
        signal_provider();
        notify();
        return 0;
    }
    if (command == unsigned(wire::Control::direct_complete)) {
        if (address) return -TU_EINVAL;
        bindings.wake();
        return 0;
    }
    if (command == unsigned(wire::Control::readiness)) {
        // No datagram is transferred. Snapshot only the contiguous state fields
        // of the v1 envelope and preserve sequence-only wakeups for RPC retries.
        struct State { uint64_t ready, endpoint, sequence, reserved; } state;
        constexpr auto offset = offsetof(wire::Message, readiness);
        static_assert(offset + sizeof(State) == offsetof(wire::Message, data));
        if (address > UINTPTR_MAX - offset ||
            !user::copy_from(*process.space, &state, address + offset, sizeof(state)))
            return -TU_EFAULT;
        if (state.reserved || state.ready & ~uint64_t(TU_POLLIN | TU_POLLOUT | TU_POLLERR | TU_POLLHUP))
            return -TU_EINVAL;
        Endpoint* changed = nullptr;
        {
            LockedIrq guard(lock);
            if (!provider(process.incarnation)) return -TU_EIO;
            for (auto& e : endpoints) {
                if (!e.used || e.provider != process.incarnation || e.remote != state.endpoint)
                    continue;
                if (state.sequence <= e.ready_sequence) return 0;
                e.ready = state.ready;
                e.ready_sequence = state.sequence;
                changed = &e; // Published segments live for the kernel lifetime.
                break;
            }
        }
        if (!changed) return -TU_ENOENT;
        changed->changes.wake_all();
        changed->poll.notify();
        return 0;
    }
    if (command > unsigned(wire::Control::readiness))
        return -TU_EINVAL;
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    if (command != unsigned(wire::Control::next) &&
        !user::copy_from(*process.space, &m, address, sizeof(m)))
        return -TU_EFAULT;
    if (command == unsigned(wire::Control::next)) {
        Slot* found = nullptr;
        bool have_message = false;
        {
            LockedIrq guard(lock);
            if (!provider(process.incarnation))
                return -TU_EIO;
            auto* current = provider(process.incarnation);
            for (unsigned n = 0; n < slots.size(); ++n) {
                const auto index = (current->rpc_cursor + n) % slots.size();
                auto& slot = slots[index];
                if (slot.used && !slot.fetched && !slot.done &&
                    slot.message.request.incarnation == process.incarnation) {
                    found = &slot;
                    break;
                }
            }
            // Final descriptor releases have prepaid storage. Continuous RPCs
            // must not starve them and exhaust otherwise reusable socket slots.
            // Alternate when both classes are ready; neither class waits for
            // the other to become empty.
            if (!found || current->prefer_release) {
                for (unsigned n = 0; n < endpoints.size(); ++n) {
                    const auto index = (current->release_cursor + n) % endpoints.size();
                    auto& e = endpoints[index];
                    if (e.used && !e.alive && !e.releasing && e.provider == process.incarnation) {
                        current->release_cursor = (index + 1) % endpoints.size();
                        m.request.abi_version = wire::version;
                        m.request.operation = wire::Operation::release;
                        m.request.incarnation = e.provider;
                        m.request.endpoint = e.remote;
                        m.request.cookie = e.number;
                        if (!next_request || next_request >= (uint64_t(1) << 63))
                            return -TU_EOVERFLOW;
                        m.request.request = next_request++;
                        e.releasing = true;
                        e.release_request = m.request.request;
                        have_message = true;
                        current->prefer_release = false;
                        break;
                    }
                }
            }
            if (!have_message && found) {
                m = found->message;
                found->fetched = true;
                for (unsigned n = 0; n < slots.size(); ++n)
                    if (&slots[n] == found) { current->rpc_cursor = (n + 1) % slots.size(); break; }
                have_message = true;
                current->prefer_release = true;
            }
            if (have_message)
                --current->queued_commands;
        }
        if (!have_message)
            return -TU_EAGAIN;
        if (!user::copy_to(*process.space, address, &m, sizeof(m))) {
            retire(process);
            return -TU_EFAULT;
        }
        return 0;
    }
    long result = 0;
    Slot* completed_slot = nullptr;
    Endpoint* changed = nullptr;
    {
        LockedIrq guard(lock);
        if (!provider(process.incarnation))
            return -TU_EIO;
        if (m.reserved || m.readiness & ~uint64_t(TU_POLLIN | TU_POLLOUT | TU_POLLERR | TU_POLLHUP))
            return -TU_EINVAL;
        Slot* found = nullptr;
        for (auto& slot : slots)
            if (slot.used && slot.fetched && !slot.done &&
                slot.message.request.request == m.reply.request &&
                slot.message.request.incarnation == process.incarnation) {
                found = &slot;
                break;
            }
        if (!found) {
            bool released = false;
            if (m.reply.operation == wire::Operation::release && !m.reply.error &&
                m.reply.abi_version == wire::version &&
                m.reply.incarnation == process.incarnation &&
                m.reply.outcome == wire::Outcome::completed && !m.reply.token &&
                !m.reply.result && !m.reply.payload_bytes)
                for (auto& e : endpoints)
                    if (e.used && e.releasing && !e.alive &&
                        e.provider == process.incarnation && e.remote == m.reply.endpoint &&
                        e.number == m.reply.cookie && e.release_request == m.reply.request) {
                        e.used = false;
                        released = true;
                        break;
                    }
            if (!released)
                result = -TU_EINVAL;
        } else {
            const auto& r = found->message.request;
            if (m.reply.abi_version != wire::version || m.reply.operation != r.operation ||
                m.reply.request != r.request || m.reply.endpoint != r.endpoint ||
                m.reply.incarnation != r.incarnation || m.reply.cookie != r.cookie ||
                m.reply.error > 4095 || m.reply.payload_bytes > wire::maximum_payload ||
                unsigned(m.reply.outcome) < 1 || unsigned(m.reply.outcome) > 4) {
                disconnect(process.incarnation);
                result = -TU_EIO;
            } else {
                found->message.reply = m.reply;
                found->message.state_sequence = m.state_sequence;
                x86::copy_ram(found->message.data, m.data, m.reply.payload_bytes);
                found->done = true;
                completed_slot = found;
                for (auto& e : endpoints)
                    if (e.used && e.provider == process.incarnation && e.number == r.cookie) {
                        if (m.state_sequence > e.ready_sequence) {
                            e.ready = m.readiness;
                            e.ready_sequence = m.state_sequence;
                            changed = &e;
                        }
                        break;
                    }
            }
        }
    }
    if (completed_slot) completed_slot->completion.wake_all();
    if (changed) {
        changed->changes.wake_all();
        changed->poll.notify();
    }
    if (result == -TU_EIO) notify();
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
    const auto uid = user::credentials(p).user.real;
    Endpoint* e = nullptr;
    const auto allocation = allocate_endpoint(context, uid, kind, e);
    if (allocation)
        return allocation;
    Buffer storage;
    auto* memory_file = memory::allocate(sizeof(vfs::File));
    if (!storage.message || !memory_file) {
        memory::deallocate(memory_file);
        LockedIrq guard(lock);
        e->used = false;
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
            for (auto& old : endpoints)
                if (&old != e && old.used && old.provider == context &&
                    old.remote == m.reply.result)
                    result = -TU_EIO;
            if (!result)
                e->remote = m.reply.result;
        }
        if (!result)
            result = vfs::install_reference(*p.files, *file, flags & TU_O_CLOEXEC);
        const auto ack = finish(*e, m, result >= 0);
        if (result < 0) {
            if (ack)
                result = -TU_EIO;
            else {
                LockedIrq guard(lock);
                e->remote = 0;
            }
        }
    }
    if (result == -TU_EIO) {
        {
            LockedIrq guard(lock);
            disconnect(e->provider);
        }
        notify();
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
    if (!stream(e.type))
        return -TU_ENOTSUP;
    Buffer storage;
    if (!storage.message)
        return -TU_ENOMEM;
    auto& m = *storage.message;
    m.request.operation = wire::Operation::listen;
    m.request.argument[0] = backlog > 0 ? unsigned(backlog) : 1;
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
    auto result =
        allocate_endpoint(listener.provider, user::credentials(process).user.real, listener.type, child);
    if (result)
        return result;
    Buffer storage;
    auto* memory_file = memory::allocate(sizeof(vfs::File));
    if (!storage.message || !memory_file) {
        memory::deallocate(memory_file);
        LockedIrq guard(lock);
        child->used = false;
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
                for (const auto& old : endpoints)
                    if (&old != child && old.used && old.provider == child->provider &&
                        old.remote == m.reply.result)
                        result = -TU_EIO;
                if (!result)
                    child->remote = m.reply.result;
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
                    child->remote = 0;
                }
            }
            child->operation.unlock();
        }
    }
    if (result == -TU_EIO) {
        {
            LockedIrq guard(lock);
            disconnect(listener.provider);
        }
        notify();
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
        AddressValue value{};
        auto error = decode_address(e.type, address, length, value, operation == 3);
        if (error)
            return error;
        if (operation == unsigned(wire::Operation::bind) && stream(e.type)) {
            const auto& process = *user::current_task()->process;
            const auto* grant = process.space->cap_generation;
            const unsigned port = unsigned(value.port[0]) * 256 + value.port[1];
            if (grant && grant->admits(m.uid) && process.space->cap_network == e.provider &&
                port && port < 1024 &&
                (grant->spec.tcp_bind[value.ipv6 ? 1 : 0][port / 64] & (UINT64_C(1) << (port % 64))))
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
            if (length != 4) return -TU_EINVAL;
            uint32_t enabled;
            if (!user::copy_from(*process.space, &enabled, value, 4)) return -TU_EFAULT;
            return enabled == 1 ? 0 : -TU_ENOTSUP; // Mapped dual-stack endpoints are not implemented.
        }
        uint32_t capacity;
        if (!user::copy_from(*process.space, &capacity, length, 4)) return -TU_EFAULT;
        const uint32_t enabled = 1, actual = 4;
        const auto copied = capacity < actual ? capacity : actual;
        return (!copied || user::copy_to(*process.space, value, &enabled, copied)) &&
               user::copy_to(*process.space, length, &actual, 4) ? 0 : -TU_EFAULT;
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
        if (length != 4)
            return -TU_EINVAL;
        if (!user::copy_from(*p.space, &supplied, value, 4))
            return -TU_EFAULT;
        if (supplied < 0)
            return -TU_EINVAL;
        const uint64_t v = unsigned(supplied);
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
        auto error = decode_address(static_cast<Endpoint*>(pin.file->context)->type, peer, peer_length, destination);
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
        auto error = decode_address(static_cast<Endpoint*>(pin.file->context)->type, v.header.name, v.header.namelen, destination);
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
