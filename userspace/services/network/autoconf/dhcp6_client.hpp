// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "dhcp6_lease.hpp"

namespace network::autoconf::dhcp6 {
enum class State {
    disabled,
    soliciting,
    selecting,
    requesting,
    publishing,
    bound,
    renewing,
    rebinding,
    informing,
    releasing,
    declining,
    cooling
};
enum class Mode { disabled, information, addresses };

/** One attachment's DHCPv6 client. Link supplies random(), send(Request) and
 * change(Lease*). change starts asynchronous DAD/publication; exactly one
 * complete() follows each accepted change. Prefixes/default routes are never
 * inferred from DHCP. All timestamps are absolute monotonic nanoseconds.
 * RFC 9915 multicast exchanges use the link-scoped All_DHCP_Relay_Agents_and_Servers
 * group; server DUID, not the source address, identifies a selected server. */
class Client {
    Identity identity_;
    Mode mode_{};
    State state_{};
    Lease active_, candidate_;
    Reply offer_;
    uint64_t due_ = never, started_{}, interval_{}, selection_end_ = never;
    unsigned attempts_{};
    uint32_t solicit_max_ = 3600, information_max_ = 3600;
    bool sent_{}, rapid_ = true, restart_ = true, withdrawing_{};
    configuration::Buffer<Address> declined_;
    uint64_t expiry_retry_ = 0;

    void begin(State state, uint64_t now, uint32_t random) {
        state_ = state;
        identity_.transaction = random & 0xffffff;
        started_ = due_ = now;
        interval_ = 0;
        attempts_ = 0;
        sent_ = false;
        selection_end_ = never;
        offer_ = {};
    }

    void bound(uint64_t now) {
        state_ = State::bound;
        const auto next = mode_ == Mode::information ? active_.information_until : active_.renew_at;
        due_ = next > now ? next : now + second;
    }

    uint64_t valid_deadline() const {
        uint64_t next = never;
        for (const auto& address : active_.addresses)
            if (address.valid_until < next)
                next = address.valid_until;
        return next;
    }

    static bool present(const Lease& lease, Address address) {
        for (const auto& entry : lease.addresses)
            if (entry.address == address)
                return true;
        return false;
    }

    bool declined(Address address) const {
        for (const auto& entry : declined_)
            if (entry == address)
                return true;
        return false;
    }

    bool prune(Lease& lease, uint64_t now, bool omit_declined = false) const {
        auto keep = [&](const AddressLease& address) {
            return now < address.valid_until && !(omit_declined && declined(address.address));
        };
        size_t remaining = 0;
        for (const auto& address : lease.addresses)
            remaining += keep(address);
        if (remaining == lease.addresses.size())
            return true;
        configuration::Buffer<AddressLease> retained;
        if (!retained.reserve(remaining))
            return false;
        for (const auto& address : lease.addresses)
            if (keep(address) && !retained.append(address))
                return false;
        return lease.addresses.replace(
            static_cast<configuration::Buffer<AddressLease>&&>(retained));
    }

    bool merge(Lease& lease, uint64_t now) const {
        auto omitted = [&](const AddressLease& address) {
            return now < address.valid_until && !present(lease, address.address);
        };
        size_t old = 0;
        for (const auto& address : active_.addresses)
            old += omitted(address);
        if (!old)
            return prune(lease, now);
        configuration::Buffer<AddressLease> retained;
        if (!retained.reserve(lease.addresses.size() + old))
            return false;
        for (const auto& address : lease.addresses)
            if (now < address.valid_until && !retained.append(address))
                return false;
        for (const auto& address : active_.addresses)
            if (omitted(address) && !retained.append(address))
                return false;
        return lease.addresses.replace(
            static_cast<configuration::Buffer<AddressLease>&&>(retained));
    }

    template <class Link> void retry(Link& link, uint64_t now, bool submitted) {
        if (!submitted) {
            due_ = now + second / 100;
            return;
        }
        sent_ = true;
        ++attempts_;
        const uint64_t initial =
            (state_ == State::renewing || state_ == State::rebinding) ? 10 * second : second;
        const uint64_t maximum = state_ == State::soliciting   ? uint64_t(solicit_max_) * second
                                 : state_ == State::informing  ? uint64_t(information_max_) * second
                                 : state_ == State::requesting ? 30 * second
                                                               : 600 * second;
        const uint64_t base = interval_ ? interval_ * 2 : initial;
        const uint64_t capped = base < maximum ? base : maximum;
        // Per-exchange RFC 9915 retransmission jitter, independent of CPU/time.
        interval_ = capped - capped / 10 + link.random() % (capped / 5 + 1);
        if (state_ == State::soliciting && attempts_ == 1)
            interval_ = initial + link.random() % (initial / 10 + 1);
        due_ = now + interval_;
    }

