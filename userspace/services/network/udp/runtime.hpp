#pragma once
#include "server.hpp"
#include "../owner_matrix.hpp"
#include "../tcp/server.hpp"
#include "../direct/owner.hpp"
#include "../internet/transport.hpp"
#include "../../completion_notification.hpp"
#include <tunix/service.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>

namespace network::udp {
// Freestanding services do not link the C++ allocation runtime.
template <class T, class... Args> T* allocate(Args&&... args) {
    void* memory = nullptr;
    if (posix_memalign(&memory, alignof(T) < sizeof(void*) ? sizeof(void*) : alignof(T), sizeof(T)))
        return nullptr;
    return new (memory) T(static_cast<Args&&>(args)...);
}

template <class T> void dispose(T* value) {
    if (value) {
        value->~T();
        free(value);
    }
}

/** Startup-fixed socket owners with up to two independently delegated NICs.
 * Socket identity chooses a logical owner, never a CPU or interface. Each
 * producer has a private lane to each destination; packet pins cross lanes,
 * never mutable endpoint pointers. A one-owner/two-NIC configuration adds an
 * I/O-only worker for the second interface. Private completion events join
 * cross-owner work, returned credits, NIC readiness and protocol deadlines. */
class Runtime {
    using Pool = runtime::PacketPool<128, 8192>;

    struct Output {
        uint32_t source{}, destination{};
        typename Pool::Pin packet;
        uint8_t protocol = 17;
    };

    struct TcpInput {
        uint64_t endpoint{};
        tcp::Tuple tuple;
        typename Pool::Pin packet;
    };

    struct Error {
        uint64_t endpoint{};
        unsigned code{};
        uint32_t peer{};
        uint16_t port{};
        uint32_t source{}, sequence{};
        uint16_t local_port{}, mtu{};
        uint8_t protocol = 17;
    };

    struct Worker {
        Runtime& runtime;
        unsigned index;
        tunix::service::CompletionNotification event;
        Pool pool;
        Server<Pool, Worker> server;
        tcp::Server<Worker> streams;
        direct::Owner direct;
        pthread_t thread{};
        bool ready{}, failed{};
        nic::Client client;
        internet::Owner* internet{};
        internet::Transport* transport{};

        Worker(Runtime& r, unsigned i)
            : runtime(r), index(i),
              pool(
                  i + 1, [](void* p) { static_cast<Worker*>(p)->notify(); }, this),
              server(i, r.bindings_, *this, r.tokens_),
              streams(i, r.tcp_directory_, *this, r.tokens_) {}

        void notify() {
            bool saturated;
            if (event.publish(saturated))
                fatal();
        }

        [[noreturn]] void fatal() {
            dprintf(2, "network-srv: socket owner protocol failure errno=%d\n", errno);
            _exit(1);
        }

        bool local(uint32_t address) const {
            if (address >> 24 == 127)
                return true;
            for (unsigned i = 0; i < runtime.count_; ++i)
                if (address == runtime.address_[i])
                    return true;
            return false;
        }

        bool select(uint32_t destination, uint32_t bound, uint32_t& source, unsigned& route) const {
            if (destination >> 24 == 127) {
                if (bound && bound >> 24 != 127)
                    return false;
                source = bound ? bound : 0x7f000001;
                route = 0;
                return true;
            }
            if (!internet::physical_unicast(destination) || !(destination & 255) ||
                (destination & 255) == 255)
                return false;
            for (unsigned i = 0; i < runtime.count_; ++i)
                if ((destination & 0xffffff00) == (runtime.address_[i] & 0xffffff00) &&
                    (!bound || bound == runtime.address_[i])) {
                    source = runtime.address_[i];
                    route = i;
                    return true;
                }
            return false; // No implicit default route in this static profile.
        }

        bool writable() {
            if (!pool.available())
                return false;
            for (unsigned i = 0; i < runtime.count_; ++i)
                if (!runtime.output_[index][i].available())
                    return false;
            return true;
        }

        int send(unsigned route, uint32_t source, uint32_t destination, uint16_t source_port,
                 uint16_t destination_port, internet::Bytes bytes) {
            uint8_t packet[8192];
            const auto size = encode(source, destination, source_port, destination_port, bytes,
                                     packet, sizeof(packet));
            if (!size)
                return EMSGSIZE;
            auto pin = pool.create(packet, size);
            if (!pin)
                return EAGAIN;
            Output output{source, destination, static_cast<Pool::Pin&&>(pin)};
            return runtime.push(runtime.output_[index][route], output, route) ? 0 : EAGAIN;
        }

