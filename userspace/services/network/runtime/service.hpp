// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/internal/doh.h>
#include "../tcp/handoff.hpp"
#include "../../benchmark_wait.hpp"
#if TUNIX_NETWORK_BENCHMARK
#include "../../benchmark_cpu.hpp"
#endif
#include "../udp/server.hpp"
#include "work_schedule.hpp"
#include "../management/configuration.hpp"
#include "../management/dhcp_configuration.hpp"
#include "../management/ipv6.hpp"
#include "../autoconf/dhcp4_client.hpp"
#include "../autoconf/dhcp4_link.hpp"
#include "../owner_matrix.hpp"
#include "../packet_storage.hpp"
#include "../tcp/server.hpp"
#include "../direct/owner.hpp"
#include "../resolver/service.hpp"
#include <tunix/service.h>
#include "../internet/transport.hpp"
#include "../ipv6/controller.hpp"
#include "../../completion_notification.hpp"
#include <tunix/service.h>
#include <tunix/network_context.h>
#include <stdlib.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

namespace network {
namespace dhcp4 = autoconf::dhcp4;
// Integration owns both transports; protocol implementations retain their namespaces.
using udp::Binding;
using udp::Bindings;
using udp::Datagram;
using udp::Delivery;
using udp::Input;
using udp::Server;
using udp::Tokens;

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

// Startup-owned arrays for admitted interfaces and workers. Keep addresses stable while
// workers and transport callbacks borrow elements.
template <class T> class StartupArray {
    T* data_ = nullptr;
    unsigned count_ = 0;

public:
    StartupArray() = default;
    StartupArray(const StartupArray&) = delete;
    StartupArray& operator=(const StartupArray&) = delete;

    ~StartupArray() {
        for (auto& entry : *this)
            entry.~T();
        free(data_);
    }

    bool initialize(unsigned count) {
        if (data_)
            return false;
        if (!count)
            return true;
        void* storage = nullptr;
        if (count > SIZE_MAX / sizeof(T) ||
            posix_memalign(&storage, alignof(T) < sizeof(void*) ? sizeof(void*) : alignof(T),
                           sizeof(T) * count))
            return false;
        data_ = static_cast<T*>(storage);
        for (unsigned i = 0; i < count; ++i)
            new (data_ + i) T{};
        count_ = count;
        return true;
    }

    T* begin() {
        return data_;
    }

    T* end() {
        return count_ ? data_ + count_ : data_;
    }

    const T* begin() const {
        return data_;
    }

    const T* end() const {
        return count_ ? data_ + count_ : data_;
    }

    T& operator[](unsigned i) {
        return data_[i];
    }

    const T& operator[](unsigned i) const {
        return data_[i];
    }
};

/** A single worker sets and drains hints for its own destinations. */
class OwnerBits {
    StartupArray<uint64_t> words_;

public:
    bool initialize(unsigned owners) {
        return words_.initialize((owners + 63) / 64);
    }

    void set(unsigned owner) {
        words_[owner / 64] |= uint64_t(1) << (owner % 64);
    }

    void clear(unsigned owner) {
        words_[owner / 64] &= ~(uint64_t(1) << (owner % 64));
    }

    void clear_all() {
        for (auto& word : words_)
            word = 0;
    }

    template <class Visit> void each(Visit visit) {
        unsigned first = 0;
        for (auto word : words_) {
            for (; word; word &= word - 1)
                visit(first + __builtin_ctzll(word));
            first += 64;
        }
    }
};

/** Startup-fixed socket owners and runtime-sized delegated NIC state.
 * Socket identity chooses a logical owner, never a CPU or interface. Each
 * producer has a private lane to each destination; packet pins cross lanes,
 * never mutable endpoint pointers. Additional hardware groups use I/O-only workers as needed. Private completion events join
 * cross-owner work, returned credits, NIC readiness and protocol deadlines. */
class Runtime {
    static constexpr unsigned delay_key = profile::count + 2;
    static constexpr unsigned windows_key = delay_key + 1;
    static constexpr unsigned rx_key = windows_key + 1, tx_key = rx_key + 1;
    static constexpr unsigned receive_key = tx_key + 1;
    static constexpr unsigned receive_max_key = receive_key + 1,
                              receive_auto_key = receive_max_key + 1,
                              receive_pool_key = receive_auto_key + 1;
    static constexpr unsigned receive_charged_key = receive_pool_key + 1,
                              receive_cached_key = receive_charged_key + 1,
                              receive_borrowed_key = receive_cached_key + 1,
                              receive_growth_key = receive_borrowed_key + 1,
                              receive_denied_key = receive_growth_key + 1,
                              receive_budget_denied_key = receive_denied_key + 1;
    static constexpr unsigned receive_queued_key = receive_budget_denied_key + 1,
                              receive_zero_key = receive_queued_key + 1,
                              receive_refill_work_key = receive_zero_key + 1,
                              receive_refill_delay_key = receive_refill_work_key + 1,
                              receive_reclaimed_key = receive_refill_delay_key + 1;
    static constexpr unsigned work_key = receive_reclaimed_key + 1;
    static constexpr unsigned ipv6_fragment_key = work_key + runtime::WorkSettings::count;
    static constexpr unsigned ipv4_fragment_key = ipv6_fragment_key + 1;
    static constexpr unsigned arp_key = ipv4_fragment_key + 1;
    static constexpr unsigned tx_frames_key = arp_key + 3;
    static constexpr unsigned quote_bytes_key = tx_frames_key + 1;
    static constexpr unsigned slaac_limit_key = quote_bytes_key + 1;
    static constexpr unsigned ipv6_tx_key = slaac_limit_key + 1;
    static constexpr unsigned ipv6_unresolved_key = ipv6_tx_key + 1;
    static constexpr unsigned handoff_bytes_key = ipv6_unresolved_key + 1;
    static constexpr unsigned tuning_keys = handoff_bytes_key + 1;
    static constexpr const char* handoff_bytes_name = "net.service.packet_handoff_bytes";
    static constexpr const char* ipv6_tx_name = "net.ipv6.tx_queue_bytes";
    static constexpr const char* ipv6_unresolved_name = "net.ipv6.neigh.unres_qlen_bytes";
    static constexpr const char* slaac_limit_name = "net.ipv6.slaac_max_addresses";
    static constexpr const char* quote_bytes_name = "net.icmp.quote_history_bytes";
    static constexpr const char* tx_frames_name = "net.ipv4.tx_queue_len";

    inline static constexpr struct {
        const char* name;
        size_t internet::NeighborSettings::* value;
    } arp_controls[]{
        {"net.ipv4.neigh.gc_thresh2", &internet::NeighborSettings::soft},
        {"net.ipv4.neigh.gc_thresh3", &internet::NeighborSettings::hard},
        {"net.ipv4.neigh.unres_qlen_bytes", &internet::NeighborSettings::queue_bytes},
    };

    static_assert(tx_frames_key == arp_key + sizeof(arp_controls) / sizeof(*arp_controls));
    static constexpr const char* ipv6_fragment_budget_name = "net.ipv6.ip6frag_high_thresh";
    static constexpr const char* ipv4_fragment_budget_name = "net.ipv4.ipfrag_high_thresh";
    static constexpr const char* receive_names[]{"net.tcp.recv_window_max",
                                                 "net.tcp.recv_autotune",
                                                 "net.tcp.rx_pool_bytes",
                                                 "net.tcp.rx_pool_charged",
                                                 "net.tcp.rx_pool_cached",
                                                 "net.tcp.rx_pool_borrowed",
                                                 "net.tcp.recv_growth",
                                                 "net.tcp.recv_growth_denied",
                                                 "net.tcp.rx_budget_denied",
                                                 "net.tcp.recv_queued",
                                                 "net.tcp.zero_windows",
                                                 "net.tcp.rx_refill_work_ns",
                                                 "net.tcp.rx_refill_max_delay_ns",
                                                 "net.tcp.rx_pool_reclaimed"};
    static_assert(unsigned(autoconf::dhcp6::State::disabled) == TU_NET_DHCP6_STATE_DISABLED &&
                  unsigned(autoconf::dhcp6::State::bound) == TU_NET_DHCP6_BOUND &&
                  unsigned(autoconf::dhcp6::State::cooling) == TU_NET_DHCP6_COOLING);
    using Pool = runtime::PacketStorage;
    static constexpr unsigned tcp_batch_bytes = 8192;

    // Independent backpressure domains. A fragmentable IPv4 datagram can
    // retain its head for two minutes during ID recovery. Neither TCP nor
    // ID-independent datagrams (DF, IPv6 and local delivery) wait for it.
    enum OutputLane : unsigned { datagram, stream, fragmentable, output_lanes };

    enum InputLane : unsigned { udp_input, tcp_input, input_error, input_frame, input_lanes };

    static constexpr unsigned cross_lanes = input_lanes + unsigned(output_lanes);

    struct Output {
        uint32_t source{}, destination{};
        typename Pool::Pin packet;
        uint8_t protocol = 17;
        unsigned interface{};
        bool atomic{}; ///< Trusted small datagrams may use DF without fragment IDs.
        Scoped6 source6{}, destination6{};
        bool ipv6{};
        unsigned train_mss{}, train_offset{}; // Only IPv4 TCP data crosses as a train.
    };

    struct PendingOutput {
        Output head[output_lanes];
    };

    struct FrameInput {
        unsigned interface{};
        bool passive{}, datagram{};
        typename Pool::Pin packet;
        bool dhcp{};
        bool ipv6{}; ///< Reassembled ICMPv6 quote, without an Ethernet header.
    };

    struct LeaseUpdate {
        uint64_t epoch{};
        unsigned device{};
        dhcp4::Lease lease{}; // No address means withdrawal.
    };

    struct LeaseCompletion {
        uint64_t epoch{};
        unsigned device{};
        uint64_t accepted{};
    };

    struct TcpInput {
        uint64_t endpoint{};
        tcp::Tuple tuple;
        typename Pool::Pin packet;
        tcp::Tuple6 tuple6{};
        uint16_t ends[16]{}; // Exclusive byte ends within one immutable packet pin.
        uint8_t count{}, next{};
        bool ipv6{};

        bool same_flow(const TcpInput& other) const {
            return endpoint == other.endpoint && ipv6 == other.ipv6 &&
                   (ipv6 ? tuple6 == other.tuple6 : tuple == other.tuple);
        }
    };

    struct Error {
        uint64_t endpoint{};
        unsigned code{};
        uint32_t peer{};
        uint16_t port{};
        uint32_t source{}, sequence{};
        uint16_t local_port{}, mtu{};
        uint8_t protocol = 17;
        Scoped6 source6{}, peer6{};
        bool ipv6{};
    };

    struct Worker {
        Runtime& runtime;
        unsigned index;
        tunix::service::CompletionNotification event;
        // Fund packet backing per worker so available bytes and wakeups are
        // local to the same allocator. Reuse is independent of this limit.
        ByteBudget packet_budget{internet::Frames::default_limit * 2048ull};
        Pool pool;
        StartupArray<PendingOutput> pending;
        internet::Owner::Routes routes; // Owner-private immutable configuration snapshot.
        bool loopback = true;
        internet::IdHistory ids;
        bool recovery_fenced{};
        Server<Pool, Worker> server;
        tcp::ReceivePool receive_pool;
        using Receive = tcp::ReceiveBuffer<(1u << 30), tcp::PooledReceiveStorage<>>;
        tcp::Server<Worker, Receive> streams;
        udp::Server<Pool, Worker, IPv6Family> server6;
        tcp::Server<Worker, Receive, IPv6Family> streams6;
        StartupArray<ipv6::Configuration> configuration6;
        uint64_t generation6{};
        StartupArray<bool> input6_turn;
        // A NIC drain builds one same-flow handoff at a time. On the other side,
        // each segment still consumes one unit of the fair cross-owner budget.
        StartupArray<TcpInput> incoming_tcp;
        TcpInput building_tcp{};
        uint8_t building_bytes[tcp_batch_bytes];
        unsigned building_owner{};
        StartupArray<tcp::HandoffBacklog<TcpInput>> backlog;
        unsigned retained_batches{};
        OwnerBits pending_tcp;
        StartupArray<bool> awaiting_space; // Consumer clears the armed edge after a pop.
        bool receiving_batch{};
        uint64_t ingress_now{};
        bool batching_hints{};
        OwnerBits pending_hints; // Work or returned credit by destination.
        resolver::Service<Worker> resolver;
        direct::Owner direct;
        pthread_t thread{};
        bool ready{}, failed{};

        struct Link {
            Worker* worker{};
            unsigned interface{};
            nic::Client client;
            internet::Owner* internet{};
            internet::Transport* transport{};
            ipv6::Controller<Link>* ipv6{};
            dhcp4::Client dhcp;
            uint64_t dhcp_epoch{};
            bool dhcp_enabled{};

            uint32_t random() {
                return worker->random();
            }

            void fatal() {
                worker->fatal();
            }

            bool frame(network::internet::Bytes bytes) {
                return send_control(bytes);
            }

            void changed() {
                if (worker->index)
                    return; // Only the link control owner publishes configuration.
                auto& runtime = worker->runtime;
                pthread_mutex_lock(&runtime.configuration6_lock_);
                if (!runtime.configuration6_[interface].copy_from(ipv6->configuration()))
                    worker->fatal();
                if (!__atomic_add_fetch(&runtime.generation6_, 1ull, __ATOMIC_RELEASE))
                    worker->fatal();
                pthread_mutex_unlock(&runtime.configuration6_lock_);
                runtime.notify_all();
                __atomic_store_n(&runtime.families_dirty_, true, __ATOMIC_RELEASE);
                if (Runtime::control(socket::Control::wake) < 0)
                    worker->fatal();
            }

            void router_dns() {
                worker->runtime.publish_learned6();
            }

            void lease(const autoconf::dhcp6::Lease& lease) {
                worker->runtime.leases6_[interface] = lease;
                worker->runtime.publish_learned6();
            }

            void advertisement(network::ipv6::Address, const network::ipv6::Discovery&, uint64_t) {}

            bool input(const network::ipv6::Packet& packet, uint64_t now) {
                return worker->input6(interface, packet, now);
            }

            void icmp(const network::ipv6::Packet&, uint64_t) {}

            void path_error(network::ipv6::Address source, network::ipv6::Address destination,
                            uint8_t protocol, network::internet::Bytes bytes, unsigned mtu,
                            unsigned code) {
                if (bytes.size < 8 || (protocol != 6 && protocol != 17))
                    return;
                Error error{};
                error.code = code;
                error.protocol = protocol;
                error.source6 = {source, source.link_local() ? interface + 2 : 0};
                error.peer6 = {destination, destination.link_local() ? interface + 2 : 0};
                error.local_port = network::internet::read16(bytes.data);
                error.port = network::internet::read16(bytes.data + 2);
                error.mtu = mtu;
                error.ipv6 = true;
                unsigned owner;
                if (protocol == 6) {
                    tcp::Binding6 binding;
                    if (!worker->runtime.tcp_directory6_.lookup(
                            {error.source6, error.peer6, error.local_port, error.port}, binding))
                        return;
                    error.endpoint = binding.endpoint;
                    error.sequence = network::internet::read32(bytes.data + 4);
                    owner = binding.owner;
                } else {
                    udp::Binding6 binding;
                    if (!worker->runtime.bindings6_.lookup(1, error.source6, error.local_port,
                                                           error.peer6, error.port, binding))
                        return;
                    error.endpoint = binding.endpoint;
                    owner = binding.owner;
                }
                (void)worker->runtime.push(worker->runtime.errors_[worker->index][owner], error,
                                           owner);
            }

            void reassembled_error(network::internet::Bytes bytes) {
                auto& w = *worker;
                for (unsigned to = 0; to < w.runtime.groups_[interface]; ++to) {
                    if (to == w.index)
                        continue;
                    auto pin = w.pool.create(bytes.data, bytes.size);
                    if (!pin) {
                        ++w.frame_drops;
                        continue;
                    }
                    FrameInput frame{interface, false, true, static_cast<Pool::Pin&&>(pin),
                                     false,     true};
                    if (w.runtime.push(w.runtime.frames_[w.index][to], frame, to))
                        ++w.frame_handoffs;
                    else
                        ++w.frame_drops;
                }
            }

            void receive6(network::internet::Bytes bytes) {
                network::internet::Ethernet ethernet;
                if (ipv6 &&
                    network::internet::ethernet(bytes, ethernet) == network::internet::Decode::okay)
                    ipv6->receive(ethernet, worker->receiving_batch ? worker->ingress_now
                                                                    : nic::Client::now());
            }

            bool send(dhcp4::Request request, internet::Mac hop) {
                uint8_t frame[dhcp4::request_frame_size];
                if (!dhcp4::request_frame(request, hop, frame))
                    return false;
                return send_control({frame, sizeof(frame)});
            }

            bool arp(uint32_t address, bool announce) {
                uint8_t frame[dhcp4::arp_frame_size];
                dhcp4::arp_frame(dhcp.identity().mac, address, announce, frame);
                return send_control({frame, sizeof(frame)});
            }

            bool send_control(internet::Bytes bytes) {
                bool submitted;
                if (!transport->control_output(bytes, submitted))
                    worker->fatal();
                return submitted;
            }

            bool change(const dhcp4::Lease* lease) {
                LeaseUpdate change{dhcp_epoch, interface, lease ? *lease : dhcp4::Lease{}};
                if (!worker->runtime.lease_updates_.push(change))
                    return false;
                if (Runtime::control(socket::Control::wake) < 0)
                    worker->fatal();
                return true;
            }

            void receive_control(internet::Bytes bytes, bool is_dhcp) {
                if (!dhcp_enabled || worker->index ||
                    (!is_dhcp && (bytes.size < 14 || internet::read16(bytes.data + 12) != 0x0806)))
                    return;
                internet::Ethernet eth;
                if (internet::ethernet(bytes, eth) != internet::Decode::okay)
                    return;
                if (is_dhcp) {
                    internet::IPv4 ip;
                    udp::Datagram udp;
                    dhcp4::Reply reply;
                    if (internet::ipv4(eth.payload, ip) == internet::Decode::okay &&
                        udp::decode(ip, udp) &&
                        dhcp4::receive_reply(eth, ip, udp, dhcp.identity(), dhcp.lease().address,
                                             reply) == dhcp4::Decode::okay)
                        dhcp.receive(reply, eth.source, nic::Client::now(), random());
                } else if (eth.type == 0x0806 && (eth.destination == dhcp.identity().mac ||
                                                  eth.destination == dhcp4::broadcast_mac)) {
                    internet::Arp packet;
                    if (internet::arp(eth, packet) == internet::Decode::okay)
                        dhcp.observe_arp(packet, nic::Client::now());
                }
            }
        };

        StartupArray<Link> links;
        StartupArray<pollfd> control_descriptors;
        StartupArray<tunix::service::DirectionalEvent*> wait_peers;

        uint64_t frame_handoffs{}, frame_drops{};
        profile::Counters profile_local, profile_published;
        runtime::WorkSchedule cross_schedule;
        unsigned ack_delay_applied{};
        bool windows_applied{};

