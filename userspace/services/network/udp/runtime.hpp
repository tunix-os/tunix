#pragma once
#include "../../benchmark_wait.hpp"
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
        unsigned interface{};
    };

    struct FrameInput {
        unsigned interface{};
        bool passive{}, datagram{};
        typename Pool::Pin packet;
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
        internet::Owner::Routes routes; // Owner-private immutable configuration snapshot.
        Server<Pool, Worker> server;
        tcp::Server<Worker> streams;
        direct::Owner direct;
        pthread_t thread{};
        bool ready{}, failed{};
        struct Link {
            Worker* worker{};
            unsigned interface{};
            nic::Client client;
            internet::Owner* internet{};
            internet::Transport* transport{};
        } links[2];
        uint64_t frame_handoffs{}, frame_drops{};


        Worker(Runtime& r, unsigned i)
            : runtime(r), index(i),
              pool(
                  i + 1, [](void* p) { static_cast<Worker*>(p)->notify(); }, this),
              routes(r.routes_),
              server(i, r.bindings_, *this, r.tokens_),
              streams(i, r.tcp_directory_, *this, r.tokens_) {}

        void notify() {
            bool saturated;
            if (event.publish(saturated))
                fatal();
        }

        [[noreturn]] void fatal(unsigned line = __builtin_LINE()) {
            dprintf(2, "network-srv: socket owner=%u protocol failure line=%u errno=%d\n", index, line, errno);
            _exit(1);
        }

        bool local(uint32_t address) const {
            if (address >> 24 == 127)
                return true;
            internet::SelectedRoute selected;
            return routes.local(1, address, 0, selected);
        }

        bool select(uint32_t destination, uint32_t bound, uint32_t& source, unsigned& route) const {
            if (destination >> 24 == 127) {
                if (bound && bound >> 24 != 127) return false;
                source = bound ? bound : 0x7f000001;
                route = 0;
                return true;
            }
            internet::SelectedRoute selected;
            if (!routes.local(1, destination, bound, selected) &&
                !routes.select(1, destination, bound, selected)) return false;
            for (unsigned i = 0; i < runtime.count_; ++i) {
                if (selected.attachment == runtime.attachments_[i]) {
                    source = selected.source;
                    route = i;
                    return true;
                }
            }
            return false;
        }

        bool writable() {
            if (!pool.available())
                return false;
            for (unsigned i = 0; i < runtime.count_; ++i)
                if (!runtime.output_[index][index % runtime.groups_[i]].available())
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
            Output output{source, destination, static_cast<Pool::Pin&&>(pin), 17, route};
            const auto owner = index % runtime.groups_[route];
            return runtime.push(runtime.output_[index][owner], output, owner) ? 0 : EAGAIN;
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
            Output output{source, destination, static_cast<Pool::Pin&&>(pin), 6, route};
            const auto owner = index % runtime.groups_[route];
            return runtime.push(runtime.output_[index][owner], output, owner);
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

        /** NIC queue placement is a hint. Fragments always converge by complete
         * reassembly key; established tuples converge on their published socket
         * owner. ARP/quoted ICMP are bounded control broadcasts so owner-local
         * caches and recent-output validation remain independent. */
        static void receive_frame(void* context, internet::Bytes bytes) {
            auto& link = *static_cast<Link*>(context);
            auto& w = *link.worker;
            auto& r = w.runtime;
            const auto groups = r.groups_[link.interface];
            internet::Ethernet ethernet;
            if (internet::ethernet(bytes, ethernet) != internet::Decode::okay) {
                ++w.frame_drops; return;
            }
            bool broadcast = ethernet.type == 0x0806;
            unsigned owner = 0;
            if (ethernet.type == 0x0800) {
                internet::IPv4 ip;
                if (internet::ipv4(ethernet.payload, ip) != internet::Decode::okay) {
                    ++w.frame_drops; return;
                }
                if (ip.more_fragments || ip.fragment_offset) {
                    // Mix all fragments identically; transport ports are absent
                    // from non-initial fragments and must never enter this key.
                    uint32_t hash = r.fragment_seed_ ^ ip.source;
                    hash = (hash ^ ip.destination) * 0x9e3779b1u;
                    hash = (hash ^ (uint32_t(ip.identification) << 8) ^ ip.protocol) * 0x85ebca6bu;
                    owner = (hash ^ (hash >> 16)) % groups;
                } else if (ip.protocol == 6) {
                    tcp::Segment segment;
                    if (tcp::decode(ip, segment) != internet::Decode::okay) { ++w.frame_drops; return; }
                    const tcp::Tuple tuple{ip.destination, ip.source, segment.header.destination, segment.header.source};
                    tcp::Binding binding;
                    owner = r.tcp_directory_.lookup(tuple, binding) && !binding.listener
                        ? binding.owner : r.tcp_directory_.flow_owner(tuple, r.layout_.count());
                    owner %= groups;
                } else if (ip.protocol == 17) {
                    Datagram datagram;
                    Binding binding;
                    if (!udp::decode(ip, datagram)) { ++w.frame_drops; return; }
                    if (r.bindings_.lookup(1, ip.destination, datagram.destination, ip.source, datagram.source, binding))
                        owner = binding.owner % groups;
                } else if (ip.protocol == 1 && ip.payload.size >= 8) {
                    broadcast = ip.payload.data[0] == 3 || ip.payload.data[0] == 11 || ip.payload.data[0] == 12;
                }
            }
            const unsigned first = broadcast ? 0 : owner, end = broadcast ? groups : owner + 1;
            for (unsigned to = first; to < end; ++to) {
                const bool passive = ethernet.type == 0x0806 && to != 0;
                if (to == w.index) {
                    link.internet->receive(bytes, passive);
                    continue;
                }
                auto pin = w.pool.create(bytes.data, bytes.size);
                if (!pin) { ++w.frame_drops; continue; }
                FrameInput frame{link.interface, passive, false, static_cast<Pool::Pin&&>(pin)};
                if (r.push(r.frames_[w.index][to], frame, to)) ++w.frame_handoffs;
                else ++w.frame_drops;
            }
        }

        static void reassembled_error(void* context, internet::Bytes bytes) {
            auto& link = *static_cast<Link*>(context);
            auto& w = *link.worker;
            for (unsigned to = 0; to < w.runtime.groups_[link.interface]; ++to) {
                if (to == w.index) continue; // Reassembly owner already delivered it.
                auto pin = w.pool.create(bytes.data, bytes.size);
                if (!pin) { ++w.frame_drops; continue; }
                FrameInput frame{link.interface, false, true, static_cast<Pool::Pin&&>(pin)};
                if (w.runtime.push(w.runtime.frames_[w.index][to], frame, to)) ++w.frame_handoffs;
                else ++w.frame_drops;
            }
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
            for (unsigned device = 0; device < runtime.count_; ++device) {
                if (index >= runtime.groups_[device]) continue;
                auto& link = links[device];
                link.worker = this; link.interface = device;
                if (!link.client.open(6 + device, nullptr, 0, index)) fatal();
                const auto interface = runtime.primary_[device];
                internet::Mac mac;
                for (unsigned i = 0; i < 6; ++i) mac.bytes[i] = uint8_t(link.client.mac >> (8 * i));
                link.internet = allocate<internet::Owner>(interface, mac, routes);
                link.transport = allocate<internet::Transport>(link.client);
                if (!link.internet || !link.transport ||
                    !link.internet->partition_ids(index, runtime.groups_[device]) ||
                    !link.transport->start()) fatal();
                link.internet->udp_input(this, input);
                link.internet->tcp_input(this, tcp_input);
                link.transport->receiver(&link, receive_frame);
                link.internet->reassembled_errors(&link, reassembled_error);
            }
            __atomic_store_n(&ready, true, __ATOMIC_RELEASE);
            Output pending[16];
            uint64_t waits = 0, timed = 0;
#if TUNIX_NETWORK_BENCHMARK
            uint64_t timer_late = 0, timer_late_max = 0, timer_late_ns = 0;
#endif
            for (;;) {
                if (event.prepare_scan())
                    fatal();
#if TUNIX_NETWORK_BENCHMARK
                // Earliest real protocol deadline at turn entry. Zero means
                // immediate local work, not a timer, and is excluded.
                auto due = streams.next_deadline();
                for (const auto& link : links)
                    if (link.internet) {
                        const auto next = link.internet->next_deadline();
                        if (next && next < due) due = next;
                    }
                const auto tick = nic::Client::now();
                if (due && due != UINT64_MAX && tick > due) {
                    const auto late = tick - due;
                    ++timer_late;
                    timer_late_ns += late;
                    if (late > timer_late_max) timer_late_max = late;
                }
#endif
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
                    FrameInput frame;
                    for (unsigned budget = 0; budget < 16 && runtime.frames_[from][index].pop(frame); ++budget) {
                        if (frame.interface >= runtime.count_ || !links[frame.interface].internet) fatal();
                        auto* internet = links[frame.interface].internet;
                        internet->tick(nic::Client::now());
                        if (frame.datagram)
                            internet->receive_reassembled_error({frame.packet.data(), frame.packet.size()});
                        else internet->receive({frame.packet.data(), frame.packet.size()}, frame.passive);
                        frame.packet.reset();
                        work = true;
                    }
                    auto& out = pending[from];
                    if (!out.packet && runtime.output_[from][index].pop(out))
                        runtime.workers_[from]->notify();
                    if (out.packet) {
                        if (out.interface >= runtime.count_ || !links[out.interface].internet) fatal();
                        auto* internet = links[out.interface].internet;
                        // A descheduled owner may have an old timer snapshot.
                        // Age prior work before assigning a new packet deadline.
                        internet->tick(nic::Client::now());
                        const auto result = internet->send(
                            out.destination, out.protocol, {out.packet.data(), out.packet.size()},
                            out.protocol == 6, {}, out.source);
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
                for (auto& link : links) {
                    if (!link.internet) continue;
                    auto* internet = link.internet;
                    auto* transport = link.transport;
                    auto& client = link.client;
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
                        if (got < 0 && errno == EINTR)
                            continue; // Stop/resume interrupts waits, not the queue contract.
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
                    for (const auto& link : links)
                        if (link.internet && link.internet->next_deadline() < deadline)
                            deadline = link.internet->next_deadline();
                    if (!deadline)
                        continue; // Local packet created behind this turn's scan.
                    const auto now = nic::Client::now();
                    // Expired output retries can be backpressured. Credit returns
                    // wake immediately; this bounded retry avoids a timer busy loop.
                    if (deadline <= now)
                        deadline = now + 1000000;
                    pollfd descriptors[2];
                    for (unsigned i = 0; i < 2; ++i)
                        descriptors[i] = {links[i].internet ? links[i].client.fd : -1, POLLIN, 0};
                    bool ready;
                    ++waits;
                    timed += deadline != UINT64_MAX;
                    if (event.wait(descriptors, 2, deadline, ready) < 0 && errno != EINTR)
                        fatal();
                    for (const auto& descriptor : descriptors)
                        if (descriptor.revents & (POLLERR | POLLHUP | POLLNVAL)) fatal();
                }
            }
#if TUNIX_NETWORK_BENCHMARK
            network_benchmark::counters("stack", index);
            dprintf(2, "network-bench-timers owner=%u late=%llu sum_ns=%llu max_ns=%llu\n",
                    index, (unsigned long long)timer_late, (unsigned long long)timer_late_ns,
                    (unsigned long long)timer_late_max);
#endif
            dprintf(2, "network-srv: idle owner=%u waits=%llu timed=%llu\n", index,
                    (unsigned long long)waits, (unsigned long long)timed);
            const auto counts = streams.counts();
            dprintf(
                2,
                "network-srv: TCP owner=%u expanded=%llu remote-listener=%llu stale-hints=%llu\n",
                index, (unsigned long long)counts.expanded,
                (unsigned long long)counts.remote_listener, (unsigned long long)counts.stale_hints);
            dprintf(2, "network-srv: frames owner=%u handoffs=%llu drops=%llu\n", index,
                    (unsigned long long)frame_handoffs, (unsigned long long)frame_drops);
            for (auto& link : links) {
                if (!link.internet) continue;
                link.internet->shutdown();
                if (!link.transport->retire() || !link.client.close_clean()) fatal();
                dispose(link.transport); dispose(link.internet);
                link.transport = nullptr; link.internet = nullptr;
            }
        }
    };

    Bindings<> bindings_;
    tcp::Directory<> tcp_directory_;
    Tokens tokens_;
    const socket::OwnerLayout layout_;
    const unsigned count_, worker_count_;
    cpu_set_t allowed_{};
    unsigned groups_[2]{1, 1};
    internet::Attachment attachments_[2]{};
    const uint32_t fragment_seed_ = arc4random();
    internet::Owner::Routes routes_;
    internet::InterfaceAddress primary_[2]{};
    runtime::OwnerQueue<socket::Message*, 32> commands_[16];
    runtime::OwnerMatrix<Delivery<Pool>, 32> input_;
    runtime::OwnerMatrix<TcpInput, 32> tcp_input_;
    runtime::OwnerMatrix<Output, 32> output_;
    runtime::OwnerMatrix<FrameInput, 32> frames_;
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
            // Copied calls and prepaid releases use independently bounded broker storage.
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
            !errors_.initialize(worker_count_) || !frames_.initialize(worker_count_) || dispatcher_event_.initialize(true))
            _exit(1);
        // Snapshot real negotiated hardware groups before workers become visible.
        // This temporary connection is retired completely before group zero is
        // enrolled by its persistent owner. The attachment token is an immutable
        // interface incarnation stamp, not a capability or a borrowed mapping.
        for (unsigned i = 0; i < count_; ++i) {
            nic::Client query;
            if (!query.open(6 + i) || query.groups > worker_count_) _exit(1);
            groups_[i] = query.groups;
            const auto identity = query.lanes[0].identity();
            attachments_[i] = {1, identity.driver_instance, identity.attachment};
            if (!query.close_clean()) _exit(1);
        }
        // Qualification profile construction is isolated from packet-path
        // selection. Workers receive sealed private snapshots before launch;
        // future management publication must replace them at owner boundaries.
        for (unsigned i = 0; i < count_; ++i) {
            primary_[i] = {attachments_[i], 0x0a000b01u + (i << 8), 24, 1500};
            if (!routes_.add_interface(primary_[i]) ||
                !routes_.add_route({attachments_[i], primary_[i].address & 0xffffff00, 0, 0, 24}))
                _exit(1);
        }
        routes_.seal();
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
        if (control(socket::Control::bind_provider, nullptr, layout_.count()) < 0 ||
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
#if TUNIX_NETWORK_BENCHMARK
        auto report = [&](const char* name, auto& matrix) {
            uint64_t published = 0, pressure = 0, peak = 0;
            for (unsigned from = 0; from < worker_count_; ++from)
                for (unsigned to = 0; to < worker_count_; ++to) {
                    const auto stats = matrix[from][to].statistics();
                    published += stats.publications;
                    pressure += stats.pressure;
                    if (stats.peak > peak) peak = stats.peak;
                }
            dprintf(2, "network-bench-queues kind=%s publications=%llu pressure=%llu peak=%llu capacity=32\n",
                    name, (unsigned long long)published, (unsigned long long)pressure,
                    (unsigned long long)peak);
        };
        report("udp", input_); report("tcp", tcp_input_); report("output", output_);
        report("errors", errors_); report("frames", frames_);
#endif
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
                while (output_[from][to].pop(out)) {}
                FrameInput frame;
                while (frames_[from][to].pop(frame)) {}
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