        uint32_t random() {
            return arc4random();
        }

        bool emit(uint32_t source, uint32_t destination, tcp::Header header, tcp::Options options,
                  internet::Bytes bytes) {
            unsigned route = 0;
            uint32_t selected = 0;
            if (!select(destination, source, selected, route))
                return false;
            uint8_t packet[1500];
            const auto size =
                tcp::encode(source, destination, header, options, bytes, packet, sizeof(packet));
            if (!size)
                fatal();
            auto pin = pool.create(packet, size);
            if (!pin)
                return false;
            Output output{source, destination, static_cast<Pool::Pin&&>(pin), 6};
            return runtime.push(runtime.output_[index][route], output, route);
        }

        uint64_t reset_epoch{};
        unsigned resets{};

        static void tcp_input(void* context, const internet::IPv4& ip) {
            auto& w = *static_cast<Worker*>(context);
            tcp::Segment segment;
            if (tcp::decode(ip, segment) != internet::Decode::okay || !segment.header.source ||
                !segment.header.destination)
                return;
            const tcp::Tuple tuple{ip.destination, ip.source, segment.header.destination,
                                   segment.header.source};
            tcp::Binding binding;
            if (!w.runtime.tcp_directory_.lookup(tuple, binding)) {
                if (segment.header.flags & tcp::rst)
                    return;
                const auto now = nic::Client::now();
                if (now - w.reset_epoch >= tcp::second) {
                    w.resets = 0;
                    w.reset_epoch = now;
                }
                if (w.resets >= 32)
                    return;
                ++w.resets;
                tcp::Header reset{tuple.local_port, tuple.peer_port, 0, 0, 0, 0, tcp::rst};
                if (segment.header.flags & tcp::ack)
                    reset.sequence = segment.header.acknowledgement;
                else {
                    reset.flags |= tcp::ack;
                    reset.acknowledgement = segment.header.sequence + segment.sequence_length();
                }
                w.emit(tuple.local, tuple.peer, reset, {}, {});
                return;
            }
            auto pin = w.pool.create(ip.payload.data, ip.payload.size);
            if (!pin)
                return;
            TcpInput delivery{binding.endpoint, tuple, static_cast<Pool::Pin&&>(pin)};
            const unsigned owner =
                binding.listener
                    ? w.runtime.tcp_directory_.flow_owner(tuple, w.runtime.layout_.count())
                    : binding.owner;
            (void)w.runtime.push(w.runtime.tcp_input_[w.index][owner], delivery, owner);
        }

        static bool input(void* context, const internet::IPv4& ip) {
            auto& w = *static_cast<Worker*>(context);
            unsigned destination = 0;
            const auto result = udp::route(ip, 1, w.pool, w.runtime.bindings_, [&](unsigned to) {
                destination = to;
                return to < w.runtime.layout_.count() ? &w.runtime.input_[w.index][to] : nullptr;
            });
            if (result == Input::delivered)
                w.runtime.workers_[destination]->notify();
            return result != Input::no_port;
        }

        void publish(socket::Message& m) {
            if (!m.state_sequence)
                return;
            const auto result = control(socket::Control::readiness, &m);
            if (result < 0 && errno != ENOENT)
                fatal();
        }

        void socket_request(socket::Message& m) {
            const bool listener = streams.is_listener(m.request.endpoint);
            if ((m.request.operation == socket::Operation::create && m.request.argument[0] == 1) ||
                streams.contains(m.request.endpoint))
                streams.request(m, nic::Client::now());
            else
                server.request(m);
            // Accept commit and close change tickets on remote flow owners.
            // Publish only after the ledger mutation, never before scanning it.
            if (listener)
                runtime.notify_all();
        }