        Worker(Runtime& r, unsigned i)
            : runtime(r), index(i),
              pool(
                  packet_budget,
                  [](void* p) {
                      auto& owner = *static_cast<Worker*>(p);
                      if (profile::active)
                          ++profile::active->values[profile::packet_retire_hints];
                      owner.notify();
                  },
                  this),
              routes(r.configuration_.routes), loopback(r.configuration_.loopback),
              server(i, r.bindings_, *this, r.tokens_),
              receive_pool(
                  r.receive_budget_,
                  [](void* p) { static_cast<Worker*>(p)->runtime.notify_refiller(); }, this,
                  [](void*) { return nic::Client::now(); }),
              streams(i, r.tcp_directory_, *this, r.tokens_, &receive_pool),
              server6(i, r.bindings6_, *this, r.tokens_),
              streams6(i, r.tcp_directory6_, *this, r.tokens_, &receive_pool),
              resolver(*this, r.resolver_policy_) {
            const auto event_peers = r.count_ < TUNIX_EVENT_VECTOR_MAX_WORDS
                                         ? r.count_
                                         : TUNIX_EVENT_VECTOR_MAX_WORDS - 1;
            if (!links.initialize(r.count_) || !configuration6.initialize(r.count_) ||
                !wait_peers.initialize(event_peers) ||
                !control_descriptors.initialize(size_t(r.count_) + 1) ||
                !pending.initialize(r.worker_count_) || !input6_turn.initialize(r.worker_count_) ||
                !incoming_tcp.initialize(r.worker_count_) || !backlog.initialize(r.worker_count_) ||
                !awaiting_space.initialize(r.worker_count_) ||
                !pending_tcp.initialize(r.worker_count_) ||
                !pending_hints.initialize(r.worker_count_) ||
                !ids.initialize(i, r.worker_count_,
                                TUNIX_NIC_MULTI_TEST ? 0 : internet::DatagramIds::lifetime))
                fatal();
            size_t addresses = 0;
            for (const auto& record : r.configuration_.records)
                addresses += record.kind == TU_NET_ADDRESS && record.interface_id > 1;
            if (!ids.reserve_available(addresses))
                fatal();
            for (const auto& record : r.configuration_.records) {
                if (record.kind == TU_NET_ADDRESS && record.interface_id > 1 &&
                    !ids.admit(1, record.address))
                    fatal();
            }
        }

        void notify() {
            profile::CpuSample sample(profile::worker_notify_samples, profile::active != nullptr);
            bool saturated;
            bool kernel_call = false;
            if (event.publish(saturated, profile::active ? &kernel_call : nullptr))
                fatal();
            if (kernel_call)
                ++profile::active->values[profile::kernel_wake_calls];
        }

        void publish_hint(unsigned owner) {
            if (owner != index && profile::active)
                ++profile::active->values[receiving_batch ? profile::ingress_peer_notices
                                                          : profile::other_peer_notices];
            runtime.workers_[owner]->notify();
        }

        // A lane already contains the work. One notification per destination
        // covers packets, ACK output and credit returns in a bounded drain.
        // Include our own lane: a callback can publish behind the current scan.
        void hint(unsigned owner) {
            if (batching_hints)
                pending_hints.set(owner);
            else
                publish_hint(owner);
        }

        void flush_hints() {
            pending_hints.each([&](unsigned owner) {
                pending_hints.clear(owner);
                publish_hint(owner);
            });
        }

        bool queue_output(Output& packet, unsigned owner) {
            auto lane = packet.protocol == 6 ? OutputLane::stream : OutputLane::datagram;
            if (lane == OutputLane::datagram && !packet.ipv6 && !packet.atomic &&
                !local(packet.destination))
                lane = OutputLane::fragmentable;
            if (!runtime.output_[lane][index][owner].push(packet))
                return false;
            if (packet.protocol == 6 && owner != index && profile::active)
                ++profile::active->values[profile::tcp_peer_outputs];
            hint(owner);
            return true;
        }

        [[noreturn]] void fatal(unsigned line = __builtin_LINE()) {
            dprintf(2, "network-srv: socket owner=%u protocol failure line=%u errno=%d\n", index,
                    line, errno);
            _exit(1);
        }

        bool local(uint32_t address) const {
            if (address >> 24 == 127)
                return loopback;
            internet::SelectedRoute selected;
            return routes.local(1, address, 0, selected);
        }

        bool select(uint32_t destination, uint32_t bound, uint32_t& source, unsigned& route) const {
            if (destination >> 24 == 127) {
                if (!loopback || (bound && bound >> 24 != 127))
                    return false;
                source = bound ? bound : 0x7f000001;
                route = 0;
                return true;
            }
            internet::SelectedRoute selected;
            if (!routes.local(1, destination, bound, selected) &&
                !routes.select(1, destination, bound, selected))
                return false;
            for (unsigned i = 0; i < runtime.count_; ++i) {
                if (selected.attachment == runtime.attachments_[i]) {
                    source = selected.source;
                    route = i;
                    return true;
                }
            }
            return false;
        }

        void refresh6() {
            if (generation6 == __atomic_load_n(&runtime.generation6_, __ATOMIC_ACQUIRE))
                return;
            pthread_mutex_lock(&runtime.configuration6_lock_);
            for (unsigned i = 0; i < runtime.count_; ++i)
                if (!configuration6[i].copy_from(runtime.configuration6_[i]))
                    fatal();
            generation6 = __atomic_load_n(&runtime.generation6_, __ATOMIC_RELAXED);
            pthread_mutex_unlock(&runtime.configuration6_lock_);
            if (index)
                for (unsigned i = 0; i < runtime.count_; ++i)
                    if (links[i].ipv6)
                        links[i].ipv6->snapshot(configuration6[i]);
            auto owns = [&](Scoped6 address) { return local(address); };
            server6.withdraw(owns, [&](socket::Message& m) { publish(m); });
            streams6.withdraw(owns, [&](socket::Message& m) { publish(m); });
        }

        bool local(Scoped6 address) const {
            if (address.address.loopback())
                return loopback && !address.scope;
            for (unsigned i = 0; i < runtime.count_; ++i) {
                if (address.scope && address.scope != i + 2)
                    continue;
                const auto* local = configuration6[i].find(address.address);
                if (local && local->usable() && nic::Client::now() < local->valid)
                    return true;
            }
            return false;
        }

        bool select(Scoped6 destination, Scoped6 bound, Scoped6& source, unsigned& route) const {
            if (destination.address.loopback()) {
                if (!loopback || destination.scope || (bound && !bound.address.loopback()))
                    return false;
                source = {ipv6::loopback, 0};
                route = 0;
                return true;
            }
            const auto now = nic::Client::now();
            bool found = false;
            unsigned best_prefix = 0, best_metric = UINT32_MAX;
            for (unsigned i = 0; i < runtime.count_; ++i) {
                if ((destination.scope && destination.scope != i + 2) ||
                    (bound.scope && bound.scope != i + 2))
                    continue;
                ipv6::Address next, selected;
                unsigned prefix, metric;
                if (!configuration6[i].route(destination.address, next, now, &prefix, &metric))
                    continue;
                if (bound) {
                    const auto* local = configuration6[i].find(bound.address);
                    if (!local || !local->usable() || now >= local->valid)
                        continue;
                    selected = bound.address;
                } else if (!configuration6[i].source(destination.address, selected, now))
                    continue;
                if (!found || prefix > best_prefix ||
                    (prefix == best_prefix && metric < best_metric)) {
                    source = {selected, selected.link_local() ? i + 2 : 0};
                    route = i;
                    best_prefix = prefix;
                    best_metric = metric;
                    found = true;
                }
            }
            return found;
        }

        int send(unsigned route, Scoped6 source, Scoped6 destination, uint16_t source_port,
                 uint16_t destination_port, internet::Bytes bytes,
                 runtime::PacketSendBudget* sender = nullptr) {
            if (bytes.size > UINT16_MAX - 8 || !destination_port)
                return EMSGSIZE;
            auto pin = pool.build(bytes.size + 8, [&](uint8_t* packet, unsigned capacity) {
                return ipv6::encode_udp(source.address, destination.address, source_port,
                                        destination_port, bytes, packet, capacity);
            });
            if (!pin)
                return EAGAIN;
            if (sender)
                if (const int error = pin.account(*sender))
                    return error;
            Output out{};
            out.packet = static_cast<Pool::Pin&&>(pin);
            out.protocol = 17;
            out.interface = route;
            out.source6 = source;
            out.destination6 = destination;
            out.ipv6 = true;
            const auto owner = local(destination) ? index : index % runtime.groups_[route];
            return queue_output(out, owner) ? 0 : EAGAIN;
        }

        int send_atomic(unsigned route, Scoped6 source, Scoped6 destination, uint16_t source_port,
                        uint16_t destination_port, internet::Bytes bytes) {
            if (bytes.size > ipv6::minimum_mtu - 48)
                return EMSGSIZE;
            return send(route, source, destination, source_port, destination_port, bytes);
        }

        bool emit(Scoped6 source, Scoped6 destination, tcp::Header header, tcp::Options options,
                  internet::Bytes bytes) {
            Scoped6 selected;
            unsigned route;
            if (!select(destination, source, selected, route))
                return false;
            // SYN MSS reflects this link's current IPv6 MTU. An established
            // connection also receives local EMSGSIZE below if RA shrinks it.
            if (options.has_mss && !local(destination) && route < runtime.count_) {
                const auto limit = configuration6[route].mtu() - 60;
                if (options.mss > limit)
                    options.mss = uint16_t(limit);
            }
            uint8_t packet[1460];
            const auto size = tcp::encode(source.address, destination.address, header, options,
                                          bytes, packet, sizeof(packet));
            if (!size)
                return false;
            // A local link owner can send directly once older stream output has
            // drained. Preserve queued loopback and deferred path-error delivery.
            const bool loop = local(destination);
            const auto owner = loop ? index : index % runtime.groups_[route];
            if (!loop && owner == index && !pending[index].head[OutputLane::stream].packet &&
                runtime.output_[OutputLane::stream][index][index].empty() && links[route].ipv6 &&
                !links[route].ipv6->send(source.address, destination.address, 6, {packet, size},
                                         nic::Client::now()))
                return true;
            auto pin = pool.create(packet, size);
            if (!pin)
                return false;
            Output out{};
            out.packet = static_cast<Pool::Pin&&>(pin);
            out.protocol = 6;
            out.interface = route;
            out.source6 = source;
            out.destination6 = destination;
            out.ipv6 = true;
            return queue_output(out, owner);
        }

        bool input6(unsigned interface, const ipv6::Packet& packet, uint64_t now) {
            if (packet.next == 17) {
                unsigned destination = 0;
                const auto result = udp::route(
                    packet, interface + 2, 1, pool, runtime.bindings6_, [&](unsigned to) {
                        destination = to;
                        return to < runtime.layout_.count() ? runtime.input6_.producer(index, to)
                                                            : nullptr;
                    });
                if (result == Input::delivered)
                    runtime.workers_[destination]->notify();
                return result != Input::no_port;
            }
            tcp::Segment segment;
            if (packet.next != 6 || tcp::decode(packet, segment) != internet::Decode::okay ||
                !segment.header.source || !segment.header.destination)
                return true;
            tcp::Tuple6 tuple{
                {packet.destination, packet.destination.link_local() ? interface + 2 : 0},
                {packet.source, packet.source.link_local() ? interface + 2 : 0},
                segment.header.destination,
                segment.header.source};
            tcp::Binding6 binding;
            if (!runtime.tcp_directory6_.lookup(tuple, binding)) {
                if (!(segment.header.flags & tcp::rst)) {
                    if (now - reset_epoch >= tcp::second) {
                        resets = 0;
                        reset_epoch = now;
                    }
                    if (resets < 32) {
                        ++resets;
                        tcp::Header reset{tuple.local_port, tuple.peer_port, 0, 0, 0, 0, tcp::rst};
                        if (segment.header.flags & tcp::ack)
                            reset.sequence = segment.header.acknowledgement;
                        else {
                            reset.flags |= tcp::ack;
                            reset.acknowledgement =
                                segment.header.sequence + segment.sequence_length();
                        }
                        emit(tuple.local, tuple.peer, reset, {}, {});
                    }
                }
                return true;
            }
            const auto owner =
                binding.listener
                    ? runtime.tcp_directory6_.flow_owner(tuple, runtime.layout_.count())
                    : binding.owner;
            if (local_ingress(owner, binding.listener)) {
                streams6.input(binding.endpoint, tuple, segment, now);
                return true;
            }
            TcpInput delivery{};
            delivery.endpoint = binding.endpoint;
            delivery.tuple6 = tuple;
            delivery.ipv6 = true;
            enqueue_tcp(owner, delivery, packet.payload);
            return true;
        }

        uint64_t token() {
            return runtime.tokens_.take();
        }

        uint64_t endpoint() {
            return runtime.tokens_.endpoint(index);
        }

        bool admit(const resolver::Server& server, uint32_t& source) {
            if (!server.link) {
                unsigned route = 0;
                return select(server.address, 0, source, route);
            }
            if (server.address >> 24 == 127) {
                if (!loopback || server.link != 1 || server.generation != 1)
                    return false;
                source = 0x7f000001;
                return true;
            }
            for (const auto& attachment : runtime.attachments_) {
                if (attachment.interface != server.link ||
                    attachment.generation != server.generation)
                    continue;
                if (server.learned_source) {
                    const auto& lease = runtime.leases_[attachment.interface - 2];
                    bool allowed = lease.address == server.learned_source;
                    bool listed = false;
                    for (auto address : lease.dns)
                        listed |= address == server.address;
                    if (!allowed || !listed ||
                        lease.phase(nic::Client::now()) == dhcp4::LeasePhase::expired)
                        return false;
                }
                internet::SelectedRoute selected;
                if (!routes.local(1, server.address, server.learned_source, selected,
                                  &attachment) &&
                    !routes.select(1, server.address, server.learned_source, selected, &attachment))
                    return false;
                // Addresses are unique across attachments. Binding this source
                // retains the scoped route for both UDP and TCP engine output.
                source = selected.source;
                return true;
            }
            return false;
        }

        bool admit(const resolver::Server& server, Scoped6& source) {
            if (server.address6.loopback()) {
                if (!loopback || (server.link && (server.link != 1 || server.generation != 1)))
                    return false;
                source = {ipv6::loopback, 0};
                return true;
            }
            const Scoped6 destination{server.address6,
                                      server.address6.link_local() ? uint32_t(server.link) : 0};
            if (!server.link) {
                unsigned route;
                return select(destination, {}, source, route);
            }
            for (unsigned i = 0; i < runtime.count_; ++i) {
                if (runtime.attachments_[i].interface != server.link ||
                    runtime.attachments_[i].generation != server.generation)
                    continue;
                ipv6::Address next;
                const auto now = nic::Client::now();
                if (!configuration6[i].route(server.address6, next, now))
                    return false;
                ipv6::Address selected;
                if (!server.learned_source6.unspecified()) {
                    const auto* local = configuration6[i].find(server.learned_source6);
                    if (!local || !local->usable() || now >= local->valid)
                        return false;
                    selected = server.learned_source6;
                } else if (!configuration6[i].source(server.address6, selected, now))
                    return false;
                source = {selected, selected.link_local() ? i + 2 : 0};
                return true;
            }
            return false;
        }

        void request6(resolver::Transport transport, socket::Message& m, uint64_t now) {
            if (transport == resolver::Transport::udp)
                server6.request(m, true);
            else
                streams6.request(m, now, true);
        }

        void request(resolver::Transport transport, socket::Message& m, uint64_t now) {
            if (transport == resolver::Transport::udp)
                server.request(m, true);
            else
                streams.request(m, now, true);
        }

        bool writable(bool needs_id) {
            if (!pool.available())
                return false;
            auto row =
                runtime.output_[needs_id ? OutputLane::fragmentable : OutputLane::datagram][index];
            if (!needs_id && !row[index].available())
                return false;
            for (unsigned i = 0; i < runtime.count_; ++i)
                if (!row[index % runtime.groups_[i]].available())
                    return false;
            return true;
        }

        unsigned ipv4_output_owner(unsigned route, uint32_t destination) const {
            // Loopback select() leaves a placeholder route. Only a physical
            // route has an entry in the NIC queue-group table.
            return destination >> 24 == 127 ? index : index % runtime.groups_[route];
        }

        int send(unsigned route, uint32_t source, uint32_t destination, uint16_t source_port,
                 uint16_t destination_port, internet::Bytes bytes,
                 runtime::PacketSendBudget* sender = nullptr, bool atomic = false) {
            if (bytes.size > UINT16_MAX - 20 - 8 || !destination_port)
                return EMSGSIZE;
            auto pin = pool.build(bytes.size + 8, [&](uint8_t* packet, unsigned capacity) {
                return udp::encode(source, destination, source_port, destination_port, bytes,
                                   packet, capacity);
            });
            if (!pin)
                return EAGAIN;
            if (sender)
                if (const int error = pin.account(*sender))
                    return error;
            Output output{source, destination, static_cast<Pool::Pin&&>(pin), 17, route, atomic};
            const auto owner = ipv4_output_owner(route, destination);
            return queue_output(output, owner) ? 0 : EAGAIN;
        }

        int send_atomic(unsigned route, uint32_t source, uint32_t destination, uint16_t source_port,
                        uint16_t destination_port, internet::Bytes bytes) {
            return send(route, source, destination, source_port, destination_port, bytes, nullptr,
                        true);
        }

        uint32_t random() {
            return arc4random();
        }

        uint8_t train_scratch[8 * 1460]; // One non-reentrant TCP flush per owner.

        uint8_t* train_buffer(uint32_t source, uint32_t destination, unsigned& capacity) {
            // Check local NIC credit or space in the cross-owner handoff
            // before copying bytes from TCP retransmission storage.
            unsigned route, slot;
            uint32_t selected;
            if (!select(destination, source, selected, route) || local(destination))
                return nullptr;
            const unsigned owner = index % runtime.groups_[route];
            if (!__atomic_load_n(&runtime.tso_[route].tso[owner], __ATOMIC_ACQUIRE))
                return nullptr;
            if (owner != index) {
                // Leave room in one immutable handoff pin for all TCP options.
                capacity = tcp_batch_bytes - 60;
                return runtime.output_[OutputLane::stream][index][owner].available() ? train_scratch
                                                                                     : nullptr;
            }
            if (pending[index].head[OutputLane::stream].packet ||
                !runtime.output_[OutputLane::stream][index][index].empty())
                return nullptr;
            auto& link = links[route];
            return link.internet && !link.internet->pending_count() && !link.internet->output() &&
                           link.transport && link.transport->train_buffer(slot)
                       ? train_scratch
                       : nullptr;
        }

        // Complete and publish one private lease. A pre-publication refusal
        // can fall back to software. After SQ publication, replay is forbidden.
        bool submit_train(Link& link, unsigned slot, uint8_t* frame, uint32_t source,
                          uint32_t destination, unsigned size, unsigned header, unsigned mss) {
            if (!link.internet->tcp_train(source, destination, frame, size, header, mss))
                return false;
            if (!link.transport->commit_train(slot, 34 + size, mss))
                fatal();
            if (profile::active) {
                ++profile_local.values[profile::tcp_tx_trains];
                profile_local.values[profile::tcp_tx_segments] += (size - header + mss - 1) / mss;
            }
            return true;
        }