    bool request(uint64_t now, Request& out) const {
        out.identity = identity_;
        const auto elapsed = (now - started_) / (second / 100);
        out.elapsed = elapsed < UINT16_MAX ? elapsed : UINT16_MAX;
        out.message = state_ == State::soliciting   ? Message::solicit
                      : state_ == State::requesting ? Message::request
                      : state_ == State::renewing   ? Message::renew
                      : state_ == State::rebinding  ? Message::rebind
                      : state_ == State::informing  ? Message::information
                      : state_ == State::releasing  ? Message::release
                                                    : Message::decline;
        out.rapid_commit = state_ == State::soliciting && rapid_;
        if (state_ == State::soliciting || state_ == State::informing)
            return true;
        const auto& lease =
            state_ == State::requesting || state_ == State::declining ? candidate_ : active_;
        if (state_ != State::rebinding)
            out.server = lease.server;
        configuration::Buffer<Binding> bindings;
        if (!bindings.reserve(lease.addresses.size()))
            return false;
        for (const auto& address : lease.addresses) {
            const bool select =
                state_ == State::declining ? declined(address.address) : now < address.valid_until;
            // Hints carry zero lifetimes; the server determines grants.
            if (select && !bindings.append({address.address}))
                return false;
        }
        return out.addresses.replace(static_cast<configuration::Buffer<Binding>&&>(bindings));
    }

    template <class Link> bool send(Link& link, uint64_t now) const {
        Request outgoing;
        return request(now, outgoing) && link.send(outgoing);
    }

public:
    State state() const {
        return state_;
    }

    bool withdrawal_pending() const {
        return state_ == State::publishing && withdrawing_;
    }

    const Identity& identity() const {
        return identity_;
    }

    const Lease& lease() const {
        return active_;
    }

    Mode mode() const {
        return mode_;
    }

    /** Called after an old configuration has retired, not during live grants. */
    void configure(Mode mode, Duid duid, uint32_t iaid, uint64_t now, uint32_t random) {
        if (mode == mode_ && duid == identity_.client && iaid == identity_.iaid)
            return;
        *this = {};
        mode_ = mode;
        identity_.client = duid;
        identity_.iaid = iaid;
        if (mode != Mode::disabled && duid.valid()) {
            begin(mode == Mode::information ? State::informing : State::soliciting, now, random);
            due_ += random % second; // Initial desynchronization.
        }
    }

    bool renew(uint64_t now, uint32_t random) {
        if (mode_ == Mode::disabled || state_ == State::publishing || state_ == State::declining ||
            state_ == State::releasing)
            return false;
        restart_ = true;
        begin(mode_ == Mode::information ? State::informing
              : active_.addresses.size() ? State::renewing
                                         : State::soliciting,
              now, random);
        return true;
    }

    bool release(uint64_t now, uint32_t random) {
        if (mode_ == Mode::disabled || state_ == State::publishing || state_ == State::declining ||
            state_ == State::releasing)
            return false;
        restart_ = false;
        begin(State::releasing, now, random);
        return true;
    }

    uint64_t deadline() const {
        if (state_ == State::disabled || state_ == State::publishing)
            return due_;
        uint64_t next = due_;
        const auto expires = valid_deadline();
        const auto valid = expires < expiry_retry_ ? expiry_retry_ : expires;
        if (valid < next)
            next = valid;
        if (state_ == State::renewing && active_.rebind_at < next)
            next = active_.rebind_at;
        if (state_ == State::selecting && selection_end_ < next)
            next = selection_end_;
        return next;
    }

    /** Caller correlates XID/client DUID and checks IPv6/UDP/source scope. */
    void receive(const Reply& reply, uint64_t now, uint32_t random) {
        if (!sent_ || reply.status || !reply.server.valid())
            return;
        if ((state_ == State::soliciting || state_ == State::selecting) &&
            reply.message == Message::advertise && !reply.ia_status && reply.has_ia &&
            reply.addresses.size() &&
            reply.addresses.size() <= lease_binding_budget(identity_.client, reply.server)) {
            if (state_ == State::soliciting || reply.preference > offer_.preference)
                offer_ = reply;
            solicit_max_ = reply.solicit_max;
            state_ = State::selecting;
            if (selection_end_ == never)
                selection_end_ = started_ + second;
            if (offer_.preference == 255)
                selection_end_ = now;
            due_ = selection_end_;
            return;
        }
        const bool soliciting = state_ == State::soliciting || state_ == State::selecting;
        if (reply.message != Message::reply || (soliciting && (!rapid_ || !reply.rapid_commit)) ||
            (!soliciting && state_ != State::requesting && state_ != State::renewing &&
             state_ != State::rebinding && state_ != State::informing) ||
            (state_ == State::requesting && !(reply.server == candidate_.server)) ||
            (state_ == State::renewing && !(reply.server == active_.server)))
            return;
        if (mode_ == Mode::addresses && reply.has_ia && reply.ia_status == 3 &&
            (state_ == State::renewing || state_ == State::rebinding)) {
            if (active_.addresses.size() > lease_binding_budget(identity_.client, reply.server))
                return;
            candidate_ = active_;
            candidate_.server = reply.server;
            begin(State::requesting, now, random);
            return;
        }
        Lease lease;
        if (!make_lease(reply, mode_ == Mode::information, now, lease))
            return;
        if (mode_ == Mode::addresses) {
            // An omitted old address keeps its original lifetime; valid=0 in
            // this reply is an explicit withdrawal, not an omission.
            if (!merge(lease, now) ||
                lease.addresses.size() > lease_binding_budget(identity_.client, lease.server) ||
                (!lease.addresses.size() && !active_.addresses.size()))
                return;
        }
        candidate_ = static_cast<Lease&&>(lease);
        solicit_max_ = reply.solicit_max;
        information_max_ = reply.information_max;
        state_ = State::publishing;
        due_ = now; // tick submits publication once; complete owns the next transition.
        withdrawing_ = false;
    }

