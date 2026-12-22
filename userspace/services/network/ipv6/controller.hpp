// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "owner.hpp"
#include "../autoconf/dhcp6_client.hpp"
#include "../autoconf/router_dns.hpp"

namespace network::ipv6 {
/** IPv6 link control joins RA/SLAAC and DHCPv6 without treating DHCP as a router
 * source. All state belongs to one logical link owner. New IA_NA grants undergo
 * the same DAD as manual/SLAAC addresses before asynchronous client completion.
 * The adapter supplies protected frame output and value-only publications. */
template <class Output> class Controller {
    using Client = autoconf::dhcp6::Client;
    using Lease = autoconf::dhcp6::Lease;
    using Mode = autoconf::dhcp6::Mode;
    Output& output_;
    Owner<Controller> engine_;
    Client client_;
    autoconf::RouterDns router_dns_;
    autoconf::dhcp6::Duid duid_;
    uint32_t iaid_{};
    internet::Mac mac_;
    bool enabled_ = true;
    bool control_owner_ = true;
    unsigned policy_ = 1; // Native AUTO; explicit mode overrides M/O advice.
    uint64_t now_{}, next_{};
    bool dirty_ = true;
    bool staging_{}, refused_{};
    Lease pending_;

    static bool contains(const Lease& lease, Address address) {
        for (const auto& entry : lease.addresses)
            if (entry.address == address)
                return true;
        return false;
    }

    void complete() {
        if (!staging_)
            return;
        auto& config = configuration();
        network::configuration::Buffer<Address> duplicates;
        bool ready = true;
        if (!refused_)
            for (const auto& address : pending_.addresses) {
                if (now_ >= address.valid_until)
                    continue;
                const auto* local = config.find(address.address);
                if (!local || local->state == Configuration::State::duplicate) {
                    if (!duplicates.append(address.address)) {
                        refused_ = true;
                        duplicates.clear();
                        break;
                    }
                } else if (!local->usable())
                    ready = false;
            }
        if (!ready && !duplicates.count && !refused_)
            return;
        const bool accepted = !duplicates.count && !refused_;
        config.remove_if(Configuration::Origin::dhcp, [&](const Configuration::Local& local) {
            return accepted ? !contains(pending_, local.address)
                            : !contains(client_.lease(), local.address);
        });
        if (!accepted)
            for (const auto& old : client_.lease().addresses) {
                auto* local = config.find(old.address);
                if (local && local->usable())
                    config.add(old.address, 128, Configuration::Origin::dhcp, old.preferred_until,
                               old.valid_until, now_);
            }
        staging_ = false;
        if (!client_.complete(
                accepted, static_cast<network::configuration::Buffer<Address>&&>(duplicates), now_))
            output_.fatal();
        pending_ = {};
        changed();
        if constexpr (requires { output_.lease(client_.lease()); })
            output_.lease(client_.mode() == Mode::addresses && !client_.lease().addresses.size()
                              ? Lease{}
                              : client_.lease());
    }

public:
    Controller(Output& output, FragmentBudget& fragments, ByteBudget& quotes,
               bool control_owner = true,
               const size_t& slaac_limit = Configuration::default_slaac_address_limit,
               const EgressSettings& egress = default_egress_settings)
        : output_(output), engine_(*this, fragments, quotes, slaac_limit, egress),
          control_owner_(control_owner) {
        engine_.control_owner(control_owner);
    }

    void snapshot(const Configuration& configuration) {
        if (control_owner_)
            return;
        if (!engine_.configuration().copy_from(configuration))
            output_.fatal();
        dirty_ = true;
    }

    void reassembled_error(Bytes bytes) {
        if constexpr (requires { output_.reassembled_error(bytes); })
            output_.reassembled_error(bytes);
    }

    Configuration& configuration() {
        return engine_.configuration();
    }

    const Configuration& configuration() const {
        return engine_.configuration();
    }

    const Client& client() const {
        return client_;
    }

    const autoconf::RouterDns& router_dns() const {
        return router_dns_;
    }

    Owner<Controller>& engine() {
        return engine_;
    }

    void initialize(internet::Mac mac, uint32_t iaid, autoconf::dhcp6::Duid duid, uint64_t now) {
        now_ = now;
        mac_ = mac;
        iaid_ = iaid;
        duid_ = duid;
        if (!engine_.initialize(mac, now))
            output_.fatal();
    }

    void set_enabled(bool enabled, uint64_t now) {
        if (enabled == enabled_)
            return;
        enabled_ = enabled;
        client_ = {};
        router_dns_ = {};
        if constexpr (requires { output_.lease(Lease{}); })
            output_.lease(Lease{});
        staging_ = false;
        now_ = now;
        if (enabled) {
            if (!engine_.initialize(mac_, now))
                output_.fatal();
            const auto selected = policy_ == 2   ? Mode::information
                                  : policy_ == 3 ? Mode::addresses
                                                 : Mode::disabled;
            client_.configure(selected, duid_, iaid_, now, random());
        } else
            engine_.reset();
        changed();
    }

    void discard_output() {
        engine_.discard_output();
    }

    bool replace_manual(Configuration&& candidate, unsigned mode, uint64_t now) {
        if (staging_ || mode > 3)
            return false;
        configuration() = static_cast<Configuration&&>(candidate);
        if (policy_ != mode)
            return set_mode(mode, now);
        changed();
        return true;
    }

    unsigned policy() const {
        return policy_;
    }

    bool set_mode(unsigned mode, uint64_t now) {
        if (mode > 3 || staging_)
            return false;
        configuration().remove_if(Configuration::Origin::dhcp,
                                  [](const Configuration::Local&) { return true; });
        client_ = {};
        if constexpr (requires { output_.lease(Lease{}); })
            output_.lease(Lease{});
        policy_ = mode;
        const auto selected = mode == 2   ? Mode::information
                              : mode == 3 ? Mode::addresses
                                          : Mode::disabled;
        if (enabled_)
            client_.configure(selected, duid_, iaid_, now, random());
        if (mode == 1)
            configuration().solicit(now);
        changed();
        return true;
    }

    bool renew(uint64_t now) {
        dirty_ = true;
        return !staging_ && client_.renew(now, random());
    }

    bool release(uint64_t now) {
        dirty_ = true;
        return !staging_ && client_.release(now, random());
    }

    uint32_t random() {
        return output_.random();
    }

    bool frame(Bytes bytes) {
        return output_.frame(bytes);
    }

    void changed() {
        dirty_ = true;
        output_.changed();
    }

    void advertisement(Address source, const Discovery& message, uint64_t now) {
        // M/O are advice to start acquisition, not authority to revoke an
        // already acquired IA_NA when a later router clears its flag.
        if (policy_ == 1 && !staging_ && client_.mode() != Mode::addresses) {
            const auto mode = message.managed ? Mode::addresses
                              : message.other ? Mode::information
                                              : client_.mode();
            if (mode != client_.mode())
                client_.configure(mode, duid_, iaid_, now, random());
        }
        if (router_dns_.advertise(source, message, now))
            if constexpr (requires { output_.router_dns(); })
                output_.router_dns();
        output_.advertisement(source, message, now);
    }

    void icmp(const Packet& packet, uint64_t now) {
        output_.icmp(packet, now);
    }

    void path_error(Address source, Address destination, uint8_t protocol, Bytes bytes,
                    unsigned mtu, unsigned error) {
        output_.path_error(source, destination, protocol, bytes, mtu, error);
    }

    bool input(const Packet& packet, uint64_t now) {
        if (control_owner_ && packet.next == 17) {
            Datagram datagram;
            if (decode_udp(packet, datagram) && datagram.source == autoconf::dhcp6::server_port &&
                datagram.destination == autoconf::dhcp6::client_port) {
                if (!packet.source.unicast() || packet.destination.multicast())
                    return true;
                dirty_ = true;
                autoconf::dhcp6::Reply reply;
                if (autoconf::dhcp6::decode_reply(datagram.payload, client_.identity(), reply) ==
                    autoconf::dhcp6::Decode::okay)
                    client_.receive(reply, now, random());
                return true;
            }
        }
        return output_.input(packet, now);
    }

    bool send(const autoconf::dhcp6::Request& request) {
        uint8_t message[autoconf::dhcp6::maximum_message], udp[1240];
        const auto size = autoconf::dhcp6::encode(request, message, sizeof(message));
        Address source;
        if (!size || !configuration().source(dhcp_servers, source, now_))
            return false;
        const auto length =
            encode_udp(source, dhcp_servers, 546, 547, {message, size}, udp, sizeof(udp));
        return length && !engine_.send(source, dhcp_servers, 17, {udp, length}, now_);
    }

    bool change(const Lease* lease) {
        if (staging_)
            return false;
        pending_ = lease ? *lease : Lease{};
        if (client_.withdrawal_pending()) {
            // The lease only removes addresses. Keep the existing admitted
            // configuration and finish withdrawal without a replacement array.
            configuration().remove_if(Configuration::Origin::dhcp,
                                      [&](const Configuration::Local& local) {
                                          return !contains(pending_, local.address);
                                      });
            refused_ = false;
            staging_ = true;
            changed();
            return true;
        }
        Configuration candidate;
        refused_ = !candidate.copy_from(configuration());
        for (const auto& address : pending_.addresses) {
            if (now_ >= address.valid_until) {
                candidate.remove(address.address, Configuration::Origin::dhcp);
            } else if (!candidate.add(address.address, 128, Configuration::Origin::dhcp,
                                      address.preferred_until, address.valid_until, now_))
                refused_ = true;
        }
        staging_ = true;
        if (!refused_)
            configuration() = static_cast<Configuration&&>(candidate);
        changed();
        return true;
    }

    int send(Address source, Address destination, uint8_t protocol, Bytes bytes, uint64_t now) {
        const int result = engine_.send(source, destination, protocol, bytes, now);
        dirty_ |= engine_.needs_timer_scan();
        return result;
    }

    void receive(const internet::Ethernet& ethernet, uint64_t now) {
        now_ = now;
        engine_.receive(ethernet, now);
        dirty_ |= engine_.needs_timer_scan();
    }

    void receive_reassembled_error(Bytes bytes, uint64_t now) {
        engine_.receive_reassembled_error(bytes, now);
        dirty_ |= engine_.needs_timer_scan();
    }

    void tick(uint64_t now) {
        if (!dirty_ && now < next_ && !engine_.output_ready())
            return;
        now_ = now;
        engine_.tick(now);
        if (control_owner_) {
            client_.tick(*this, now);
            // Client entered publishing after change() returned. Complete only now,
            // never synchronously inside its call to change().
            complete();
            if (router_dns_.tick(now))
                if constexpr (requires { output_.router_dns(); })
                    output_.router_dns();
        }
        const auto engine = engine_.deadline(),
                   client = control_owner_ ? client_.deadline() : UINT64_MAX;
        next_ = engine < client ? engine : client;
        if (router_dns_.deadline() < next_)
            next_ = router_dns_.deadline();
        dirty_ = false;
    }

    uint64_t deadline() const {
        return dirty_ ? 0 : next_;
    }
};
}