        bool emit_train(uint32_t source, uint32_t destination, tcp::Header header,
                        tcp::Options options, internet::Bytes bytes, unsigned mss) {
            unsigned route, slot;
            uint32_t selected;
            if (!select(destination, source, selected, route) || local(destination))
                return false;
            const unsigned owner = index % runtime.groups_[route];
            if (owner != index) {
                uint8_t packet[tcp_batch_bytes];
                const auto size = tcp::encode(source, destination, header, options, bytes, packet,
                                              sizeof(packet), true);
                if (!size)
                    return false;
                auto pin = pool.create(packet, size);
                if (!pin)
                    return false;
                Output out{source, destination, static_cast<Pool::Pin&&>(pin), 6, route};
                out.train_mss = mss;
                return queue_output(out, owner);
            }
            auto& link = links[route];
            if (!link.transport || !link.internet)
                return false;
            auto* frame = link.transport->train_buffer(slot);
            if (!frame)
                return false;
            const auto size = tcp::encode(source, destination, header, options, bytes, frame + 34,
                                          nic::tso_stride - 34, true);
            return size && submit_train(link, slot, frame, source, destination, size,
                                        size - bytes.size, mss);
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
            // A remote unicast packet owned by this NIC worker needs no
            // handoff pin or self-notification. Keep older queued packets ahead
            // of it; loopback delivery remains deferred to avoid reentrancy.
            const auto owner = ipv4_output_owner(route, destination);
            if (owner == index && !local(destination) &&
                !pending[index].head[OutputLane::stream].packet &&
                runtime.output_[OutputLane::stream][index][index].empty() &&
                links[route].internet &&
                links[route].internet->send(destination, 6, {packet, size}, true, {}, source,
                                            nic::Client::now()) == internet::Owner::Send::accepted)
                return true;
            auto pin = pool.create(packet, size);
            if (!pin)
                return false;
            Output output{source, destination, static_cast<Pool::Pin&&>(pin), 6, route};
            return queue_output(output, owner);
        }

        uint64_t reset_epoch{};
        unsigned resets{};

        // A NIC batch is bounded by its published CQ snapshot. The local owner
        // can consume its private decoded frame synchronously once older local
        // handoffs are drained. Loopback and listener dispatch stay queued.
        bool local_ingress(unsigned owner, bool listener) {
            // Attribute established wire ingress before batching or dropping a segment.
            if (receiving_batch && !listener && profile::active)
                ++profile_local.values[owner == index ? profile::tcp_nic_same_owner
                                                      : profile::tcp_nic_cross_owner];
            return receiving_batch && owner == index && !listener && !incoming_tcp[index].packet &&
                   backlog[index].empty() && !building_tcp.count &&
                   runtime.tcp_input_[index][index].empty();
        }

        bool try_publish_tcp(unsigned owner, TcpInput& batch, const uint8_t* data, unsigned size) {
            auto* lane = runtime.tcp_input_.producer(index, owner);
            if (!lane)
                return false;
            const auto occupied = lane->occupancy();
            if (occupied >= lane->inline_records / 2) {
                // Fund one observed flight ahead while the lane still has room.
                // This is a refill watermark, not a limit on retained traffic.
                const auto demand = unsigned(occupied) + retained_batches / 2;
                if (receive_pool.cached() < demand / 2)
                    receive_pool.request(demand - receive_pool.cached());
            }
            if (!lane->available())
                return false;
            profile::Stamp start{};
            const bool timed = owner != index && profile::active;
            profile::CpuSample sample(profile::peer_publish_samples, timed);
            if (timed)
                start = profile::stamp();
            batch.packet = pool.create(data, size);
            if (!batch.packet)
                return false;
            // Overflow backing can lose its funding race to another owner.
            // Release the packet pin and let the existing retry path retain bytes.
            if (!lane->push(batch)) {
                batch.packet.reset();
                return false;
            }
            if (owner != index && profile::active) {
                ++profile::active->values[profile::tcp_peer_batches];
                profile::active->values[profile::tcp_peer_segments] += batch.count;
            }
            hint(owner);
            if (timed)
                profile::elapsed(profile_local, profile::tcp_peer_publish_ticks, start,
                                 profile::stamp());
            return true;
        }

        void publish_tcp(unsigned owner, TcpInput& batch, internet::Bytes bytes) {
            auto& queue = backlog[owner];
            if (queue.empty() && try_publish_tcp(owner, batch, bytes.data, bytes.size))
                return;
            // Refill ahead of exhaustion, outside the packet callback. A deeper
            // burst asks for proportionally more spare chunks next turn.
            const auto spare = receive_pool.cached();
            const auto demand = 8u + retained_batches / 2;
            if (spare < demand)
                receive_pool.request(demand - spare);
            if (queue.retain(receive_pool, batch, bytes.data, bytes.size)) {
                if (profile::active)
                    ++profile_local.values[profile::tcp_deferred];
                ++retained_batches;
                pending_tcp.set(owner);
                return;
            }
            if (profile::active) {
                profile_local.values[profile::tcp_handoff_drops] += batch.count;
                profile_local.values[profile::tcp_drop_pool] += batch.count;
            }
        }

        bool retry_tcp() {
            bool progress = false;
            pending_tcp.each([&](unsigned owner) {
                auto& q = backlog[owner];
                // Arm before checking space: a racing pop either sees the arm
                // or its released slot is visible to this producer's recheck.
                (void)__atomic_exchange_n(&awaiting_space[owner], true, __ATOMIC_ACQ_REL);
                for (unsigned i = 0;
                     i < 8 && q.retry(
                                  receive_pool,
                                  [&](TcpInput& batch, const uint8_t* data, unsigned bytes) {
                                      return try_publish_tcp(owner, batch, data, bytes);
                                  });
                     ++i) {
                    if (profile::active)
                        ++profile_local.values[profile::tcp_retried];
                    --retained_batches;
                    progress = true;
                }
                if (q.empty())
                    pending_tcp.clear(owner);
            });
            return progress;
        }

        void discard_backlog() {
            for (auto& q : backlog)
                while (!q.empty())
                    q.release(receive_pool);
            pending_tcp.clear_all();
            retained_batches = 0;
        }

        void flush_tcp() {
            auto& b = building_tcp;
            if (!b.count)
                return;
            publish_tcp(building_owner, b, {building_bytes, b.ends[b.count - 1]});
            b = {};
        }

        void enqueue_tcp(unsigned owner, TcpInput& delivery, internet::Bytes bytes) {
            if (bytes.size > sizeof(building_bytes)) {
                // The immutable packet pool admits at most one slot per handoff.
                if (profile::active) {
                    ++profile_local.values[profile::tcp_handoff_drops];
                    ++profile_local.values[profile::tcp_drop_size];
                }
                return;
            }
            if (!receiving_batch) {
                delivery.ends[0] = bytes.size;
                delivery.count = 1;
                publish_tcp(owner, delivery, bytes);
                return;
            }
            auto& b = building_tcp;
            if (b.count && (building_owner != owner || !b.same_flow(delivery) ||
                            b.count == sizeof(b.ends) / sizeof(b.ends[0]) ||
                            bytes.size > sizeof(building_bytes) - b.ends[b.count - 1]))
                flush_tcp();
            if (!b.count) {
                b = static_cast<TcpInput&&>(delivery);
                building_owner = owner;
            }
            const unsigned offset = b.count ? b.ends[b.count - 1] : 0;
            memcpy(building_bytes + offset, bytes.data, bytes.size);
            b.ends[b.count++] = offset + bytes.size;
        }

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
            const auto owner =
                binding.listener
                    ? w.runtime.tcp_directory_.flow_owner(tuple, w.runtime.layout_.count())
                    : binding.owner;
            if (w.local_ingress(owner, binding.listener)) {
                w.streams.input(binding.endpoint, tuple, segment, w.ingress_now);
                return;
            }
            TcpInput delivery{};
            delivery.endpoint = binding.endpoint;
            delivery.tuple = tuple;
            w.enqueue_tcp(owner, delivery, ip.payload);
        }