        void run() {
            // Placement is an optimization, not part of endpoint identity. The
            // startup mask is stable while these workers are created. Later
            // supervisor placement may migrate a worker without moving sockets.
            unsigned ordinal = index % unsigned(CPU_COUNT(&runtime.allowed_));
            unsigned selected = 0;
            for (; selected < CPU_SETSIZE; ++selected) {
                if (!CPU_ISSET(selected, &runtime.allowed_))
                    continue;
                if (!ordinal)
                    break;
                --ordinal;
            }
            cpu_set_t mask{};
            CPU_SET(selected, &mask);
            if (pthread_setaffinity_np(pthread_self(), sizeof(mask), &mask))
                fatal();
            unsigned low, high, cpu;
            for (unsigned attempt = 0;; ++attempt) {
                asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
                if (cpu == selected)
                    break;
                if (attempt == 1000)
                    fatal();
                sched_yield();
            }
            dprintf(2,
                    "network-srv: worker=%u cpu=%u socket-owners=%u NICs=%u placement verified\n",
                    index, cpu, runtime.layout_.count(), runtime.count_);
            if (index < runtime.count_) {
                if (!client.open(6 + index))
                    fatal();
                const auto id = client.lanes[0].identity();
                const internet::Attachment attachment{1, id.driver_instance, id.attachment};
                const internet::InterfaceAddress interface{attachment, runtime.address_[index], 24,
                                                           1500};
                internet::Owner::Routes routes;
                if (!routes.add_interface(interface) ||
                    !routes.add_route({attachment, interface.address & 0xffffff00, 0, 0, 24}))
                    fatal();
                routes.seal();
                internet::Mac mac;
                for (unsigned i = 0; i < 6; ++i)
                    mac.bytes[i] = uint8_t(client.mac >> (8 * i));
                internet = allocate<internet::Owner>(interface, mac, routes);
                transport = allocate<internet::Transport>(client);
                if (!internet || !transport || !transport->start())
                    fatal();
                internet->udp_input(this, input);
                internet->tcp_input(this, tcp_input);
            }
            __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
            Output pending[16];
            uint64_t waits = 0, timed = 0;
            for (;;) {
                if (event.prepare_scan())
                    fatal();
                bool work = false;
                socket::Message* command = nullptr;
                for (unsigned budget = 0; budget < 16 && runtime.commands_[index].pop(command);
                     ++budget) {
                    auto run = [&](socket::Message& m) {
                        socket_request(m);
                        publish(m);
                    };
                    if (!direct.control(*command, run))
                        socket_request(*command);
                    if (control(socket::Control::reply, command) < 0)
                        fatal();
                    dispose(command);
                    runtime.notify_dispatcher();
                    work = true;
                }
                for (unsigned from = 0; from < runtime.worker_count_; ++from) {
                    Delivery<Pool> input;
                    for (unsigned budget = 0; budget < 16 && runtime.input_[from][index].pop(input);
                         ++budget) {
                        socket::Message message;
                        server.input(input, message);
                        publish(message);
                        work = true;
                    }
                    TcpInput stream;
                    for (unsigned budget = 0;
                         budget < 16 && runtime.tcp_input_[from][index].pop(stream); ++budget) {
                        internet::IPv4 ip;
                        ip.source = stream.tuple.peer;
                        ip.destination = stream.tuple.local;
                        ip.protocol = 6;
                        ip.payload = {stream.packet.data(), stream.packet.size()};
                        tcp::Segment segment;
                        if (tcp::decode(ip, segment) == internet::Decode::okay)
                            streams.input(stream.endpoint, stream.tuple, segment,
                                          nic::Client::now());
                        const unsigned origin = runtime.layout_.owner(stream.endpoint);
                        if (origin != index && origin < runtime.layout_.count())
                            runtime.workers_[origin]->notify();
                        stream.packet.reset();
                        work = true;
                    }
                    Error error;
                    for (unsigned budget = 0;
                         budget < 16 && runtime.errors_[from][index].pop(error); ++budget) {
                        socket::Message message;
                        if (error.protocol == 6)
                            streams.error(error.endpoint,
                                          {error.source, error.peer, error.local_port, error.port},
                                          error.sequence, error.code, error.mtu);
                        else {
                            server.error(error.endpoint, error.code, message, error.peer,
                                         error.port);
                            publish(message);
                        }
                        work = true;
                    }
                    if (!internet)
                        continue;
                    auto& out = pending[from];
                    if (!out.packet && runtime.output_[from][index].pop(out))
                        runtime.workers_[from]->notify();
                    if (out.packet) {
                        // A descheduled owner may have an old timer snapshot.
                        // Age prior work before assigning a new packet deadline.
                        internet->tick(nic::Client::now());
                        const bool local = out.destination == runtime.address_[index] ||
                                           out.destination >> 24 == 127;
                        const auto result = internet->send(
                            out.destination, out.protocol, {out.packet.data(), out.packet.size()},
                            out.protocol == 6, {}, local ? out.source : 0);
                        if (result != internet::Owner::Send::full) {
                            if (result != internet::Owner::Send::accepted) {
                                if (out.protocol != 6 || result != internet::Owner::Send::too_large)
                                    fatal();
                                tcp::Binding binding;
                                const tcp::Tuple tuple{out.source, out.destination,
                                                       internet::read16(out.packet.data()),
                                                       internet::read16(out.packet.data() + 2)};
                                if (runtime.tcp_directory_.lookup(tuple, binding)) {
                                    Error notification{binding.endpoint,
                                                       EMSGSIZE,
                                                       tuple.peer,
                                                       tuple.peer_port,
                                                       tuple.local,
                                                       internet::read32(out.packet.data() + 4),
                                                       tuple.local_port,
                                                       internet->mtu(tuple.peer),
                                                       6};
                                    (void)runtime.push(runtime.errors_[index][binding.owner],
                                                       notification, binding.owner);
                                }
                            }
                            out.packet.reset();
                            work = true;
                        }
                    }
                }
                if (internet) {
                    if (!transport->pump(*internet, nic::Client::now(), &work))
                        fatal();
                    internet::Owner::Error error;
                    while (internet->take_error(error)) {
                        if (error.protocol == 6) {
                            tcp::Binding binding;
                            const tcp::Tuple tuple{error.source, error.destination,
                                                   internet::read16(error.transport),
                                                   internet::read16(error.transport + 2)};
                            if (runtime.tcp_directory_.lookup(tuple, binding)) {
                                Error notification{
                                    binding.endpoint,
                                    unsigned(error.type == 3 && error.code == 3   ? ECONNREFUSED
                                             : error.type == 3 && error.code == 4 ? EMSGSIZE
                                                                                  : ENETUNREACH),
                                    tuple.peer,
                                    tuple.peer_port,
                                    tuple.local,
                                    internet::read32(error.transport + 4),
                                    tuple.local_port,
                                    error.mtu,
                                    6};
                                (void)runtime.push(runtime.errors_[index][binding.owner],
                                                   notification, binding.owner);
                            }
                            continue;
                        }
                        Binding binding;
                        if (error.protocol != 17 ||
                            !runtime.bindings_.lookup(
                                1, error.source, internet::read16(error.transport),
                                error.destination, internet::read16(error.transport + 2), binding))
                            continue;
                        Error notification{
                            binding.endpoint,
                            unsigned(error.type == 3 && error.code == 3   ? ECONNREFUSED
                                     : error.type == 3 && error.code == 4 ? EMSGSIZE
                                                                          : ENETUNREACH),
                            error.destination, internet::read16(error.transport + 2)};
                        (void)runtime.push(runtime.errors_[index][binding.owner], notification,
                                           binding.owner);
                    }
                    // Hints are advisory; drain them without blocking timer work.
                    for (unsigned budget = 0; budget < 32; ++budget) {
                        char hint[2];
                        const auto got = recv(client.fd, hint, sizeof(hint), MSG_DONTWAIT);
                        if (got < 0 && errno == EAGAIN)
                            break;
                        if (got != 1 || hint[0])
                            fatal();
                        work = true; // Rescan CQs after draining the readiness edge.
                    }
                }
                auto run = [&](socket::Message& m) { socket_request(m); };
                if (direct.poll([] { return nic::Client::now(); }, run,
                                [&](socket::Message& m) { publish(m); })) {
                    work = true;
                    if (control(socket::Control::wake) < 0)
                        fatal();
                }
                pool.collect();
                server.refresh([&](socket::Message& m) { publish(m); });
                streams.tick(nic::Client::now(), [&](socket::Message& m) { publish(m); });
                if (__atomic_load_n(&runtime.stop_, __ATOMIC_ACQUIRE) &&
                    runtime.commands_[index].drained())
                    break;
                if (!work) {
                    uint64_t deadline = streams.next_deadline();
                    if (direct.next_deadline() < deadline)
                        deadline = direct.next_deadline();
                    if (internet && internet->next_deadline() < deadline)
                        deadline = internet->next_deadline();
                    if (!deadline)
                        continue; // Local packet created behind this turn's scan.
                    const auto now = nic::Client::now();
                    // Expired output retries can be backpressured. Credit returns
                    // wake immediately; this bounded retry avoids a timer busy loop.
                    if (deadline <= now)
                        deadline = now + 1000000;
                    pollfd descriptor{internet ? client.fd : -1, POLLIN, 0};
                    bool ready;
                    ++waits;
                    timed += deadline != UINT64_MAX;
                    if (event.wait(&descriptor, 1, deadline, ready) < 0 && errno != EINTR)
                        fatal();
                    if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL))
                        fatal();
                }
            }
            dprintf(2, "network-srv: idle owner=%u waits=%llu timed=%llu\n", index,
                    (unsigned long long)waits, (unsigned long long)timed);
            const auto counts = streams.counts();
            dprintf(
                2,
                "network-srv: TCP owner=%u expanded=%llu remote-listener=%llu stale-hints=%llu\n",
                index, (unsigned long long)counts.expanded,
                (unsigned long long)counts.remote_listener, (unsigned long long)counts.stale_hints);
            if (internet) {
                internet->shutdown();
                if (!transport->retire() || !client.close_clean())
                    fatal();
                dispose(transport);
                dispose(internet);
                transport = nullptr;
                internet = nullptr;
            }
        }
    };

    Bindings<> bindings_;
    tcp::Directory<> tcp_directory_;
    Tokens tokens_;
    const socket::OwnerLayout layout_;
    const unsigned count_, worker_count_;
    cpu_set_t allowed_{};
    uint32_t address_[2]{0x0a000b01, 0x0a000c01};
    runtime::OwnerQueue<socket::Message*, 32> commands_[16];
    runtime::OwnerMatrix<Delivery<Pool>, 32> input_;
    runtime::OwnerMatrix<TcpInput, 32> tcp_input_;
    runtime::OwnerMatrix<Output, 32> output_;
    runtime::OwnerMatrix<Error, 32> errors_;
    Worker* workers_[16]{};
    pthread_t dispatcher_{};
    tunix::service::CompletionNotification dispatcher_event_;

    void notify_all() {
        for (unsigned i = 0; i < worker_count_; ++i)
            workers_[i]->notify();
    }

    void notify_dispatcher() {
        bool saturated;
        if (dispatcher_event_.publish(saturated))
            workers_[0]->fatal();
    }

    template <class Queue, class Item> bool push(Queue& lane, Item& item, unsigned owner) {
        if (!lane.push(item))
            return false;
        workers_[owner]->notify();
        return true;
    }

    bool stop_{}, dispatcher_stop_{};

    static long control(socket::Control operation, socket::Message* m = nullptr,
                        uint64_t scope = 0) {
        const long result = tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET,
                                           unsigned(operation), (uintptr_t)m, scope, 0, 0);
        if (result < 0) {
            errno = -result;
            return -1;
        }
        return result;
    }

    static void* dispatch(void* pointer) {
        auto& r = *static_cast<Runtime*>(pointer);
        while (!__atomic_load_n(&r.dispatcher_stop_, __ATOMIC_ACQUIRE)) {
            const auto observed = control(socket::Control::capture_event);
            if (observed < 0)
                r.workers_[0]->fatal();
            // Capture first, then request every direct-binding scan. A kick
            // predating capture is covered by this scan; a later kick changes
            // the predicate and prevents parking. Waking only after wait would
            // strand a request whose kick arrived before our first capture.
            r.notify_all();
            auto* message = allocate<socket::Message>();
            if (!message)
                r.workers_[0]->fatal();
            if (control(socket::Control::next, message) < 0) {
                dispose(message);
                if (errno != EAGAIN)
                    r.workers_[0]->fatal();
                if (!__atomic_load_n(&r.dispatcher_stop_, __ATOMIC_ACQUIRE) &&
                    control(socket::Control::wait_event, nullptr, uint64_t(observed)) < 0 &&
                    errno != EINTR)
                    r.workers_[0]->fatal();
                continue;
            }
            // Kernel caps outstanding calls at 32 plus 128 prepaid releases.
            // Wait for this exact owner's lane, never replay or drop a command.
            const unsigned owner =
                message->request.endpoint
                    ? r.layout_.owner(message->request.endpoint)
                    : unsigned(message->request.cookie & (r.layout_.count() - 1));
            if (owner >= r.layout_.count())
                r.workers_[0]->fatal();
            auto& lane = r.commands_[owner];
            for (;;) {
                if (r.dispatcher_event_.prepare_scan())
                    r.workers_[0]->fatal();
                if (lane.push(message))
                    break;
                bool ready;
                if (r.dispatcher_event_.wait(nullptr, 0, UINT64_MAX, ready) < 0 && errno != EINTR)
                    r.workers_[0]->fatal();
            }
            r.workers_[owner]->notify();
        }
        return nullptr;
    }