    /** Failed DAD returns the conflicting addresses. A generic admission
     * failure leaves existing grants intact. Unloading never guesses completion. */
    bool complete(bool accepted, configuration::Buffer<Address>&& duplicates, uint64_t now) {
        if (state_ != State::publishing || due_ != never || (accepted && duplicates.count))
            return false;
        for (const auto& address : duplicates)
            if (!present(candidate_, address))
                return false;
        if (withdrawing_) {
            if (!accepted)
                return false;
            active_ = static_cast<Lease&&>(candidate_);
            if (!restart_) {
                state_ = State::disabled;
                due_ = never;
            } else if (active_.addresses.size())
                bound(now);
            else {
                state_ = State::cooling;
                due_ = now + second;
            }
        } else if (accepted) {
            active_ = static_cast<Lease&&>(candidate_);
            // A binding that expired during DAD is already unusable. If
            // pruning cannot allocate, the expiry turn will retry retirement.
            (void)prune(active_, now);
            if (active_.addresses.size() || mode_ == Mode::information)
                bound(now);
            else {
                state_ = State::cooling;
                due_ = now + second;
            }
        } else if (duplicates.count) {
            declined_ = static_cast<configuration::Buffer<Address>&&>(duplicates);
            state_ = State::declining;
            started_ = due_ = now;
            attempts_ = 0;
            sent_ = false;
        } else {
            candidate_ = {};
            if (active_.addresses.size() || mode_ == Mode::information)
                bound(now);
            else {
                state_ = State::cooling;
                due_ = now + second;
            }
        }
        return true;
    }

    template <class Link> void tick(Link& link, uint64_t now) {
        if (now < deadline() || state_ == State::disabled)
            return;
        if (state_ == State::publishing) {
            if (due_ != never)
                due_ = link.change(&candidate_) ? never : now + second / 100;
            return;
        }
        if (now >= expiry_retry_ && now >= valid_deadline()) {
            candidate_ = active_;
            if (!prune(candidate_, now)) {
                expiry_retry_ = now + second / 100;
                return;
            }
            expiry_retry_ = 0;
            withdrawing_ = true;
            state_ = State::publishing;
            due_ = link.change(&candidate_) ? never : now + second / 100;
            return;
        }
        if (state_ == State::cooling)
            begin(mode_ == Mode::information ? State::informing : State::soliciting, now,
                  link.random());
        if (state_ == State::bound)
            begin(mode_ == Mode::information ? State::informing : State::renewing, now,
                  link.random());
        if (state_ == State::renewing && now >= active_.rebind_at)
            begin(State::rebinding, now, link.random());
        if (state_ == State::selecting) {
            Lease lease;
            auto selected = offer_;
            selected.message = Message::reply;
            if (!make_lease(selected, false, now, lease) || !prune(lease, now) ||
                !lease.addresses.size()) {
                begin(State::soliciting, now, link.random());
            } else {
                candidate_ = static_cast<Lease&&>(lease);
                begin(State::requesting, now, link.random());
            }
        }
        if (state_ == State::requesting && attempts_ >= 10)
            begin(State::soliciting, now, link.random());
        if (state_ == State::releasing || state_ == State::declining) {
            const bool decline = state_ == State::declining;
            const bool done = !active_.addresses.size() && !decline;
            if (!attempts_ && !sent_ && decline) {
                identity_.transaction = link.random() & 0xffffff;
                sent_ = true; // Fix exchange identity even while the link is backpressured.
            }
            if (!done && attempts_ < 3 && now - started_ < 10 * second) {
                retry(link, now, send(link, now));
                if (attempts_ < 3)
                    return;
            }
            // A rejected tentative candidate was never published. A duplicate
            // renewal grant is withdrawn if it also names an existing address.
            Lease retained = decline ? active_ : Lease{};
            if (decline && !prune(retained, now, true)) {
                due_ = now + second / 100;
                return;
            }
            candidate_ = static_cast<Lease&&>(retained);
            declined_.clear();
            withdrawing_ = true;
            state_ = State::publishing;
            due_ = link.change(&candidate_) ? never : now + second / 100;
            return;
        }
        retry(link, now, send(link, now));
    }
};
}