        static bool input(void* context, const internet::IPv4& ip) {
            auto& w = *static_cast<Worker*>(context);
            unsigned destination = 0;
            const auto result = udp::route(ip, 1, w.pool, w.runtime.bindings_, [&](unsigned to) {
                destination = to;
                return to < w.runtime.layout_.count() ? w.runtime.input_.producer(w.index, to)
                                                      : nullptr;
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
                ++w.frame_drops;
                return;
            }
            if (ethernet.type == 0x86dd) {
                // A single NIC queue owns every link-layer destination. Its
                // IPv6 controller validates ingress and routes the socket once.
                if (groups == 1) {
                    link.receive6(bytes);
                    return;
                }
                ipv6::Packet packet;
                const auto decoded = ipv6::decode(ethernet.payload, packet);
                if (decoded != ipv6::Decode::okay && decoded != ipv6::Decode::fragment) {
                    ++w.frame_drops;
                    return;
                }
                unsigned owner = 0;
                bool broadcast = false;
                const auto scope = [&](ipv6::Address address) {
                    return Scoped6{address, address.link_local() ? link.interface + 2 : 0};
                };
                if (decoded == ipv6::Decode::fragment) {
                    uint32_t hash = r.fragment_seed_ ^ packet.identification;
                    for (unsigned i = 0; i < 16; i += 4) {
                        hash = (hash ^ internet::read32(packet.source.bytes + i)) * 0x9e3779b1u;
                        hash =
                            (hash ^ internet::read32(packet.destination.bytes + i)) * 0x85ebca6bu;
                    }
                    owner = (hash ^ (hash >> 16)) % groups;
                } else if (packet.next == 6) {
                    tcp::Segment segment;
                    if (tcp::decode(packet, segment) != internet::Decode::okay) {
                        ++w.frame_drops;
                        return;
                    }
                    const tcp::Tuple6 tuple{scope(packet.destination), scope(packet.source),
                                            segment.header.destination, segment.header.source};
                    tcp::Binding6 binding;
                    owner = (r.tcp_directory6_.lookup(tuple, binding) && !binding.listener
                                 ? binding.owner
                                 : r.tcp_directory6_.flow_owner(tuple, r.layout_.count())) %
                            groups;
                } else if (packet.next == 17) {
                    ipv6::Datagram datagram;
                    udp::Binding6 binding;
                    if (!ipv6::decode_udp(packet, datagram)) {
                        ++w.frame_drops;
                        return;
                    }
                    if (datagram.destination != autoconf::dhcp6::client_port &&
                        r.bindings6_.lookup(1, scope(packet.destination), datagram.destination,
                                            scope(packet.source), datagram.source, binding))
                        owner = binding.owner % groups;
                } else if (packet.next == 58 && packet.payload.size >= 8) {
                    const auto type = packet.payload.data[0];
                    // Per-queue neighbors and actual-output histories remain
                    // private. Only queue zero answers ND or changes link policy.
                    broadcast = type < 128 || (type >= 133 && type <= 136);
                }
                const auto first = broadcast ? 0 : owner, end = broadcast ? groups : owner + 1;
                for (unsigned to = first; to < end; ++to) {
                    if (to == w.index) {
                        link.receive6(bytes);
                        continue;
                    }
                    auto pin = w.pool.create(bytes.data, bytes.size);
                    if (!pin) {
                        ++w.frame_drops;
                        continue;
                    }
                    FrameInput frame{link.interface, false, false, static_cast<Pool::Pin&&>(pin)};
                    if (r.push(r.frames_[w.index][to], frame, to))
                        ++w.frame_handoffs;
                    else
                        ++w.frame_drops;
                }
                return;
            }
            bool broadcast = ethernet.type == 0x0806;
            bool dhcp = false;
            unsigned owner = 0;
            if (ethernet.type == 0x0800 && (groups > 1 || link.dhcp_enabled)) {
                internet::IPv4 ip;
                if (internet::ipv4(ethernet.payload, ip) != internet::Decode::okay) {
                    ++w.frame_drops;
                    return;
                }
                if (ip.more_fragments || ip.fragment_offset) {
                    // Mix all fragments identically; transport ports are absent
                    // from non-initial fragments and must never enter this key.
                    uint32_t hash = r.fragment_seed_ ^ ip.source;
                    hash = (hash ^ ip.destination) * 0x9e3779b1u;
                    hash = (hash ^ (uint32_t(ip.identification) << 8) ^ ip.protocol) * 0x85ebca6bu;
                    owner = (hash ^ (hash >> 16)) % groups;
                } else if (ip.protocol == 6 && groups > 1) {
                    tcp::Segment segment;
                    if (tcp::decode(ip, segment) != internet::Decode::okay) {
                        ++w.frame_drops;
                        return;
                    }
                    const tcp::Tuple tuple{ip.destination, ip.source, segment.header.destination,
                                           segment.header.source};
                    tcp::Binding binding;
                    owner = r.tcp_directory_.lookup(tuple, binding) && !binding.listener
                                ? binding.owner
                                : r.tcp_directory_.flow_owner(tuple, r.layout_.count());
                    owner %= groups;
                } else if (ip.protocol == 17) {
                    Datagram datagram;
                    Binding binding;
                    if (!udp::decode(ip, datagram)) {
                        ++w.frame_drops;
                        return;
                    }
                    dhcp = link.dhcp_enabled && datagram.source == dhcp4::server_port &&
                           datagram.destination == dhcp4::client_port;
                    if (!dhcp && r.bindings_.lookup(1, ip.destination, datagram.destination,
                                                    ip.source, datagram.source, binding))
                        owner = binding.owner % groups;
                } else if (ip.protocol == 1 && ip.payload.size >= 8) {
                    broadcast = ip.payload.data[0] == 3 || ip.payload.data[0] == 11 ||
                                ip.payload.data[0] == 12;
                }
            }
            const unsigned first = broadcast ? 0 : owner, end = broadcast ? groups : owner + 1;
            for (unsigned to = first; to < end; ++to) {
                const bool passive = ethernet.type == 0x0806 && to != 0;
                if (to == w.index) {
                    if (dhcp || ethernet.type == 0x0806)
                        link.receive_control(bytes, dhcp);
                    if (!dhcp)
                        link.internet->receive(bytes, passive);
                    continue;
                }
                auto pin = w.pool.create(bytes.data, bytes.size);
                if (!pin) {
                    ++w.frame_drops;
                    continue;
                }
                FrameInput frame{link.interface, passive, false, static_cast<Pool::Pin&&>(pin),
                                 dhcp};
                if (r.push(r.frames_[w.index][to], frame, to))
                    ++w.frame_handoffs;
                else
                    ++w.frame_drops;
            }
        }

        static void reassembled_error(void* context, internet::Bytes bytes) {
            auto& link = *static_cast<Link*>(context);
            auto& w = *link.worker;
            for (unsigned to = 0; to < w.runtime.groups_[link.interface]; ++to) {
                if (to == w.index)
                    continue; // Reassembly owner already delivered it.
                auto pin = w.pool.create(bytes.data, bytes.size);
                if (!pin) {
                    ++w.frame_drops;
                    continue;
                }
                FrameInput frame{link.interface, false, true, static_cast<Pool::Pin&&>(pin)};
                if (w.runtime.push(w.runtime.frames_[w.index][to], frame, to))
                    ++w.frame_handoffs;
                else
                    ++w.frame_drops;
            }
        }

        void publish(socket::Message& m) {
            if (!m.state_sequence || resolver.observe(m))
                return;
            profile::Stamp start{};
            if (profile::active)
                start = profile::stamp();
            const auto result = control(socket::Control::readiness, &m);
            if (profile::active) {
                ++profile_local.values[profile::readiness_calls];
                profile::elapsed(profile_local, profile::readiness_ticks, start, profile::stamp());
            }
            if (result < 0 && errno != ENOENT)
                fatal();
        }

        void socket_request(socket::Message& m, bool direct_request = false,
                            const uint8_t* window = nullptr, internet::Bytes bulk_send = {},
                            const uint8_t** bulk_receive = nullptr) {
            if (m.request.operation == socket::Operation::connect &&
                m.request.argument[1] == TU_ROLE_DOH) {
                if (!runtime.resolver_policy_.permits_https(m)) {
                    const auto& r = m.request;
                    m.reply = {socket::version,
                               r.operation,
                               socket::Outcome::rejected_no_effect,
                               r.request,
                               r.endpoint,
                               r.incarnation,
                               r.cookie,
                               EACCES,
                               0,
                               0,
                               0};
                    m.state_sequence = m.state_endpoint = m.readiness = 0;
                    return;
                }
                m.request.argument[1] = 0;
            }
            const bool listener =
                streams.is_listener(m.request.endpoint) || streams6.is_listener(m.request.endpoint);
            if ((m.request.operation == socket::Operation::create &&
                 socket::resolver_endpoint(m.request.argument[0])) ||
                resolver.contains(m.request.endpoint))
                resolver.request(m, nic::Client::now());
            else if ((m.request.operation == socket::Operation::create &&
                      m.request.argument[0] == 1) ||
                     streams.contains(m.request.endpoint))
                streams.request(m, nic::Client::now(), false, direct_request, window);
            else if ((m.request.operation == socket::Operation::create &&
                      m.request.argument[0] == 5) ||
                     streams6.contains(m.request.endpoint))
                streams6.request(m, nic::Client::now(), false, direct_request, window);
            else if ((m.request.operation == socket::Operation::create &&
                      m.request.argument[0] == 6) ||
                     server6.contains(m.request.endpoint))
                server6.request(m, false, bulk_send, bulk_receive);
            else
                server.request(m, false, bulk_send, bulk_receive);
            // Accept commit and close change tickets on remote flow owners.
            // Publish only after the ledger mutation, never before scanning it.
            if (listener)
                runtime.notify_all();
        }

        // Run at a configuration barrier or after all owners have joined.
        // A datagram waiting for an IPv4 ID, or a partially sent TCP train,
        // still pins the source owner's pool even when every lane is empty.
        void discard_handoffs() {
            discard_backlog();
            for (unsigned from = 0; from < runtime.worker_count_; ++from) {
                for (unsigned lane = 0; lane < output_lanes; ++lane) {
                    pending[from].head[lane].packet.reset();
                    Output out;
                    while (runtime.output_[lane][from][index].pop(out))
                        out.packet.reset();
                }
                incoming_tcp[from].packet.reset();
                Delivery<Pool> input;
                while (runtime.input_[from][index].pop(input))
                    input.payload.reset();
                udp::Delivery<Pool, IPv6Family> input6;
                while (runtime.input6_[from][index].pop(input6))
                    input6.payload.reset();
                TcpInput tcp;
                while (runtime.tcp_input_[from][index].pop(tcp))
                    tcp.packet.reset();
                FrameInput frame;
                while (runtime.frames_[from][index].pop(frame))
                    frame.packet.reset();
                Error error;
                while (runtime.errors_[from][index].pop(error)) {
                }
            }
        }

        // Administrative work never runs under packet-path locks. Each owner
        // acknowledges a phase only after all ordinary callbacks have returned.
        void configuration_boundary() {
            for (;;) {
                const auto stamp = __atomic_load_n(&runtime.configuration_phase_, __ATOMIC_ACQUIRE);
                const auto phase = stamp & 3;
                if (!phase)
                    return;
                if (__atomic_load_n(&runtime.configuration_ack_[index], __ATOMIC_RELAXED) !=
                    stamp) {
                    if (phase == 2) {
                        for (auto& link : links)
                            if (link.internet) {
                                link.internet->discard_output();
                                if (link.ipv6)
                                    link.ipv6->discard_output();
                            }
                        discard_handoffs();
                        bool retired = true;
                        for (auto& link : links)
                            if (link.transport) {
                                if (!link.transport->quiesce())
                                    fatal();
                                retired &= link.transport->idle_tx();
                            }
                        if (!retired) {
                            const timespec delay{0, 1000000};
                            nanosleep(&delay, nullptr);
                            continue;
                        }
                    } else if (phase == 3) {
                        const auto& next = runtime.configuration_.routes;
                        if (runtime.lease_withdrawal_) {
                            auto local = [&](uint32_t address) {
                                internet::SelectedRoute current, selected;
                                return (address >> 24) == 127
                                           ? runtime.configuration_.loopback
                                           : routes.local(1, address, 0, current) &&
                                                 next.local(1, address, 0, selected,
                                                            &current.attachment);
                            };
                            server.withdraw(local, [&](socket::Message& m) { publish(m); });
                            streams.withdraw(local, [&](socket::Message& m) { publish(m); });
                        }
                        for (const auto& record : runtime.configuration_.records) {
                            if (record.kind == TU_NET_ADDRESS && record.interface_id > 1 &&
                                !ids.admit(1, record.address))
                                fatal();
                        }
                        ids.quiescent(nic::Client::now());
                        routes = runtime.configuration_.routes;
                        resolver.route_changed();
                        loopback = runtime.configuration_.loopback;
                        for (auto& link : links)
                            if (link.internet) {
                                link.internet->reconfigure(
                                    runtime.configuration_.primary(link.interface), routes);
                                const bool enabled =
                                    management::dhcp_enabled(runtime.configured_, link.interface);
                                link.dhcp_enabled = enabled;
                                if (!index &&
                                    link.dhcp_epoch != runtime.dhcp_epochs_[link.interface]) {
                                    link.dhcp_epoch = runtime.dhcp_epochs_[link.interface];
                                    const auto* record =
                                        runtime.configured_.link(link.interface + 2);
                                    internet::Mac mac;
                                    memcpy(mac.bytes, record->mac, sizeof(mac.bytes));
                                    link.dhcp.configure(enabled, mac, nic::Client::now(),
                                                        enabled ? random() : 0);
                                }
                                if (link.ipv6 && !index) {
                                    const auto* record =
                                        runtime.configured_.link(link.interface + 2);
                                    link.ipv6->set_enabled(record->flags & TUNIX_NET_UP,
                                                           nic::Client::now());
                                }
                            }
                    }
                    __atomic_store_n(&runtime.configuration_ack_[index], stamp, __ATOMIC_RELEASE);
                }
                const timespec delay{0, 1000000};
                nanosleep(&delay, nullptr);
            }
        }

        /// Publish interval sums so readers can calibrate over many samples.
        void record_wait_cost(const tunix::service::WaitObservation& o, bool kernel_call) {
            auto& v = profile_local.values;
            v[profile::wait_kernel_samples] += o.kernel.samples;
            v[profile::wait_setup_ns] += o.kernel.setup_ns;
            v[profile::wait_retirement_ns] += o.kernel.retirement_ns;
            v[profile::wait_kernel_clock_ns] += o.kernel.clock_ns;
            v[profile::wait_changed_scan] += o.changed_at_scan;
            v[profile::wait_briefs] += o.brief;
            v[profile::wait_changed_after_brief] += o.changed_after_brief;
            if (o.calibration && o.entry >= o.calibration && o.scanned >= o.entry &&
                o.monitored >= o.scanned && o.finished >= o.monitored &&
                (!kernel_call ||
                 (o.armed >= o.monitored && o.returned >= o.armed && o.finished >= o.returned))) {
                ++v[profile::wait_phase_samples];
                v[profile::wait_phase_clock_ns] += o.entry - o.calibration;
                v[profile::wait_scan_ns] += o.scanned - o.entry;
                v[profile::wait_brief_ns] += o.monitored - o.scanned;
                v[profile::wait_rescan_arm_ns] +=
                    (kernel_call ? o.armed : o.finished) - o.monitored;
                if (kernel_call) {
                    ++v[profile::wait_syscall_samples];
                    v[profile::wait_syscall_ns] += o.returned - o.armed;
                    v[profile::wait_disarm_ns] += o.finished - o.returned;
                }
            }
        }

        /// One owner-confined callback; no queue pop loses a retained packet.
        bool cross_step(unsigned kind, unsigned from, PendingOutput* pending, uint64_t batch_now) {
            switch (kind) {
            case InputLane::udp_input: {
                const bool first6 = input6_turn[from];
                input6_turn[from] = !first6;
                udp::Delivery<Pool, IPv6Family> six;
                auto deliver6 = [&] {
                    socket::Message message;
                    server6.input(six, message);
                    publish(message);
                };
                if (first6 && runtime.input6_[from][index].pop(six)) {
                    deliver6();
                    return true;
                }
                Delivery<Pool> input;
                if (!runtime.input_[from][index].pop(input)) {
                    if (!first6 && runtime.input6_[from][index].pop(six)) {
                        deliver6();
                        return true;
                    }
                    return false;
                }
                socket::Message message;
                server.input(input, message);
                publish(message);

                return true;
            }
            case InputLane::tcp_input: {
                auto& stream = incoming_tcp[from];
                if (!stream.packet) {
                    if (!runtime.tcp_input_[from][index].pop(stream))
                        return false;
                    auto* producer = runtime.workers_[from];
                    if (__atomic_exchange_n(&producer->awaiting_space[index], false,
                                            __ATOMIC_ACQ_REL))
                        hint(from);
                }
                // The producer verified the checksum on its private snapshot.
                // The pin preserves those exact bytes across owner migration.
                profile::Stamp begin{};
                const bool timed = profile::active && from != index;
                profile::CpuSample sample(profile::peer_consume_samples, timed);
                if (timed)
                    begin = profile::stamp();
                tcp::Segment segment;
                const unsigned start = stream.next ? stream.ends[stream.next - 1] : 0;
                const unsigned length = stream.ends[stream.next++] - start;
                if (tcp::decode_segment({stream.packet.data() + start, length}, segment) !=
                    internet::Decode::okay)
                    fatal();
                if (stream.ipv6)
                    streams6.input(stream.endpoint, stream.tuple6, segment, batch_now);
                else
                    streams.input(stream.endpoint, stream.tuple, segment, batch_now);
                const unsigned origin = runtime.layout_.owner(stream.endpoint);
                if (origin != index && origin < runtime.layout_.count())
                    runtime.workers_[origin]->notify();
                if (stream.next == stream.count)
                    stream.packet.reset();
                if (timed)
                    profile::elapsed(profile_local, profile::tcp_peer_consume_ticks, begin,
                                     profile::stamp());

                return true;
            }
            case InputLane::input_error: {
                Error error;
                if (!runtime.errors_[from][index].pop(error))
                    return false;
                socket::Message message;
                if (error.ipv6) {
                    if (error.protocol == 6)
                        streams6.error(error.endpoint,
                                       {error.source6, error.peer6, error.local_port, error.port},
                                       error.sequence, error.code, error.mtu);
                    else {
                        server6.error(error.endpoint, error.code, message, error.peer6, error.port);
                        publish(message);
                    }
                    return true;
                }
                if (error.protocol == 6)
                    streams.error(error.endpoint,
                                  {error.source, error.peer, error.local_port, error.port},
                                  error.sequence, error.code, error.mtu);
                else {
                    server.error(error.endpoint, error.code, message, error.peer, error.port);
                    publish(message);
                }

                return true;
            }
            case InputLane::input_frame: {
                FrameInput frame;
                if (!runtime.frames_[from][index].pop(frame))
                    return false;
                if (frame.interface >= runtime.count_ || !links[frame.interface].internet)
                    fatal();
                const network::internet::Bytes bytes{frame.packet.data(), frame.packet.size()};
                if (frame.datagram && frame.ipv6) {
                    links[frame.interface].ipv6->receive_reassembled_error(bytes,
                                                                           nic::Client::now());
                    frame.packet.reset();
                    return true;
                }
                if (bytes.size >= 14 && network::internet::read16(bytes.data + 12) == 0x86dd) {
                    links[frame.interface].receive6(bytes);
                    frame.packet.reset();
                    return true;
                }
                auto* internet = links[frame.interface].internet;
                internet->tick(nic::Client::now());
                if (frame.datagram)
                    internet->receive_reassembled_error(bytes);
                else {
                    links[frame.interface].receive_control(bytes, frame.dhcp);
                    if (!frame.dhcp)
                        internet->receive(bytes, frame.passive);
                }
                frame.packet.reset();

                return true;
            }
            default: {
                // cross_schedule visits each input and output lane once per round.
                const unsigned lane = kind - input_lanes;
                auto& out = pending[from].head[lane];
                bool work = false;
                if (!out.packet && runtime.output_[lane][from][index].pop(out)) {
                    if (lane == OutputLane::stream && from != index && profile::active)
                        ++profile::active->values[profile::tcp_peer_credit_hints];
                    hint(from);
                    work = true;
                }
                if (out.packet && out.ipv6) {
                    const auto now = nic::Client::now();
                    if (local(out.destination6)) {
                        ipv6::Packet packet;
                        packet.source = out.source6.address;
                        packet.destination = out.destination6.address;
                        packet.next = out.protocol;
                        packet.payload = {out.packet.data(), out.packet.size()};
                        input6(out.interface, packet, now);
                    } else if (out.interface < runtime.count_ && links[out.interface].ipv6) {
                        const auto result = links[out.interface].ipv6->send(
                            out.source6.address, out.destination6.address, out.protocol,
                            {out.packet.data(), out.packet.size()}, now);
                        if (result == EAGAIN || result == ENOBUFS)
                            return work;
                        if (result) {
                            // Submission already belongs to the socket engine;
                            // dropping a local error would strand retransmission
                            // at its old MSS after an MTU reduction.
                            auto& link = links[out.interface];
                            link.path_error(out.source6.address, out.destination6.address,
                                            out.protocol, {out.packet.data(), out.packet.size()},
                                            result == EMSGSIZE ? link.ipv6->engine().path_mtu(
                                                                     out.destination6.address, now)
                                                               : 0,
                                            result);
                        }
                    }
                    out.packet.reset();
                    return true;
                }
                if (!out.packet)
                    return work;
                internet::Bytes bytes{out.packet.data(), out.packet.size()};
                uint8_t segment[1500];
                unsigned consumed = 0;
                if (out.train_mss) {
                    auto& link = links[out.interface];
                    const unsigned header = (bytes.data[12] >> 4) * 4;
                    unsigned slot;
                    if (!out.train_offset) {
                        if (auto* frame = link.transport->train_buffer(slot)) {
                            memcpy(frame + 34, bytes.data, bytes.size);
                            if (submit_train(link, slot, frame, out.source, out.destination,
                                             bytes.size, header, out.train_mss)) {
                                out.packet.reset();
                                return true;
                            }
                        } else if (link.client.tso && !local(out.destination)) {
                            // A live lease returns via CQ. Keep the train in
                            // order while the interface owner pumps its queues.
                            return work;
                        }
                    }
                    // A route/neighbor/MTU may change after the handoff. Feed
                    // complete wire segments through ordinary IP admission and
                    // advance the immutable prefix only after it is accepted.
                    const unsigned remaining = bytes.size - header - out.train_offset;
                    consumed = remaining < out.train_mss ? remaining : out.train_mss;
                    memcpy(segment, bytes.data, header);
                    memcpy(segment + header, bytes.data + header + out.train_offset, consumed);
                    internet::write32(segment + 4,
                                      internet::read32(bytes.data + 4) + out.train_offset);
                    if (consumed < remaining)
                        segment[13] &= ~tcp::push;
                    bytes = {segment, header + consumed};
                    internet::write16(segment + 16,
                                      tcp::checksum(out.source, out.destination, bytes));
                }
                auto finish_segment = [&] {
                    if (out.train_mss) {
                        out.train_offset += consumed;
                        const unsigned header = (out.packet.data()[12] >> 4) * 4;
                        if (out.train_offset < out.packet.size() - header)
                            return;
                    }
                    out.packet.reset();
                };
                if (out.packet && local(out.destination)) {
                    internet::IPv4 packet{};
                    packet.source = out.source;
                    packet.destination = out.destination;
                    packet.protocol = out.protocol;
                    packet.payload = {bytes.data, bytes.size};
                    if (packet.protocol == 6)
                        tcp_input(this, packet);
                    else if (!Worker::input(this, packet) && packet.payload.size >= 8) {
                        Binding binding;
                        const auto source_port = internet::read16(packet.payload.data);
                        const auto destination_port = internet::read16(packet.payload.data + 2);
                        if (runtime.bindings_.lookup(1, packet.source, source_port,
                                                     packet.destination, destination_port,
                                                     binding)) {
                            Error error{binding.endpoint, ECONNREFUSED, packet.destination,
                                        destination_port};
                            (void)runtime.push(runtime.errors_[index][binding.owner], error,
                                               binding.owner);
                        }
                    }
                    finish_segment();
                    return true;
                }
                if (out.packet) {
                    if (out.interface >= runtime.count_ || !links[out.interface].internet)
                        fatal();
                    auto* internet = links[out.interface].internet;
                    // A descheduled owner may have an old timer snapshot.
                    // Age prior work before assigning a new packet deadline.
                    internet->tick(nic::Client::now());
                    const auto result =
                        internet->send(out.destination, out.protocol, {bytes.data, bytes.size},
                                       out.protocol == 6 || out.atomic, {}, out.source);
                    if (result != internet::Owner::Send::full) {
                        if (result != internet::Owner::Send::accepted) {
                            if (result != internet::Owner::Send::too_large)
                                fatal();
                            tcp::Binding binding;
                            const tcp::Tuple tuple{out.source, out.destination,
                                                   internet::read16(bytes.data),
                                                   internet::read16(bytes.data + 2)};
                            if (out.protocol == 6 &&
                                runtime.tcp_directory_.lookup(tuple, binding)) {
                                Error notification{binding.endpoint,
                                                   EMSGSIZE,
                                                   tuple.peer,
                                                   tuple.peer_port,
                                                   tuple.local,
                                                   internet::read32(bytes.data + 4),
                                                   tuple.local_port,
                                                   internet->mtu(tuple.peer, tuple.local),
                                                   6};
                                (void)runtime.push(runtime.errors_[index][binding.owner],
                                                   notification, binding.owner);
                            } else if (out.protocol == 17) {
                                Binding datagram;
                                if (runtime.bindings_.lookup(1, tuple.local, tuple.local_port,
                                                             tuple.peer, tuple.peer_port,
                                                             datagram)) {
                                    Error notification{datagram.endpoint, EMSGSIZE,    tuple.peer,
                                                       tuple.peer_port,   tuple.local, 0,
                                                       tuple.local_port};
                                    (void)runtime.push(runtime.errors_[index][datagram.owner],
                                                       notification, datagram.owner);
                                }
                            }
                        }
                        finish_segment();
                        work = true;
                    }
                }

                return work;
            }
            }
        }

        void run() {
            unsigned cpu;
#if TUNIX_NETWORK_BENCHMARK
            // Logical socket ownership is independent of CPU identity. Only
            // controlled benchmarks narrow affinity; normal workers migrate.
            if (!service_benchmark::pin_worker(index, cpu))
                fatal();
            const char* placement = "placement verified";
#else
            // Snapshot for startup diagnostics; subsequent migration is normal.
            unsigned low, high;
            asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(cpu) : : "memory");
            const char* placement = "scheduler-managed";
#endif
            dprintf(2, "network-srv: worker=%u cpu=%u socket-owners=%u NICs=%u %s\n", index, cpu,
                    runtime.layout_.count(), runtime.count_, placement);
            unsigned notifications = 0;
            for (unsigned device = 0; device < runtime.count_; ++device) {
                if (index >= runtime.groups_[device])
                    continue;
                auto& link = links[device];
                link.worker = this;
                link.interface = device;
                // Reserve one wait word for cross-owner work. Further interfaces
                // use their existing copied readiness hints on the control FD.
                const bool shared =
                    TUNIX_NIC_SHARED_EVENTS && notifications < TUNIX_EVENT_VECTOR_MAX_WORDS - 1;
                if (!link.client.open(6 + device, nullptr, 0, index, 0, true, shared))
                    fatal();
                if (link.client.notification().active())
                    wait_peers[notifications++] = &link.client.notification();
                __atomic_store_n(&runtime.tso_[device].tso[index], link.client.tso,
                                 __ATOMIC_RELEASE);
                const auto interface = runtime.configuration_.primary(device);
                internet::Mac mac;
                for (unsigned i = 0; i < 6; ++i)
                    mac.bytes[i] = uint8_t(link.client.mac >> (8 * i));
                link.internet = allocate<internet::Owner>(
                    interface, mac, routes, runtime.ipv4_fragment_budget_, runtime.quote_budget_,
                    runtime.arp_settings_, runtime.ipv4_tx_queue_len_);
                link.transport = allocate<internet::Transport>(link.client);
                if (!link.internet || !link.transport ||
                    !link.internet->partition_ids(index, runtime.groups_[device]) ||
                    !link.transport->start())
                    fatal();
                link.internet->seed_ipv4_indexes(random());
                {
                    link.ipv6 = allocate<ipv6::Controller<Link>>(
                        link, runtime.ipv6_fragment_budget_, runtime.quote_budget_, !index,
                        runtime.slaac_limit_, runtime.ipv6_egress_);
                    if (!link.ipv6)
                        fatal();
                    internet::Mac first;
                    for (unsigned n = 0; n < 6; ++n)
                        first.bytes[n] = uint8_t(runtime.macs_[0] >> (8 * n));
                    link.ipv6->initialize(mac, device + 2, autoconf::dhcp6::Duid::ethernet(first),
                                          nic::Client::now());
                    if (!link.ipv6->engine().partition_ids(index, runtime.groups_[device]))
                        fatal();
                    const auto* record = runtime.configured_.link(device + 2);
                    if (!index)
                        link.ipv6->set_enabled(record && (record->flags & TUNIX_NET_UP),
                                               nic::Client::now());
                    link.changed();
                }
                link.internet->id_history(ids);
                link.internet->udp_input(this, input);
                link.internet->tcp_input(this, tcp_input);
                link.transport->receiver(&link, receive_frame);
                link.internet->reassembled_errors(&link, reassembled_error);
            }
            __atomic_store_n(&ready, true, __ATOMIC_RELEASE);

            uint64_t waits = 0, timed = 0;
            unsigned control_turn = 0;
#if TUNIX_NETWORK_BENCHMARK
            uint64_t timer_late = 0, timer_late_max = 0, timer_late_ns = 0;
#endif
            for (;;) {
                // Capture before ALL work predicates, including administrative
                // phases. Capturing after a phase check can absorb its wake and
                // park an idle owner while the manager waits for its phase ACK.
                for (unsigned i = 0; i < notifications; ++i)
                    wait_peers[i]->capture();
                if (event.prepare_scan())
                    fatal();
                const auto fence = __atomic_load_n(&runtime.recovery_fence_, __ATOMIC_ACQUIRE);
                if (fence && !recovery_fenced) {
                    if (!ids.recovery_fenced(fence))
                        fatal();
                    recovery_fenced = true;
                }
                configuration_boundary();
                refresh6();
                receive_pool.collect();
                // These cache operations cannot allocate or wait. Growth/fresh
                // handshakes take only backing already prefaulted by refiller.
                const auto cache_target = runtime.receive_cache_target();
                if (receive_pool.cached() < cache_target / 2)
                    receive_pool.request(cache_target - receive_pool.cached());
                const auto target = __atomic_load_n(&runtime.receive_window_, __ATOMIC_ACQUIRE);
                if (!streams.receive_policy(
                        {target < 65535 ? target : 65535,
                         __atomic_load_n(&runtime.receive_max_, __ATOMIC_ACQUIRE), target,
                         __atomic_load_n(&runtime.receive_auto_, __ATOMIC_ACQUIRE)}))
                    fatal();
                if (!streams6.receive_policy(
                        {target < 65535 ? target : 65535,
                         __atomic_load_n(&runtime.receive_max_, __ATOMIC_ACQUIRE), target,
                         __atomic_load_n(&runtime.receive_auto_, __ATOMIC_ACQUIRE)}))
                    fatal();
                const auto delay = __atomic_load_n(&runtime.ack_delay_us_, __ATOMIC_ACQUIRE);
                const auto windows = __atomic_load_n(&runtime.coalesce_windows_, __ATOMIC_ACQUIRE);
                if (delay != ack_delay_applied || windows != windows_applied) {
                    streams.ack_policy(uint64_t(delay) * 1000, windows, nic::Client::now());
                    streams6.ack_policy(uint64_t(delay) * 1000, windows, nic::Client::now());
                    ack_delay_applied = delay;
                    windows_applied = windows;
                }
                profile::Turn measurement(
                    __atomic_load_n(&runtime.profile_enabled_, __ATOMIC_ACQUIRE), profile_local,
                    profile_published);
#if TUNIX_NETWORK_BENCHMARK
                // Earliest real protocol deadline at turn entry. Zero means
                // immediate local work, not a timer, and is excluded.
                auto due = streams.next_deadline();
                if (streams6.next_deadline() < due)
                    due = streams6.next_deadline();
                for (const auto& link : links)
                    if (link.internet) {
                        const auto next = link.internet->next_deadline();
                        if (next && next < due)
                            due = next;
                    }
                const auto tick = nic::Client::now();
                if (due && due != UINT64_MAX && tick > due) {
                    const auto late = tick - due;
                    ++timer_late;
                    timer_late_ns += late;
                    if (late > timer_late_max)
                        timer_late_max = late;
                }
#endif
                const auto worker_batch = __atomic_load_n(&runtime.worker_batch_, __ATOMIC_ACQUIRE);
                for (auto& link : links)
                    if (link.internet)
                        link.transport->begin_batch();
                bool work = retry_tcp();
                socket::Message* command = nullptr;
                for (unsigned budget = 0;
                     budget < worker_batch && runtime.commands_[index].pop(command); ++budget) {
                    configuration::Buffer<uint8_t> datagram;
                    const uint8_t* bulk_receive = nullptr;
                    auto run = [&](socket::Message& m) {
                        socket_request(m);
                        publish(m);
                    };
                    const auto& r = command->request;
                    const bool large = r.payload_bytes > socket::maximum_payload;
                    if (large && (r.operation != socket::Operation::send ||
                                  r.payload_bytes > socket::maximum_datagram_record))
                        fatal();
                    const bool funding_failed = large && !datagram.reserve(r.payload_bytes);
                    if (large && !funding_failed &&
                        control(socket::Control::fetch_datagram, command,
                                uintptr_t(datagram.entries)) < 0)
                        fatal();
                    if (r.operation == socket::Operation::detach_direct) {
                        streams.detach_window(r.endpoint, r.cookie, r.argument[0]);
                        streams6.detach_window(r.endpoint, r.cookie, r.argument[0]);
                    }
                    if (funding_failed) {
                        command->reply = {socket::version,
                                          r.operation,
                                          socket::Outcome::completed,
                                          r.request,
                                          r.endpoint,
                                          r.incarnation,
                                          r.cookie,
                                          ENOMEM,
                                          0,
                                          0,
                                          0};
                        command->readiness = command->state_endpoint = command->state_sequence = 0;
                    } else if (r.operation == socket::Operation::attach_receive_window) {
                        receive::Attachment a{};
                        if (r.payload_bytes == sizeof(a))
                            memcpy(&a, command->data, sizeof(a));
                        const bool attached = r.payload_bytes == sizeof(a) &&
                                              (streams.attach_window(r.endpoint, r.cookie, a) ||
                                               streams6.attach_window(r.endpoint, r.cookie, a));
                        command->reply = {socket::version,
                                          r.operation,
                                          socket::Outcome::completed,
                                          r.request,
                                          r.endpoint,
                                          r.incarnation,
                                          r.cookie,
                                          attached ? 0u : unsigned(EBUSY),
                                          0,
                                          0,
                                          0};
                    } else if (!direct.control(*command, run))
                        socket_request(*command, false, nullptr,
                                       {datagram.entries, large ? r.payload_bytes : 0},
                                       &bulk_receive);
                    if (control(socket::Control::reply, command, uintptr_t(bulk_receive)) < 0)
                        fatal();
                    dispose(command);
                    runtime.notify_dispatcher();
                    work = true;
                }
                const auto cross_start = nic::Client::now();
                auto batch_now = cross_start;
                const auto cross_ns =
                    uint64_t(runtime.work_settings_.load(runtime::WorkSettings::cross_us)) * 1000;
                batching_hints = true;
                const bool consume_batch =
                    runtime.work_settings_.load(runtime::WorkSettings::tcp_consume_batch);
                const auto cross = cross_schedule.run(
                    runtime.worker_count_ * cross_lanes,
                    runtime.work_settings_.load(runtime::WorkSettings::cross_items),
                    runtime.work_settings_.load(runtime::WorkSettings::timer_items),
                    [&](unsigned lane, unsigned budget) {
                        const unsigned kind = lane % cross_lanes, from = lane / cross_lanes;
                        unsigned used = 0;
                        do {
                            if (!cross_step(kind, from, pending.begin(), batch_now))
                                break;
                            ++used;
                        } while (consume_batch && used < budget && kind == InputLane::tcp_input &&
                                 incoming_tcp[from].packet);
                        return used;
                    },
                    [&] {
                        flush_hints();
                        const auto now = batch_now = nic::Client::now();
                        streams.tick(now, [&](socket::Message& m) { publish(m); });
                        streams6.tick(now, [&](socket::Message& m) { publish(m); });
                        for (auto& link : links)
                            if (link.internet)
                                link.internet->tick(now);
                        return now >= cross_start && now - cross_start >= cross_ns;
                    });
                batching_hints = false;
                flush_hints();
                work |= cross.items != 0 || cross.limited;
                measurement.phase(profile::transport_ticks);
                for (auto& link : links) {
                    if (!link.internet)
                        continue;
                    auto* internet = link.internet;
                    auto* transport = link.transport;
                    auto& client = link.client;
                    transport->credits(__atomic_load_n(&runtime.rx_credits_, __ATOMIC_ACQUIRE),
                                       __atomic_load_n(&runtime.tx_credits_, __ATOMIC_ACQUIRE));
                    batching_hints = true;
                    receiving_batch = true;
                    ingress_now = nic::Client::now();
                    if (!transport->pump(*internet, ingress_now, &work))
                        fatal();
                    flush_tcp();
                    batching_hints = false;
                    flush_hints();
                    receiving_batch = false;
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
                    for (unsigned budget = 0;
                         !client.notification().active() &&
                         budget < runtime.work_settings_.load(runtime::WorkSettings::hint_batch);
                         ++budget) {
                        char hint[2];
                        const auto got = recv(client.fd, hint, sizeof(hint), MSG_DONTWAIT);
                        if (got < 0 && errno == EAGAIN)
                            break;
                        if (got < 0 && errno == EINTR)
                            continue; // Stop/resume interrupts waits, not the queue contract.
                        if (got != 1 || hint[0])
                            fatal();
                        if (profile::active)
                            ++profile_local.values[profile::hints];
                        work = true; // Rescan CQs after draining the readiness edge.
                    }
                }
                measurement.phase(profile::direct_ticks);
                // Atomic DF traffic allocates no fragment IDs. Already fenced
                // histories also need neither a new timestamp nor an egress scan.
                if (ids.needs_quiescence()) {
                    bool all_egress_retired = true;
                    for (auto& link : links)
                        if (link.internet)
                            all_egress_retired &= link.transport->idle_tx() &&
                                                  !link.internet->output() &&
                                                  !link.internet->pending_count();
                    if (all_egress_retired)
                        ids.quiescent(nic::Client::now());
                }
                auto run = [&](socket::Message& m, const uint8_t* window = nullptr) {
                    socket_request(m, true, window);
                };
                bool wake_waiters = false;
                if (direct.poll([] { return nic::Client::now(); }, run,
                                [&](socket::Message& m) { publish(m); },
                                runtime.work_settings_.load(runtime::WorkSettings::direct_batch),
                                &wake_waiters))
                    work = true;
                if (wake_waiters) {
                    profile::Stamp start{};
                    if (profile::active)
                        start = profile::stamp();
                    if (control(socket::Control::direct_complete) < 0)
                        fatal();
                    if (profile::active) {
                        ++profile_local.values[profile::direct_wakes];
                        profile::elapsed(profile_local, profile::direct_wake_ticks, start,
                                         profile::stamp());
                    }
                }
                measurement.phase(profile::maintenance_ticks);
                const auto maintenance_now = nic::Client::now();
                if (!index) {
                    if (maintenance_now >= runtime.dns6_retry_)
                        runtime.publish_learned6();
                    LeaseCompletion completion;
                    while (runtime.lease_completions_.pop(completion)) {
                        auto& link = links[completion.device];
                        if (completion.epoch == link.dhcp_epoch && link.dhcp_enabled &&
                            !link.dhcp.complete(completion.accepted, maintenance_now))
                            fatal();
                    }
                    for (auto& link : links)
                        if (link.dhcp_enabled && link.dhcp.deadline() != dhcp4::never)
                            link.dhcp.tick(link, maintenance_now);
                }
                if (__atomic_load_n(&runtime.stop_, __ATOMIC_ACQUIRE))
                    resolver.shutdown(maintenance_now);
                // Idle protocol modules add no clock reads or ledger scans to
                // ordinary packet traffic. New admission refreshes cold policy.
                if (!resolver.drained())
                    work |= resolver.turn(maintenance_now, [&](socket::Message& m) { publish(m); });
                pool.collect();
                server.refresh([&](socket::Message& m) { publish(m); });
                server6.refresh([&](socket::Message& m) { publish(m); });
                streams6.tick(maintenance_now, [&](socket::Message& m) { publish(m); });
                for (auto& link : links)
                    if (link.ipv6)
                        link.ipv6->tick(maintenance_now);
                streams.tick(maintenance_now, [&](socket::Message& m) { publish(m); });
                // Both protocol families must see the refill before cached surplus is retired.
                if (receive_pool.cached() > 65 ||
                    (runtime.receive_budget_.charged() > runtime.receive_budget_.limit() &&
                     receive_pool.cached() > cache_target))
                    receive_pool.trim(cache_target);
                // An idle owner observes closure in its combined wait. Under
                // sustained traffic, bound lifetime checks too: one busy NIC
                // must not hide another NIC's dead control connection forever.
                if (++control_turn == 64) {
                    control_turn = 0;
                    auto* control = control_descriptors.begin();
                    for (unsigned i = 0; i < runtime.count_; ++i)
                        control[i] = {links[i].internet ? links[i].client.fd : -1, POLLIN, 0};
                    const int inspected = poll(control, runtime.count_, 0);
                    if (inspected < 0 && errno != EINTR)
                        fatal();
                    if (inspected >= 0)
                        for (unsigned i = 0; i < runtime.count_; ++i)
                            if ((control[i].revents & (POLLERR | POLLHUP | POLLNVAL)) ||
                                (links[i].client.notification().active() &&
                                 (control[i].revents & POLLIN)))
                                fatal();
                }
                if (__atomic_load_n(&runtime.stop_, __ATOMIC_ACQUIRE) &&
                    runtime.commands_[index].drained() && resolver.drained())
                    break;
                if (!work) {
                    uint64_t deadline = streams.next_deadline();
                    if (streams6.next_deadline() < deadline)
                        deadline = streams6.next_deadline();
                    for (const auto& link : links)
                        if (link.ipv6 && link.ipv6->deadline() < deadline)
                            deadline = link.ipv6->deadline();
                    if (resolver.next_deadline() < deadline)
                        deadline = resolver.next_deadline();
                    if (!index && runtime.dns6_retry_ < deadline)
                        deadline = runtime.dns6_retry_;
                    for (const auto& slot : pending) {
                        const auto& out = slot.head[OutputLane::fragmentable];
                        if (out.packet) {
                            const auto retry =
                                ids.retry_deadline(1, out.source, nic::Client::now());
                            if (retry < deadline)
                                deadline = retry;
                        }
                    }
                    if (direct.next_deadline() < deadline)
                        deadline = direct.next_deadline();
                    for (const auto& link : links)
                        if (link.internet && link.internet->next_deadline() < deadline)
                            deadline = link.internet->next_deadline();
                    if (!index)
                        for (const auto& link : links)
                            if (link.dhcp_enabled && link.dhcp.deadline() < deadline)
                                deadline = link.dhcp.deadline();
                    for (const auto& link : links)
                        if (link.transport && link.transport->deadline() < deadline)
                            deadline = link.transport->deadline();
                    if (!deadline)
                        continue; // Local packet created behind this turn's scan.
                    const auto now = nic::Client::now();
                    // Expired output retries can be backpressured. Credit returns
                    // wake immediately; this bounded retry avoids a timer busy loop.
                    if (deadline <= now)
                        deadline = now + 1000000;
                    auto* descriptors = control_descriptors.begin();
                    for (unsigned i = 0; i < runtime.count_; ++i)
                        descriptors[i] = {links[i].internet ? links[i].client.fd : -1, POLLIN, 0};
                    // Add the owner's private DoH response FD only during active lookups.
                    const auto polling =
                        runtime.count_ + resolver.interest(descriptors[runtime.count_]);
                    bool ready;
                    ++waits;
                    timed += deadline != UINT64_MAX;
                    measurement.phase(profile::wait_ticks);
                    if (profile::active)
                        ++profile_local.values[profile::waits];
                    bool kernel_call = false, parked = false;
                    tunix::service::WaitObservation observation{};
                    observation.sample = profile::active && waits % 256 == 127;
                    {
                        profile::CpuSample sample(profile::worker_wait_samples,
                                                  profile::active != nullptr);
                        if (event.wait_many(wait_peers.begin(), notifications, descriptors, polling,
                                            deadline, ready, true,
                                            profile::active ? &kernel_call : nullptr,
                                            profile::active ? &parked : nullptr,
                                            profile::active ? &observation : nullptr) < 0 &&
                            errno != EINTR)
                            fatal();
                    }
                    if (profile::active)
                        record_wait_cost(observation, kernel_call);
                    if (parked)
                        ++profile_local.values[profile::kernel_parked_waits];
                    if (kernel_call)
                        ++profile_local.values[profile::kernel_wait_calls];
                    for (unsigned i = 0; i < runtime.count_; ++i)
                        if (links[i].internet && links[i].client.notification().active() &&
                            (descriptors[i].revents & POLLIN))
                            fatal(); // No unsolicited copied records in shared notification mode.
                    for (unsigned i = 0; i < runtime.count_; ++i)
                        if (descriptors[i].revents & (POLLERR | POLLHUP | POLLNVAL))
                            fatal();
                }
            }
#if TUNIX_NETWORK_BENCHMARK
            network_benchmark::counters("stack", index);
            dprintf(2, "network-bench-timers owner=%u late=%llu sum_ns=%llu max_ns=%llu\n", index,
                    (unsigned long long)timer_late, (unsigned long long)timer_late_ns,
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
                if (!link.internet)
                    continue;
                link.internet->shutdown();
                if (!link.transport->retire() || !link.client.close_clean())
                    fatal();
                dispose(link.ipv6);
                link.ipv6 = nullptr;
                dispose(link.transport);
                dispose(link.internet);
                link.transport = nullptr;
                link.internet = nullptr;
            }
        }
    };