public:
    explicit Runtime(unsigned count, unsigned owners = 2)
        : bindings_(arc4random()), tcp_directory_((uint64_t(arc4random()) << 32) | arc4random()),
          tokens_(1, owners), layout_(owners), count_(count),
          worker_count_(count > owners ? count : owners) {}

    void start() {
        if (!layout_.count() || !count_ || count_ > 2 ||
            pthread_getaffinity_np(pthread_self(), sizeof(allowed_), &allowed_) ||
            !CPU_COUNT(&allowed_) || !input_.initialize(worker_count_) ||
            !tcp_input_.initialize(worker_count_) || !output_.initialize(worker_count_) ||
            !errors_.initialize(worker_count_) || dispatcher_event_.initialize(true))
            _exit(1);
        for (unsigned i = 0; i < worker_count_; ++i) {
            workers_[i] = allocate<Worker>(*this, i);
            if (!workers_[i] || workers_[i]->event.initialize(true))
                _exit(1);
        }
        // All notification targets exist before any producer can publish.
        for (unsigned i = 0; i < worker_count_; ++i) {
            if (pthread_create(
                    &workers_[i]->thread, nullptr,
                    [](void* p) -> void* {
                        static_cast<Worker*>(p)->run();
                        return nullptr;
                    },
                    workers_[i]))
                _exit(1);
        }
        for (unsigned i = 0; i < worker_count_; ++i)
            while (!__atomic_load_n(&workers_[i]->ready, __ATOMIC_ACQUIRE)) {
                const timespec delay{0, 1000000};
                nanosleep(&delay, nullptr);
            }
        if (control(socket::Control::bind_provider) < 0 ||
            pthread_create(&dispatcher_, nullptr, dispatch, this))
            _exit(1);
    }

    void stop() {
        if (__atomic_exchange_n(&dispatcher_stop_, true, __ATOMIC_ACQ_REL))
            return;
        if (control(socket::Control::wake) < 0)
            _exit(1);
        notify_dispatcher();
        pthread_join(dispatcher_, nullptr);
        for (auto& lane : commands_)
            lane.close();
        __atomic_store_n(&stop_, true, __ATOMIC_RELEASE);
        notify_all();
        for (unsigned i = 0; i < worker_count_; ++i)
            pthread_join(workers_[i]->thread, nullptr);
        // Close every kernel-owned admission word before destroying the mapping
        // ledger. Joined workers cannot retain a live pointer into new backing.
        if (control(socket::Control::unbind_provider) < 0)
            _exit(1);
        // Join all producers before destroying sockets, queues, then pools.
        for (unsigned from = 0; from < worker_count_; ++from)
            for (unsigned to = 0; to < worker_count_; ++to) {
                Delivery<Pool> in;
                while (input_[from][to].pop(in)) {
                }
                TcpInput stream;
                while (tcp_input_[from][to].pop(stream)) {
                }
                Output out;
                while (output_[from][to].pop(out)) {
                }
            }
        tcp_directory_.close_listeners();
        for (unsigned i = 0; i < worker_count_; ++i) {
            auto* w = workers_[i];
            w->server.clear();
            w->streams.clear();
        }
        for (unsigned i = 0; i < worker_count_; ++i) {
            auto*& w = workers_[i];
            w->pool.close();
            w->pool.collect();
            if (w->pool.live())
                w->fatal();
            dispose(w);
            w = nullptr;
        }
    }

    ~Runtime() {
        stop();
    }
};
}