    resolver::Policy resolver_policy_;
    Bindings<> bindings_;
    tcp::Directory<> tcp_directory_;
    udp::Bindings<16, 64, IPv6Family> bindings6_;
    tcp::Directory<16, IPv6Family> tcp_directory6_;
    pthread_mutex_t configuration6_lock_ = PTHREAD_MUTEX_INITIALIZER;
    StartupArray<ipv6::Configuration> configuration6_;
    uint64_t generation6_ = 1;
    uint64_t dns6_retry_ = UINT64_MAX; // IPv6 control owner only.
    bool families_dirty_{};
    Tokens tokens_;
    const socket::OwnerLayout layout_;
    const unsigned count_;
    bool common_ingress_{};
    unsigned worker_count_;
    StartupArray<unsigned> groups_;

    struct QueueFeatures {
        StartupArray<bool> tso;
    };

    StartupArray<QueueFeatures> tso_; // Negotiated per NIC queue and published to packet owners.
    StartupArray<internet::Attachment> attachments_;
    const uint32_t fragment_seed_ = arc4random();
    management::Configuration configuration_;
    management::Configuration configured_;
    StartupArray<dhcp4::Lease> leases_;
    StartupArray<dhcp4::Lease> proposed_leases_;
    StartupArray<autoconf::dhcp6::Lease> leases6_;
    StartupArray<uint64_t> dhcp_epochs_;
    bool lease_withdrawal_{};
    runtime::OwnerQueue<LeaseUpdate, 4> lease_updates_;
    runtime::OwnerQueue<LeaseCompletion, 4> lease_completions_;
    uint64_t configuration_generation_ = 1, recovery_fence_{};
    unsigned ack_delay_us_ = 20000;
    bool coalesce_windows_ = true;
    bool profile_enabled_{}; // Opt-in measurement; ordinary packet paths do not read TSC.
    unsigned rx_credits_ = 0, tx_credits_ = 0;
    unsigned receive_window_ = 65535, receive_max_ = tcp::default_receive_ceiling;
    bool receive_auto_ = true; // Qualified fixed-window/automatic N100 comparison.
    runtime::WorkSettings work_settings_;
    unsigned worker_batch_ = 16; // Published only at the existing owner quiescence boundary.
    uint64_t configuration_phase_{}, configuration_serial_{};
    StartupArray<uint64_t> configuration_ack_;
    StartupArray<uint64_t> macs_;
    StartupArray<runtime::OwnerQueue<socket::Message*, 32>> commands_;
    uint64_t default_handoff_bytes_{};
    ByteBudget handoff_budget_{0}; // Outlives the queue matrices using it.
    runtime::OwnerMatrix<Delivery<Pool>, 32> input_;
    runtime::OwnerMatrix<Delivery<Pool, IPv6Family>, 32> input6_;
    runtime::OwnerMatrix<TcpInput, 32> tcp_input_;
    runtime::OwnerMatrix<Output, 32> output_[output_lanes];
    runtime::OwnerMatrix<FrameInput, 32> frames_;
    runtime::OwnerMatrix<Error, 32> errors_;
    uint64_t receive_budget_default_{};
    tcp::ReceiveBudget receive_budget_{0};
    FragmentBudget ipv4_fragment_budget_, ipv6_fragment_budget_;
    // Ordinary provider memory, shared by both families and all link owners.
    uint64_t default_quote_bytes_{};
    ByteBudget quote_budget_{0};
    internet::NeighborSettings arp_settings_;
    size_t ipv4_tx_queue_len_ = internet::Frames::default_limit;
    size_t slaac_limit_ = ipv6::Configuration::default_slaac_address_limit;
    ipv6::EgressSettings ipv6_egress_;
    StartupArray<Worker*> workers_;
    pthread_t refiller_{};
    bool refiller_stop_{};
    tunix::service::CompletionNotification refiller_event_;
    pthread_t dispatcher_{};
    tunix::service::CompletionNotification dispatcher_event_;

    void notify_all() {
        for (unsigned i = 0; i < worker_count_; ++i)
            workers_[i]->notify();
    }

    static constexpr unsigned receive_reserve = 5;

    uint64_t pool_minimum() const {
        return uint64_t(worker_count_) * receive_reserve * sizeof(tcp::ReceiveChunk);
    }

    unsigned receive_cache_target() const {
        // Keep a small batch prefaulted on each owner. This is a refill
        // target, independent of the number of active or admitted sockets.
        const auto spare =
            receive_budget_.limit() / (2 * uint64_t(worker_count_) * sizeof(tcp::ReceiveChunk));
        return spare < receive_reserve ? receive_reserve : spare > 16 ? 16 : unsigned(spare);
    }

    void notify_refiller() {
        bool saturated;
        if (refiller_event_.publish(saturated))
            workers_[0]->fatal();
    }

    static void* refill(void* pointer) {
        auto& r = *static_cast<Runtime*>(pointer);
        for (;;) {
            // Capture before scanning every pool. An allocation request racing
            // this scan must change the event before the helper can park.
            if (r.refiller_event_.prepare_scan())
                r.workers_[0]->fatal();
            bool changed = false;
            for (unsigned i = 0; i < r.worker_count_; ++i)
                changed |= r.workers_[i]->receive_pool.service();
            // No wake on denied growth: exhausted budgets must not create a
            // self-sustaining owner/refiller wake loop. Reclaim wakes all owners
            // so another shard can retry funding from the shared budget.
            if (changed)
                r.notify_all();
            if (__atomic_load_n(&r.refiller_stop_, __ATOMIC_ACQUIRE))
                return nullptr;
            bool ready;
            if (r.refiller_event_.wait(nullptr, 0, UINT64_MAX, ready) < 0 && errno != EINTR)
                r.workers_[0]->fatal();
        }
    }

    void notify_dispatcher() {
        bool saturated;
        if (dispatcher_event_.publish(saturated))
            workers_[0]->fatal();
    }

    template <class Queue, class Item> bool push(Queue&& lane, Item& item, unsigned owner) {
        if (!lane.push(item))
            return false;
        workers_[owner]->notify();
        return true;
    }

    bool stop_{}, dispatcher_stop_{};

    static long control(socket::Control operation, void* m = nullptr, uint64_t scope = 0) {
        const long result = tunix_syscall6(TU_SERVICE_CONTROL, TU_SERVICE_NETWORK_SOCKET,
                                           unsigned(operation), (uintptr_t)m, scope, 0, 0);
        if (result < 0) {
            errno = -result;
            return -1;
        }
        return result;
    }

    void configuration_phase(unsigned phase) {
        if (configuration_serial_ == (UINT64_MAX >> 2))
            workers_[0]->fatal();
        const uint64_t stamp = phase ? (++configuration_serial_ << 2) | phase : 0;
        __atomic_store_n(&configuration_phase_, stamp, __ATOMIC_RELEASE);
        notify_all();
        if (!phase)
            return;
        const auto deadline = nic::Client::now() + 4000000000ull;
        for (;;) {
            bool done = true;
            for (unsigned i = 0; i < worker_count_; ++i)
                done &= __atomic_load_n(&configuration_ack_[i], __ATOMIC_ACQUIRE) == stamp;
            if (done)
                return;
            if (nic::Client::now() >= deadline)
                workers_[0]->fatal();
            const timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
        }
    }

    int publish_configuration(management::Configuration* new_base, const dhcp4::Lease* leases,
                              management::Configuration& prepared, bool withdrawal,
                              bool keep_paused = false) {
        if (configuration_generation_ == UINT64_MAX)
            return EOVERFLOW;
        const auto& base = new_base ? *new_base : configured_;
        configuration_phase(1);
        int error = 0;
        const auto preflight_now = nic::Client::now();
        auto local = [&](uint32_t address) {
            if (address >> 24 == 127)
                return prepared.loopback;
            internet::SelectedRoute current, next;
            return configuration_.routes.local(1, address, 0, current) &&
                   prepared.routes.local(1, address, 0, next, &current.attachment);
        };
        for (unsigned i = 0; i < worker_count_; ++i) {
            auto& worker = *workers_[i];
            if (!withdrawal && (!worker.server.configuration_allowed(local) ||
                                !worker.streams.configuration_allowed(local)))
                error = EBUSY;
            worker.ids.reclaim(preflight_now, [&](uint64_t, uint32_t source) {
                for (const auto& record : configuration_.records)
                    if (record.kind == TU_NET_ADDRESS && record.address == source)
                        return true;
                return false;
            });
            size_t missing = 0;
            for (const auto& record : prepared.records) {
                if (record.kind == TU_NET_ADDRESS && record.interface_id > 1 &&
                    !worker.ids.find(1, record.address))
                    ++missing;
            }
            if (!error && !worker.ids.reserve_available(missing))
                error = ENOMEM;
        }
        uint64_t now = 0;
        if (!error) {
            configuration_phase(2); // Drain real TX completions before changing source addresses.
            now = nic::Client::now();
            for (unsigned i = 0; i < count_; ++i)
                if (leases[i].address && leases[i].expires_at <= now &&
                    leases[i].expires_at != leases_[i].expires_at)
                    error = ETIMEDOUT;
        }
        configuration::SharedArray<resolver::Server> dns;
        bool dns_prepared = false;
        if (!error) {
            bool okay = true;
            configuration::Buffer<resolver::Server> learned;
            size_t preference_count = 0;
            for (unsigned i = 0; i < count_; ++i)
                if (leases[i].dns.size() > preference_count)
                    preference_count = leases[i].dns.size();
            // Interleave links while retaining each server's preference order.
            for (size_t n = 0; n < preference_count && okay; ++n)
                for (unsigned i = 0; i < count_; ++i) {
                    const auto& lease = leases[i];
                    if (!lease.address || lease.expires_at <= now || n >= lease.dns.size())
                        continue;
                    const auto* link = base.link(i + 2);
                    if (!learned.append({lease.dns[n], 53, link->interface_id, link->attachment,
                                         lease.address})) {
                        okay = false;
                        break;
                    }
                }
            dns_prepared =
                okay &&
                dns.replace(static_cast<configuration::Buffer<resolver::Server>&&>(learned));
            if (!dns_prepared && !withdrawal)
                error = ENOMEM;
            // Removing an address must succeed even under pressure. Old learned
            // servers lose admission with their exact lease and source address.
        }
        if (!error) {
            for (unsigned i = 0; i < count_; ++i) {
                if (management::dhcp_enabled(configured_, i) != management::dhcp_enabled(base, i))
                    if (++dhcp_epochs_[i] == 0)
                        workers_[0]->fatal();
                leases_[i] = leases[i];
            }
            if (new_base)
                configured_ = static_cast<management::Configuration&&>(*new_base);
            configuration_ = static_cast<management::Configuration&&>(prepared);
            if (dns_prepared)
                resolver_policy_.replace_learned(
                    static_cast<configuration::SharedArray<resolver::Server>&&>(dns));
            lease_withdrawal_ = withdrawal;
            ++configuration_generation_;
            configuration_phase(3);
            if (!__atomic_add_fetch(&generation6_, 1ull, __ATOMIC_RELEASE))
                workers_[0]->fatal();
            publish_families();
            lease_withdrawal_ = false;
        }
        if (error || !keep_paused)
            configuration_phase(0);
        return error;
    }

    unsigned manage6(tunix_net_message& message, unsigned rights) {
        auto& request = message.ipv6;
        constexpr auto records = sizeof(request.records) / sizeof(request.records[0]);
        if (request.operation > TU_NET_IPV6_REPLACE_MANUAL || request.count > records ||
            message.count || message.flags || message.reserved || request.interface_id > count_ + 1)
            return EINVAL;
        const bool mutation = request.operation != TU_NET_IPV6_SHOW;
        if (mutation &&
            (!(rights & TUNIX_NET_CONFIGURE) || request.interface_id <= 1 || message.cursor))
            return EPERM;
        configuration_phase(1);
        const auto generation = __atomic_load_n(&generation6_, __ATOMIC_ACQUIRE);
        unsigned error = 0;
        if ((mutation || message.cursor || message.generation) && message.generation != generation)
            error = EAGAIN;
        const unsigned device = request.interface_id > 1 ? request.interface_id - 2 : 0;
        if (!error && request.interface_id &&
            request.attachment != (request.interface_id == 1 ? 1 : attachments_[device].generation))
            error = EAGAIN;
        if (!error && mutation) {
            configuration_phase(2); // Discard unsent work and prove old NIC TX retirement.
            auto* controller = workers_[0]->links[device].ipv6;
            if (!controller)
                error = ENODEV;
            else {
                error = management::edit_ipv6(request, *controller, nic::Client::now());
                if (!error)
                    controller->changed();
            }
        } else if (!error) {
            const auto begin = message.cursor;
            uint64_t ordinal = 0;
            request.count = 0;
            const auto now = nic::Client::now();
            if (configuration_.loopback && request.interface_id <= 1) {
                tunix_net_ipv6_record local{};
                local.interface_id = local.attachment = 1;
                local.kind = TU_NET_ADDRESS;
                local.flags = 2 | 1 << 8; // Preferred, builtin/manual origin.
                local.address[15] = 1;
                local.prefix = 128;
                local.mtu = 65535;
                local.preferred_until = local.valid_until = UINT64_MAX;
                if (ordinal++ >= begin)
                    request.records[request.count++] = local;
            }
            for (unsigned i = 0; i < count_; ++i) {
                if (request.interface_id && request.interface_id != i + 2)
                    continue;
                const auto* controller = workers_[0]->links[i].ipv6;
                if (!controller)
                    continue;
                if (request.interface_id) {
                    request.mode = controller->policy();
                    request.state = unsigned(controller->client().state());
                    request.renew_at = controller->client().lease().renew_at;
                    request.rebind_at = controller->client().lease().rebind_at;
                }
                management::inspect_ipv6(controller->configuration(), i + 2,
                                         attachments_[i].generation, now,
                                         [&](const tunix_net_ipv6_record& record) {
                                             if (ordinal++ >= begin && request.count < records)
                                                 request.records[request.count++] = record;
                                         });
            }
            message.cursor = begin + request.count < ordinal ? begin + request.count : 0;
        }
        message.generation = __atomic_load_n(&generation6_, __ATOMIC_ACQUIRE);
        configuration_phase(0);
        return error;
    }

    // Called only by the IPv6 control owner, or while that owner is paused.
    void publish_learned6() {
        configuration::Buffer<resolver::Server> learned;
        configuration::Buffer<resolver::Policy::LearnedSuffix> domains;
        const auto now = nic::Client::now();
        bool okay = true;
        size_t preference_count = 0;
        for (const auto& lease : leases6_)
            if (lease.dns.size() > preference_count)
                preference_count = lease.dns.size();
        for (size_t n = 0; n < preference_count && okay; ++n)
            for (unsigned i = 0; i < count_ && okay; ++i) {
                const auto& lease = leases6_[i];
                if (n >= lease.dns.size())
                    continue;
                ipv6::Address source;
                bool available = !lease.addresses.size();
                for (const auto& binding : lease.addresses)
                    if (now < binding.valid_until) {
                        source = binding.address;
                        available = true;
                        break;
                    }
                if (available)
                    okay =
                        learned.append({0, 53, attachments_[i].interface,
                                        attachments_[i].generation, 0, lease.dns[n], source, true});
            }
        auto suffix = [&](unsigned i, const resolver::Name& name) {
            if (!okay)
                return;
            const resolver::Policy::LearnedSuffix item{attachments_[i].interface,
                                                       attachments_[i].generation, name};
            for (const auto& previous : domains)
                if (previous == item)
                    return;
            okay = domains.append(item);
        };
        for (unsigned i = 0; i < count_ && okay; ++i) {
            const auto& lease = leases6_[i];
            for (const auto& name : lease.searches)
                suffix(i, name);
            const auto* controller = workers_[0]->links[i].ipv6;
            if (!controller)
                continue;
            controller->router_dns().servers(now, [&](ipv6::Address address) {
                if (!okay)
                    return;
                for (const auto& server : learned)
                    if (server.link == attachments_[i].interface && server.address6 == address)
                        return;
                okay = learned.append({0,
                                       53,
                                       attachments_[i].interface,
                                       attachments_[i].generation,
                                       0,
                                       address,
                                       {},
                                       true});
            });
            controller->router_dns().searches(now,
                                              [&](const resolver::Name& name) { suffix(i, name); });
        }
        configuration::SharedArray<resolver::Server> servers;
        configuration::SharedArray<resolver::Policy::LearnedSuffix> suffixes;
        if (!okay ||
            !servers.replace(static_cast<configuration::Buffer<resolver::Server>&&>(learned)) ||
            !suffixes.replace(
                static_cast<configuration::Buffer<resolver::Policy::LearnedSuffix>&&>(domains))) {
            if (dns6_retry_ == UINT64_MAX)
                dprintf(2, "network-srv: unable to publish learned IPv6 DNS\n");
            dns6_retry_ = now + 1000000000ull;
            resolver_policy_.mark_learned6_unavailable();
            notify_all();
            return;
        }
        dns6_retry_ = UINT64_MAX;
        resolver_policy_.replace_learned6(
            static_cast<configuration::SharedArray<resolver::Server>&&>(servers),
            static_cast<configuration::SharedArray<resolver::Policy::LearnedSuffix>&&>(suffixes));
        notify_all();
    }

    void publish_families() {
        unsigned mask = configuration_.routes.address_count() ? TUNIX_NET_FAMILY_IPV4 : 0;
        pthread_mutex_lock(&configuration6_lock_);
        for (const auto& config : configuration6_)
            config.visit([&](const ipv6::Configuration::Local& local) {
                if (local.usable() && !local.address.link_local())
                    mask |= TUNIX_NET_FAMILY_IPV6;
            });
        pthread_mutex_unlock(&configuration6_lock_);
        if (control(socket::Control::publish_families, nullptr, mask) < 0)
            workers_[0]->fatal();
    }

    void apply_lease_updates() {
        LeaseUpdate update;
        for (unsigned budget = 0; budget < 2 && lease_updates_.pop(update); ++budget) {
            const unsigned i = update.device;
            if (i >= count_)
                workers_[0]->fatal();
            if (update.epoch != dhcp_epochs_[i] || !management::dhcp_enabled(configured_, i))
                continue;
            auto* proposed = proposed_leases_.begin();
            for (unsigned n = 0; n < count_; ++n)
                proposed[n] = leases_[n];
            proposed[i] = update.lease;
            management::Configuration effective;
            int error = management::with_leases(configured_, proposed, count_, effective);
            if (!error && update.lease.address && update.lease.expires_at <= nic::Client::now())
                error = ETIMEDOUT;
            if (!error && (update.lease.address || leases_[i].address))
                error = publish_configuration(nullptr, proposed, effective, !update.lease.address);
            if (error && !update.lease.address)
                workers_[0]->fatal(); // Removing a contribution must fit its admitted base.
            if (error)
                dprintf(2, "network-srv: DHCP lease refused interface=%u errno=%d\n", i + 2, error);
            LeaseCompletion result{update.epoch, i, !error};
            if (!lease_completions_.push(result))
                workers_[0]->fatal();
            workers_[0]->notify();
        }
    }

    int manage_dhcp(tunix_net_message& m, bool configure) {
        auto& d = m.dhcp4;
        const bool dns_page = d.operation == TU_NET_DHCP4_SHOW_DNS;
        if (m.count || (!dns_page && m.cursor) || m.quiet_remaining_ns ||
            d.operation > TU_NET_DHCP4_SHOW_DNS || d.state || d.address || d.server || d.prefix ||
            d.mtu || d.renew_at || d.rebind_at || d.expires_at || d.dns_count || d.reserved)
            return EINVAL;
        for (auto address : d.dns)
            if (address)
                return EINVAL;
        if (d.operation != TU_NET_DHCP4_SHOW && !dns_page && !configure)
            return EPERM;
        if (d.interface_id < 2 || d.interface_id > count_ + 1)
            return ENODEV;
        if ((dns_page || m.generation) && m.generation != configuration_generation_)
            return EAGAIN;
        const unsigned i = d.interface_id - 2;
        if (d.attachment != attachments_[i].generation)
            return EAGAIN;
        // Leases are published by this management owner. Pages and their
        // generation cannot change between validation and copyout.
        const auto& lease = leases_[i];
        const auto offset = m.cursor;
        if (offset > lease.dns.size())
            return EINVAL;
        constexpr unsigned dns_entries = sizeof(d.dns) / sizeof(d.dns[0]);
        const auto remaining = lease.dns.size() - offset;
        d.dns_count = remaining < dns_entries ? remaining : dns_entries;
        for (unsigned n = 0; n < d.dns_count; ++n)
            d.dns[n] = lease.dns[offset + n];
        m.generation = configuration_generation_;
        if (dns_page) {
            m.cursor = remaining > dns_entries ? offset + dns_entries : 0;
            return 0;
        }
        configuration_phase(1);
        auto& client = workers_[0]->links[i].dhcp;
        int error = 0;
        if (d.operation == TU_NET_DHCP4_RENEW) {
            if (!client.renew(nic::Client::now(), arc4random()))
                error = EBUSY;
        } else if (d.operation == TU_NET_DHCP4_RELEASE) {
            if (!client.release(nic::Client::now(), arc4random()))
                error = EBUSY;
        }
        d.state = unsigned(client.state());
        d.address = lease.address;
        d.server = lease.server;
        d.prefix = lease.prefix;
        d.mtu = lease.mtu;
        d.renew_at = lease.renew_at;
        d.rebind_at = lease.rebind_at;
        d.expires_at = lease.expires_at;
        configuration_phase(0);
        return error;
    }

    unsigned replace4(const tunix_net_record* records, size_t count, bool keep_paused) {
        management::Configuration base, prepared;
        auto error = management::Configuration::prepare(records, count, configured_, count_, base);
        if (error)
            return error;
        auto* proposed = proposed_leases_.begin();
        for (unsigned i = 0; i < count_; ++i)
            proposed[i] = leases_[i];
        for (unsigned i = 0; i < count_; ++i)
            if (!management::dhcp_enabled(base, i))
                proposed[i] = {};
        error = management::with_leases(base, proposed, count_, prepared);
        if (!error)
            error = publish_configuration(&base, proposed, prepared, false, keep_paused);
        return error;
    }

    void manage_vector(socket::Message& message) {
        const auto& request = message.request;
        auto& reply = message.reply;
        reply = {socket::version,
                 request.operation,
                 socket::Outcome::completed,
                 request.request,
                 request.endpoint,
                 request.incarnation,
                 request.cookie,
                 EINVAL,
                 0,
                 0,
                 0};
        if (request.payload_bytes != sizeof(socket::ManagementVector))
            return;
        socket::ManagementVector vector;
        memcpy(&vector, message.data, sizeof(vector));
        if (vector.kind == TU_NET_VECTOR_IPV4) {
            reply.error = vector.generation == configuration_generation_
                              ? replace4(reinterpret_cast<const tunix_net_record*>(vector.address),
                                         vector.count, false)
                              : EAGAIN;
            return;
        }
        if (vector.kind == TU_NET_VECTOR_DNS) {
            reply.error = resolver_policy_.replace_static(
                reinterpret_cast<const void*>(vector.address), vector.count, vector.generation,
                [&](const resolver::Server& server) {
                    if (!server.link)
                        return true;
                    const auto* link = configuration_.link(server.link);
                    return link && link->attachment == server.generation;
                });
            if (!reply.error)
                notify_all();
            return;
        }
        if (vector.kind != TU_NET_VECTOR_IPV6 || vector.interface_id <= 1 ||
            vector.interface_id - 2 >= count_)
            return;
        configuration_phase(1);
        const auto device = vector.interface_id - 2;
        if (vector.generation != __atomic_load_n(&generation6_, __ATOMIC_ACQUIRE) ||
            vector.attachment != attachments_[device].generation)
            reply.error = EAGAIN;
        else if (auto* controller = workers_[0]->links[device].ipv6) {
            configuration_phase(2);
            reply.error = management::replace_ipv6(
                reinterpret_cast<const tunix_net_ipv6_record*>(vector.address), vector.count,
                vector.interface_id, vector.attachment, vector.mode, *controller,
                nic::Client::now());
        } else
            reply.error = ENODEV;
        configuration_phase(0);
    }

    void manage(socket::Message& message) {
        const auto request = message.request;
        auto& result = message.reply;
        result = {socket::version,
                  request.operation,
                  socket::Outcome::completed,
                  request.request,
                  request.endpoint,
                  request.incarnation,
                  request.cookie,
                  0,
                  0,
                  0,
                  0};
        if (request.payload_bytes != sizeof(tunix_net_message)) {
            result.error = EINVAL;
            return;
        }
        auto& m = *reinterpret_cast<tunix_net_message*>(message.data);
        if (m.version != TUNIX_NET_VERSION || m.size != sizeof(m) || m.flags || m.reserved ||
            m.count > 64 || m.provider != request.incarnation) {
            result.error = EINVAL;
            return;
        }
        if (m.operation == TU_NET_IPV6) {
            result.error = manage6(m, request.argument[0]);
            if (!result.error)
                result.payload_bytes = sizeof(m);
            return;
        }
        if (m.operation == TU_NET_DHCP4) {
            result.error = manage_dhcp(m, request.argument[0] & TUNIX_NET_CONFIGURE);
            if (!result.error)
                result.payload_bytes = sizeof(m);
            return;
        }
        if (m.operation == TU_NET_RESOLVER_DUMP) {
            result.error = resolver_policy_.dump(m);
            if (!result.error)
                result.payload_bytes = sizeof(m);
            return;
        }
        if (m.operation == TU_NET_RESOLVER6) {
            auto& policy = m.resolver6;
            if (m.count || m.cursor || m.generation || m.quiet_remaining_ns ||
                policy.version != 2 || policy.size != sizeof(policy) ||
                policy.policy.operation > 1) {
                result.error = EINVAL;
                return;
            }
            if (!policy.policy.operation)
                result.error = resolver_policy_.snapshot6(policy);
            else if (!(request.argument[0] & TUNIX_NET_CONFIGURE))
                result.error = EPERM;
            else {
                for (unsigned i = 0; i < policy.policy.count && i < 8; ++i) {
                    const auto& server = policy.policy.servers[i];
                    if (!server.interface_id)
                        continue;
                    const auto* link = configuration_.link(server.interface_id);
                    if (!link || link->attachment != server.attachment) {
                        result.error = EAGAIN;
                        break;
                    }
                }
                if (!result.error)
                    result.error = resolver_policy_.replace6(policy);
                if (!result.error)
                    notify_all();
            }
            if (!result.error)
                result.payload_bytes = sizeof(m);
            return;
        }
        if (m.operation == TU_NET_RESOLVER) {
            if (resolver_policy_.has_ipv6()) {
                result.error = EAFNOSUPPORT;
                return;
            }
            if (m.count || m.cursor || m.generation || m.quiet_remaining_ns ||
                m.resolver.operation > 1)
                result.error = EINVAL;
            else if (m.resolver.operation == 1 && !(request.argument[0] & TUNIX_NET_CONFIGURE))
                result.error = EPERM;
            else if (m.resolver.operation == 1) {
                result.error = resolver_policy_.replace(m.resolver);
                if (!result.error)
                    notify_all();
            } else
                result.error = resolver_policy_.snapshot(m.resolver);
            if (!result.error)
                result.payload_bytes = sizeof(m);
            return;
        }
        if (m.operation == TU_NET_TUNING) {
            auto& t = m.tuning;
            if (m.count || m.cursor || t.version != TUNIX_SYSCTL_VERSION || t.bytes != sizeof(t) ||
                t.flags || t.reserved[0] || t.reserved[1] || !memchr(t.name, 0, sizeof(t.name)) ||
                t.operation < TU_SYSCTL_READ || t.operation > TU_SYSCTL_NEXT) {
                result.error = EINVAL;
                return;
            }
            const auto operation = t.operation;
            // Preserve cursor zero for the original worker-budget control.
            // Additional keys belong to this exact provider incarnation too.
            unsigned key = 0;
            if (operation == TU_SYSCTL_NEXT) {
                if (t.cursor >= tuning_keys) {
                    result.error = ENOENT;
                    return;
                }
                key = unsigned(t.cursor);
            } else if (!strcmp(t.name, "net.profile"))
                key = 1;
            else if (!strcmp(t.name, "net.tcp.delack_us"))
                key = delay_key;
            else if (!strcmp(t.name, "net.tcp.window_updates"))
                key = windows_key;
            else if (!strcmp(t.name, "net.nic.rx_credits"))
                key = rx_key;
            else if (!strcmp(t.name, "net.nic.tx_credits"))
                key = tx_key;
            else if (!strcmp(t.name, "net.tcp.recv_window"))
                key = receive_key;
            else if (!strcmp(t.name, ipv6_fragment_budget_name))
                key = ipv6_fragment_key;
            else if (!strcmp(t.name, ipv4_fragment_budget_name))
                key = ipv4_fragment_key;
            else if (!strcmp(t.name, tx_frames_name))
                key = tx_frames_key;
            else if (!strcmp(t.name, quote_bytes_name))
                key = quote_bytes_key;
            else if (!strcmp(t.name, slaac_limit_name))
                key = slaac_limit_key;
            else if (!strcmp(t.name, ipv6_tx_name))
                key = ipv6_tx_key;
            else if (!strcmp(t.name, ipv6_unresolved_name))
                key = ipv6_unresolved_key;
            else if (!strcmp(t.name, handoff_bytes_name))
                key = handoff_bytes_key;
            else if (strcmp(t.name, "net.worker_batch")) {
                for (unsigned i = 0; i < tx_frames_key - arp_key; ++i)
                    if (!strcmp(t.name, arp_controls[i].name))
                        key = arp_key + i;
                for (unsigned i = 0; i < runtime::WorkSettings::count; ++i)
                    if (!strcmp(t.name, runtime::WorkSettings::descriptions[i].name))
                        key = work_key + i;
                for (unsigned i = 0; i < sizeof(receive_names) / sizeof(*receive_names); ++i)
                    if (!strcmp(t.name, receive_names[i]))
                        key = receive_max_key + i;
                for (unsigned i = 0; i < profile::count; ++i)
                    if (!strcmp(t.name, profile::names[i]))
                        key = i + 2;
                if (!key) {
                    result.error = ENOENT;
                    return;
                }
            }
            if (operation != TU_SYSCTL_NEXT && t.cursor) {
                result.error = EINVAL;
                return;
            }
            if (operation == TU_SYSCTL_WRITE) {
                if (!(request.argument[0] & TUNIX_NET_CONFIGURE)) {
                    result.error = EPERM;
                    return;
                }
                if (m.generation != configuration_generation_ ||
                    (t.generation && t.generation != configuration_generation_)) {
                    result.error = EAGAIN;
                    return;
                }
                if ((key >= 2 && key < delay_key) ||
                    (key >= receive_charged_key && key < work_key)) {
                    result.error = EROFS;
                    return;
                }
                if (key >= work_key && key < ipv6_fragment_key &&
                    (t.value < runtime::WorkSettings::descriptions[key - work_key].minimum ||
                     t.value > runtime::WorkSettings::descriptions[key - work_key].maximum)) {
                    result.error = ERANGE;
                    return;
                }
                if ((key == tx_frames_key && !t.value) ||
                    (key == arp_key && t.value > arp_settings_.hard) ||
                    (key == arp_key + 1 && t.value < arp_settings_.soft) ||
                    (!key && (!t.value || t.value > 64)) ||
                    ((key == 1 || key == windows_key) && t.value > 1) ||
                    (key == delay_key && t.value > 200000) ||
                    ((key == rx_key || key == tx_key) && t.value > nic::max_entries) ||
                    (key == receive_key && (t.value < 32768 || t.value > receive_max_)) ||
                    (key == receive_max_key &&
                     (t.value < receive_window_ || t.value > tcp::wire_receive_ceiling)) ||
                    (key == receive_auto_key && t.value > 1) ||
                    (key == receive_pool_key && t.value < pool_minimum())) {
                    result.error = ERANGE;
                    return;
                }
                if (configuration_generation_ == UINT64_MAX) {
                    result.error = EOVERFLOW;
                    return;
                }
                configuration_phase(1);
                if (key == handoff_bytes_key)
                    handoff_budget_.limit(t.value);
                else if (key == ipv6_tx_key)
                    ipv6_egress_.queue_bytes = t.value;
                else if (key == ipv6_unresolved_key)
                    ipv6_egress_.unresolved_bytes = t.value;
                else if (key == slaac_limit_key)
                    slaac_limit_ = t.value;
                else if (key == quote_bytes_key)
                    quote_budget_.limit(t.value);
                else if (key == tx_frames_key)
                    ipv4_tx_queue_len_ = t.value;
                else if (key >= arp_key)
                    arp_settings_.*arp_controls[key - arp_key].value = t.value;
                else if (key == ipv6_fragment_key || key == ipv4_fragment_key)
                    (key == ipv6_fragment_key ? ipv6_fragment_budget_ : ipv4_fragment_budget_)
                        .limit(t.value);
                else if (key >= work_key)
                    (void)work_settings_.set(key - work_key, t.value);
                else if (key == 1)
                    __atomic_store_n(&profile_enabled_, bool(t.value), __ATOMIC_RELEASE);
                else if (key == delay_key)
                    __atomic_store_n(&ack_delay_us_, unsigned(t.value), __ATOMIC_RELEASE);
                else if (key == windows_key)
                    __atomic_store_n(&coalesce_windows_, bool(t.value), __ATOMIC_RELEASE);
                else if (key == receive_key)
                    __atomic_store_n(&receive_window_, unsigned(t.value), __ATOMIC_RELEASE);
                else if (key == receive_max_key)
                    __atomic_store_n(&receive_max_, unsigned(t.value), __ATOMIC_RELEASE);
                else if (key == receive_auto_key)
                    __atomic_store_n(&receive_auto_, bool(t.value), __ATOMIC_RELEASE);
                else if (key == receive_pool_key)
                    receive_budget_.limit(t.value);
                else if (key == rx_key || key == tx_key)
                    __atomic_store_n(key == rx_key ? &rx_credits_ : &tx_credits_, unsigned(t.value),
                                     __ATOMIC_RELEASE);
                else
                    __atomic_store_n(&worker_batch_, unsigned(t.value), __ATOMIC_RELEASE);
                ++configuration_generation_;
                configuration_phase(0);
            }
            t = {};
            t.version = TUNIX_SYSCTL_VERSION;
            t.bytes = sizeof(t);
            t.operation = operation;
            t.flags =
                key < 2 || (key >= delay_key && key < receive_charged_key) ? TU_SYSCTL_WRITABLE : 0;
            t.cursor = operation == TU_SYSCTL_NEXT ? key + 1 : 0;
            t.generation = configuration_generation_;
            t.value = worker_batch_;
            t.minimum = 1;
            t.maximum = 64;
            t.initial = 16;
            strcpy(t.name, "net.worker_batch");
            strcpy(t.unit, "items");
            if (key && key < delay_key) {
                t.minimum = t.initial = 0;
                t.maximum = key == 1 ? 1 : UINT64_MAX;
                t.value = key == 1 ? profile_enabled_ : 0;
                strcpy(t.name, key == 1 ? "net.profile" : profile::names[key - 2]);
                strcpy(t.unit, key == 1                  ? "bool"
                               : strstr(t.name, "ticks") ? "TSC ticks"
                                                         : "events");
                if (key >= 2)
                    for (unsigned i = 0; i < worker_count_; ++i)
                        t.value += __atomic_load_n(&workers_[i]->profile_published.values[key - 2],
                                                   __ATOMIC_RELAXED);
            }
            if (key == delay_key || key == windows_key) {
                t.minimum = 0;
                t.maximum = key == delay_key ? 200000 : 1;
                t.initial = key == delay_key ? 20000 : 1;
                t.value = key == delay_key ? ack_delay_us_ : unsigned(coalesce_windows_);
                strcpy(t.name, key == delay_key ? "net.tcp.delack_us" : "net.tcp.window_updates");
                strcpy(t.unit, key == delay_key ? "us" : "bool");
            }
            if (key == rx_key || key == tx_key) {
                t.minimum = 0;
                t.maximum = nic::max_entries;
                t.initial = 0;
                t.value = key == rx_key ? rx_credits_ : tx_credits_;
                strcpy(t.name, key == rx_key ? "net.nic.rx_credits" : "net.nic.tx_credits");
                strcpy(t.unit, "buffers");
            }
            if (key == receive_key) {
                t.minimum = 32768;
                t.initial = 65535;
                t.maximum = receive_max_;
                t.value = receive_window_;
                strcpy(t.name, "net.tcp.recv_window");
                strcpy(t.unit, "bytes");
            }
            if (key >= receive_max_key && key < work_key) {
                strcpy(t.name, receive_names[key - receive_max_key]);
                strcpy(t.unit, key == receive_auto_key ? "bool"
                               : key == receive_refill_work_key || key == receive_refill_delay_key
                                   ? "ns"
                               : key == receive_queued_key || key < receive_growth_key ? "bytes"
                               : key == receive_reclaimed_key                          ? "chunks"
                                                                                       : "events");
                t.minimum = 0;
                t.maximum = UINT64_MAX;
                t.initial = t.value = 0;
                if (key == receive_max_key) {
                    t.minimum = receive_window_;
                    t.maximum = tcp::wire_receive_ceiling;
                    t.initial = tcp::default_receive_ceiling;
                    t.value = receive_max_;
                } else if (key == receive_auto_key) {
                    t.maximum = t.initial = 1;
                    t.value = receive_auto_;
                } else if (key == receive_pool_key) {
                    t.minimum = pool_minimum();
                    t.initial = receive_budget_default_;
                    t.value = receive_budget_.limit();
                } else if (key == receive_charged_key)
                    t.value = receive_budget_.charged();
                else if (key == receive_budget_denied_key)
                    t.value = receive_budget_.denied();
                else {
                    // Management-only quiescence: private accounting stays off
                    // shared cache lines in packet processing and pool checkout.
                    configuration_phase(1);
                    for (unsigned i = 0; i < worker_count_; ++i) {
                        const auto& pool = workers_[i]->receive_pool;
                        if (key == receive_cached_key)
                            t.value += pool.cached() * sizeof(tcp::ReceiveChunk);
                        else if (key == receive_borrowed_key)
                            t.value += pool.borrowed() * sizeof(tcp::ReceiveChunk);
                        else if (key == receive_growth_key)
                            t.value += pool.growth();
                        else if (key == receive_denied_key)
                            t.value += pool.growth_denied();
                        else if (key == receive_queued_key)
                            t.value += workers_[i]->streams.receive_occupied() +
                                       workers_[i]->streams6.receive_occupied();
                        else if (key == receive_zero_key)
                            t.value += pool.zero_windows();
                        else if (key == receive_refill_work_key)
                            t.value += pool.refill_work_ns();
                        else if (key == receive_refill_delay_key) {
                            const auto delay = pool.refill_max_delay_ns();
                            if (delay > t.value)
                                t.value = delay;
                        } else
                            t.value += pool.reclaimed();
                    }
                    configuration_phase(0);
                }
            }
            if (key == handoff_bytes_key) {
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = handoff_budget_.limit();
                t.initial = default_handoff_bytes_;
                t.minimum = 0;
                t.maximum = SIZE_MAX;
                strcpy(t.name, handoff_bytes_name);
                strcpy(t.unit, "bytes");
            } else if (key == ipv6_tx_key || key == ipv6_unresolved_key) {
                const auto member = key == ipv6_tx_key ? &ipv6::EgressSettings::queue_bytes
                                                       : &ipv6::EgressSettings::unresolved_bytes;
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = ipv6_egress_.*member;
                t.initial = ipv6::default_egress_settings.*member;
                t.minimum = 0;
                t.maximum = SIZE_MAX;
                strcpy(t.name, key == ipv6_tx_key ? ipv6_tx_name : ipv6_unresolved_name);
                strcpy(t.unit, "bytes");
            } else if (key == slaac_limit_key) {
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = slaac_limit_;
                t.initial = ipv6::Configuration::default_slaac_address_limit;
                t.minimum = 0;
                t.maximum = SIZE_MAX;
                strcpy(t.name, slaac_limit_name);
                strcpy(t.unit, "addresses");
            } else if (key == quote_bytes_key) {
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = quote_budget_.limit();
                t.initial = default_quote_bytes_;
                t.minimum = 0;
                t.maximum = SIZE_MAX;
                strcpy(t.name, quote_bytes_name);
                strcpy(t.unit, "bytes");
            } else if (key == tx_frames_key) {
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = ipv4_tx_queue_len_;
                t.initial = internet::Frames::default_limit;
                t.minimum = 1;
                t.maximum = SIZE_MAX;
                strcpy(t.name, tx_frames_name);
                strcpy(t.unit, "frames");
            } else if (key >= arp_key) {
                const auto member = arp_controls[key - arp_key].value;
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = arp_settings_.*member;
                t.initial = internet::default_neighbors.*member;
                t.minimum = key == arp_key + 1 ? arp_settings_.soft : 0;
                t.maximum = key == arp_key ? arp_settings_.hard : SIZE_MAX;
                strcpy(t.name, arp_controls[key - arp_key].name);
                strcpy(t.unit, key == arp_key + 2 ? "bytes" : "entries");
            } else if (key == ipv6_fragment_key || key == ipv4_fragment_key) {
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = (key == ipv6_fragment_key ? ipv6_fragment_budget_ : ipv4_fragment_budget_)
                              .limit();
                t.minimum = 0;
                t.maximum = UINT64_MAX;
                t.initial = FragmentBudget::default_bytes;
                strcpy(t.name, key == ipv6_fragment_key ? ipv6_fragment_budget_name
                                                        : ipv4_fragment_budget_name);
                strcpy(t.unit, "bytes");
            } else if (key >= work_key) {
                const auto i = key - work_key;
                const auto& d = runtime::WorkSettings::descriptions[i];
                t.flags = TU_SYSCTL_WRITABLE;
                t.value = work_settings_.load(i);
                t.minimum = d.minimum;
                t.maximum = d.maximum;
                t.initial = d.initial;
                strcpy(t.name, d.name);
                strcpy(t.unit, d.unit);
            }
            m.generation = configuration_generation_;
            result.payload_bytes = sizeof(m);
            return;
        }
        if (m.generation && m.generation != configuration_generation_) {
            result.error = EAGAIN;
            return;
        }
        const bool replace = m.operation == TU_NET_REPLACE;
        const bool flush = m.operation == TU_NET_FLUSH_NEIGHBORS;
        if ((replace || flush) && (!(request.argument[0] & TUNIX_NET_CONFIGURE) ||
                                   m.generation != configuration_generation_)) {
            result.error = EPERM;
            return;
        }
        if ((m.operation != TU_NET_CONFIG_SNAPSHOT && m.operation != TU_NET_CONFIG_DUMP &&
             (m.operation < TU_NET_SNAPSHOT || m.operation > TU_NET_FLUSH_NEIGHBORS)) ||
            (m.cursor && m.operation != TU_NET_NEIGHBORS && m.operation != TU_NET_SNAPSHOT &&
             m.operation != TU_NET_CONFIG_DUMP) ||
            (m.cursor && !m.generation)) {
            result.error = EINVAL;
            return;
        }
        if (replace) {
            result.error = replace4(m.records, m.count, true);
            if (result.error)
                return;
        } else
            configuration_phase(1);
        if (!result.error && flush)
            for (unsigned i = 0; i < worker_count_; ++i)
                for (auto& link : workers_[i]->links)
                    if (link.internet)
                        link.internet->flush_neighbors();
        if (!result.error) {
            const auto cursor = m.cursor;
            m.count = 0;
            m.cursor = 0;
            m.generation = configuration_generation_;
            m.quiet_remaining_ns =
                count_ ? workers_[0]->ids.quiet_remaining(nic::Client::now()) : 0;
            memset(m.records, 0, sizeof(m.records));
            if (m.operation == TU_NET_NEIGHBORS) {
                uint64_t position = 0;
                for (unsigned i = 0; i < worker_count_; ++i)
                    for (auto& link : workers_[i]->links)
                        if (link.internet)
                            link.internet->neighbors([&](const auto& entry) {
                                if (position++ < cursor)
                                    return;
                                if (m.count == 64) {
                                    if (!m.cursor)
                                        m.cursor = position - 1;
                                    return;
                                }
                                auto& record = m.records[m.count++];
                                record.kind = TU_NET_NEIGHBOR;
                                record.interface_id = link.interface + 2;
                                record.attachment = attachments_[link.interface].generation;
                                record.address = entry.address;
                                record.flags = unsigned(entry.state);
                                record.metric = i; // Logical owner; entries are owner-local caches.
                                memcpy(record.mac, entry.mac.bytes, 6);
                            });
            } else {
                const auto& view =
                    (m.operation == TU_NET_CONFIG_SNAPSHOT || m.operation == TU_NET_CONFIG_DUMP)
                        ? configured_
                        : configuration_;
                const auto capacity = management::Configuration::page_capacity;
                if (m.operation == TU_NET_CONFIG_SNAPSHOT && view.records.count > capacity) {
                    result.error = E2BIG;
                    configuration_phase(0);
                    return;
                }
                const size_t first = cursor < view.records.count ? cursor : view.records.count;
                const size_t limit = view.records.count - first;
                m.count = limit < capacity ? limit : capacity;
                if (m.count)
                    memcpy(m.records, view.records.entries + first, m.count * sizeof(m.records[0]));
                if (limit > m.count)
                    m.cursor = first + m.count;
                for (unsigned n = 0; n < m.count; ++n)
                    if (m.records[n].kind == TU_NET_LINK && m.records[n].interface_id > 1)
                        for (unsigned i = 0; i < worker_count_; ++i) {
                            auto* transport =
                                workers_[i]->links[m.records[n].interface_id - 2].transport;
                            if (transport) {
                                m.records[n].received += transport->received();
                                m.records[n].transmitted += transport->transmitted();
                            }
                        }
            }
            result.payload_bytes = sizeof(m);
        }
        configuration_phase(0);
    }

    static void* dispatch(void* pointer) {
        auto& r = *static_cast<Runtime*>(pointer);
        while (!__atomic_load_n(&r.dispatcher_stop_, __ATOMIC_ACQUIRE)) {
            const auto observed = control(socket::Control::capture_event);
            if (observed < 0)
                r.workers_[0]->fatal();
            // Capture before draining hints. A later kick changes the generation
            // before we can park; a preceding kick is covered by the lane mask.
            r.apply_lease_updates();
            if (__atomic_exchange_n(&r.families_dirty_, false, __ATOMIC_ACQ_REL))
                r.publish_families();
            bool copied = false, more = false;
            if (r.layout_.count() <= socket::legacy_owners) {
                const auto work = control(socket::Control::take_work);
                if (work < 0)
                    r.workers_[0]->fatal();
                for (unsigned lanes = unsigned(work) & (socket::copied_work - 1); lanes;
                     lanes &= lanes - 1)
                    r.workers_[__builtin_ctz(lanes)]->notify();
                copied = work & socket::copied_work;
            } else {
                socket::WorkBatch work;
                if (control(socket::Control::take_work_batch, &work) < 0)
                    r.workers_[0]->fatal();
                for (unsigned i = 0; i < work.count; ++i)
                    r.workers_[work.owners[i]]->notify();
                copied = work.flags & socket::WorkBatch::copied;
                more = work.flags & socket::WorkBatch::more;
            }
            if (!copied) {
                if (more)
                    continue;
                if (!__atomic_load_n(&r.dispatcher_stop_, __ATOMIC_ACQUIRE) &&
                    control(socket::Control::wait_event, nullptr, uint64_t(observed)) < 0 &&
                    errno != EINTR)
                    r.workers_[0]->fatal();
                continue;
            }
            auto* message = allocate<socket::Message>();
            if (!message || control(socket::Control::next, message) < 0)
                r.workers_[0]->fatal();
            if (message->request.operation == socket::Operation::management) {
                r.manage(*message);
                if (control(socket::Control::reply, message) < 0)
                    r.workers_[0]->fatal();
                dispose(message);
                continue;
            }
            if (message->request.operation == socket::Operation::management_vector) {
                r.manage_vector(*message);
                if (control(socket::Control::reply, message) < 0)
                    r.workers_[0]->fatal();
                dispose(message);
                continue;
            }
            // Copied calls and prepaid releases use independently bounded broker storage.
            // Wait for this exact owner's lane, never replay or drop a command.
            unsigned owner = message->request.endpoint
                                 ? r.layout_.owner(message->request.endpoint)
                                 : unsigned(message->request.cookie & (r.layout_.count() - 1));
            // The route is unknown until connect. Only prefer a NIC worker when
            // all external routes have the same RX owner. Compare two owners
            // at creation; every subsequent call retains the encoded identity.
            const auto& request = message->request;
            if (!request.endpoint && request.operation == socket::Operation::create &&
                (request.argument[0] == 1 || request.argument[0] == 5) && r.common_ingress_ &&
                r.layout_.count() > 1 &&
                r.work_settings_.load(runtime::WorkSettings::tcp_queue_placement)) {
                const unsigned peer = 1 + request.cookie % (r.layout_.count() - 1);
                auto load = [&](unsigned i) {
                    return r.commands_[i].occupancy() + r.workers_[i]->streams.placement_load() +
                           r.workers_[i]->streams6.placement_load();
                };
                const auto local = load(0);
                if (!local)
                    owner = 0;
                else if (!owner && local > load(peer) + 1)
                    owner = peer; // Spill a skewed queue while preserving ordinary hashing.
            }
            if (!message->request.endpoint &&
                message->request.operation == socket::Operation::create &&
                socket::resolver_endpoint(message->request.argument[0]) &&
                message->request.payload_bytes == sizeof(tunix_resolve_query)) {
                const auto& query = *reinterpret_cast<const tunix_resolve_query*>(message->data);
                owner = unsigned(resolver::Service<Worker>::placement(query, r.fragment_seed_) &
                                 (r.layout_.count() - 1));
            }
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
          bindings6_(arc4random()), tcp_directory6_((uint64_t(arc4random()) << 32) | arc4random()),
          tokens_(1, owners), layout_(owners), count_(count), worker_count_(owners) {}

    void start() {
        if (!layout_.count() || !groups_.initialize(count_) || !tso_.initialize(count_) ||
            !attachments_.initialize(count_) || !macs_.initialize(count_) ||
            !configuration6_.initialize(count_) || !leases_.initialize(count_) ||
            !proposed_leases_.initialize(count_) || !leases6_.initialize(count_) ||
            !dhcp_epochs_.initialize(count_))
            _exit(1);
        // Snapshot real negotiated hardware groups before workers become visible.
        // This temporary connection is retired completely before group zero is
        // enrolled by its persistent owner. The attachment token is an immutable
        // interface incarnation stamp, not a capability or a borrowed mapping.
        uint64_t link_groups = 0;
        for (unsigned i = 0; i < count_; ++i) {
            nic::Client query;
            if (!query.open(6 + i, nullptr, 0, 0, nic::min_entries))
                _exit(1);
            groups_[i] = query.groups;
            if (!tso_[i].tso.initialize(query.groups))
                _exit(1);
            link_groups += query.groups;
            if (query.groups > worker_count_)
                worker_count_ = query.groups;
            const auto identity = query.lanes[0].identity();
            attachments_[i] = {1, i + 2, identity.attachment};
            macs_[i] = query.mac;
            if (!query.close_clean())
                _exit(1);
        }
        common_ingress_ = count_ && link_groups == count_;
        // Each link group can have both an IPv4 and an IPv6 history. Allow
        // a socket-sized working set per family, shared across all owners.
        // This sets a byte budget only. No backing is reserved at startup.
        constexpr uint64_t quote_bytes_per_family = 212992;
        default_quote_bytes_ = link_groups * 2 * quote_bytes_per_family;
        quote_budget_.limit(default_quote_bytes_);
        // Translate Linux's 1,000-packet backlog per CPU into a metadata
        // allowance per logical worker. Packet backing has separate budgets.
        constexpr unsigned normal_backlog = 1000;
        constexpr size_t record_bytes =
            sizeof(TcpInput) > sizeof(Output) ? sizeof(TcpInput) : sizeof(Output);
        default_handoff_bytes_ = uint64_t(worker_count_) * normal_backlog * record_bytes;
        handoff_budget_.limit(default_handoff_bytes_);
        for (auto& matrix : output_)
            if (!matrix.initialize(worker_count_, handoff_budget_))
                _exit(1);
        if (!workers_.initialize(worker_count_) || !commands_.initialize(worker_count_) ||
            !configuration_ack_.initialize(worker_count_) ||
            !input_.initialize(worker_count_, handoff_budget_) ||
            !input6_.initialize(worker_count_, handoff_budget_) ||
            !tcp_input_.initialize(worker_count_, handoff_budget_) ||
            !errors_.initialize(worker_count_, handoff_budget_) ||
            !frames_.initialize(worker_count_, handoff_budget_) ||
            dispatcher_event_.initialize(true) || refiller_event_.initialize(true))
            _exit(1);
        // Stable MAC-derived labels survive driver/process restart. Duplicate
        // labels are refused, never silently matched by changing enumeration order.
        tunix_net_record loop{};
        loop.kind = TU_NET_LINK;
        loop.interface_id = loop.attachment = 1;
        loop.flags = TUNIX_NET_UP | TUNIX_NET_LOOPBACK;
        loop.mtu = 65535;
        memcpy(loop.name, "lo", 3);
        tunix_net_record local{};
        local.kind = TU_NET_ADDRESS;
        local.interface_id = local.attachment = 1;
        local.address = 0x7f000001;
        local.prefix = 8;
        if (!configuration_.records.append(loop) || !configuration_.records.append(local))
            _exit(1);
        for (unsigned i = 0; i < count_; ++i) {
            for (unsigned other = 0; other < i; ++other)
                if (macs_[i] == macs_[other])
                    _exit(1);
            tunix_net_record link{};
            link.kind = TU_NET_LINK;
            link.interface_id = i + 2;
            link.attachment = attachments_[i].generation;
            link.flags = TUNIX_NET_UP;
            link.mtu = 1500;
            link.name[0] = 'e';
            link.name[1] = 'n';
            for (unsigned n = 0; n < 6; ++n) {
                link.mac[n] = uint8_t(macs_[i] >> (n * 8));
                link.name[2 + n * 2] = "0123456789abcdef"[link.mac[n] >> 4];
                link.name[3 + n * 2] = "0123456789abcdef"[link.mac[n] & 15];
            }
#if TUNIX_NIC_MULTI_TEST || TUNIX_NETWORK_BENCHMARK
            // Existing isolated peer fixtures keep their established addresses.
            if (!configuration_.records.append(link))
                _exit(1);
            tunix_net_record address{};
            address.kind = TU_NET_ADDRESS;
            address.interface_id = link.interface_id;
            address.attachment = link.attachment;
            address.address = 0x0a000b01u + (i << 8);
            address.prefix = 24;
            tunix_net_record route{};
            route.kind = TU_NET_ROUTE;
            route.interface_id = link.interface_id;
            route.attachment = link.attachment;
            route.address = address.address & 0xffffff00;
            route.prefix = 24;
            if (!configuration_.records.append(address) || !configuration_.records.append(route))
                _exit(1);
#else
            link.flags = 0; // Persistent policy enables physical interfaces.
            if (!configuration_.records.append(link))
                _exit(1);
#endif
        }
        if (management::Configuration::prepare(configuration_.records.entries,
                                               configuration_.records.count, configuration_, count_,
                                               configured_) ||
            management::with_leases(configured_, leases_.begin(), count_, configuration_))
            _exit(1);
        const auto pages = sysconf(_SC_PHYS_PAGES);
        const auto page_bytes = sysconf(_SC_PAGESIZE);
        const auto proposed = tcp::default_receive_budget(
            pages > 0 ? uint64_t(pages) : 0, page_bytes > 0 ? uint64_t(page_bytes) : 0);
        const auto minimum = pool_minimum();
        receive_budget_default_ = proposed < minimum ? minimum : proposed;
        receive_budget_.limit(receive_budget_default_);
        const auto prefault = receive_cache_target();
        for (unsigned i = 0; i < worker_count_; ++i) {
            workers_[i] = allocate<Worker>(*this, i);
            if (!workers_[i] || workers_[i]->event.initialize(true))
                _exit(1);
            // Bootstrap is single-threaded and may allocate. Handshake paths
            // later receive the same backing through the refill mailbox.
            workers_[i]->receive_pool.request(prefault);
            workers_[i]->receive_pool.service();
            workers_[i]->receive_pool.collect();
            if (workers_[i]->receive_pool.cached() != prefault)
                _exit(1);
        }
        if (pthread_create(&refiller_, nullptr, refill, this))
            _exit(1);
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
        // Every exclusive NIC group has now admitted a fresh owner. The driver
        // releases those slots only after old CPU/device work is retired; a
        // quarantined group cannot reach this point. Fence the whole collection.
        __atomic_store_n(&recovery_fence_, nic::Client::now(), __ATOMIC_RELEASE);
        notify_all();
        if (control(socket::Control::bind_provider, nullptr, layout_.count()) < 0)
            _exit(1);
        publish_families();
        if (pthread_create(&dispatcher_, nullptr, dispatch, this))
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
                    if (stats.peak > peak)
                        peak = stats.peak;
                }
            dprintf(
                2,
                "network-bench-queues kind=%s publications=%llu pressure=%llu peak=%llu inline_records=%zu\n",
                name, (unsigned long long)published, (unsigned long long)pressure,
                (unsigned long long)peak, matrix.inline_records);
        };
        report("udp", input_);
        report("tcp", tcp_input_);
        report("output", output_[OutputLane::datagram]);
        report("fragment_output", output_[OutputLane::fragmentable]);
        report("stream_output", output_[OutputLane::stream]);
        report("errors", errors_);
        report("frames", frames_);
#endif
        // Close every kernel-owned admission word before destroying the mapping
        // ledger. Joined workers cannot retain a live pointer into new backing.
        if (control(socket::Control::unbind_provider) < 0)
            _exit(1);
        // Return each consumer's retained packets before retiring any source
        // pool. A worker destructor runs too late for cross-owner references.
        for (unsigned i = 0; i < worker_count_; ++i)
            workers_[i]->discard_handoffs();
        tcp_directory_.close_listeners();
        tcp_directory6_.close_listeners();
        for (unsigned i = 0; i < worker_count_; ++i) {
            auto* w = workers_[i];
            w->server.clear();
            w->streams.clear();
            w->server6.clear();
            w->streams6.clear();
            w->receive_pool.close();
        }
        __atomic_store_n(&refiller_stop_, true, __ATOMIC_RELEASE);
        notify_refiller();
        pthread_join(refiller_, nullptr);
        // A final in-flight refill can publish after close. Pool destruction
        // collects it only after the helper is joined; no socket can retain it.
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
