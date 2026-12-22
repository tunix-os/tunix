// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "dhcp4_lease.hpp"

namespace network::autoconf::dhcp4 {
inline constexpr uint64_t second = 1000000000;
inline constexpr uint64_t never = UINT64_MAX;

enum class State : uint32_t {
    disabled,
    discovering,
    requesting,
    probing,
    publishing,
    bound,
    renewing,
    rebinding,
    declining,
    releasing,
    withdrawing,
    cooling
};

/** One owner and attachment. The adapter provides send(Request, next-hop MAC),
 * arp(address, announce), change(Lease*) and random(). Accepted sends have
 * entered the link SQ. Publication replies asynchronously through complete().
 * All time values are absolute monotonic nanoseconds.
 */
class Client {
    Identity identity_{};
    State state_{};
    Lease active_{}, candidate_{};
    Mac active_hop_{}, candidate_hop_{};
    uint32_t offer_{}, server_{};
    uint64_t due_ = never, started_{}, sent_{}, give_up_{};
    unsigned retries_{}, probes_{}, announcements_{}, conflicts_{};
    bool requested_{}, conflict_{}, restart_ = true, enabled_{};

    bool retiring() const {
        return state_ == State::declining || state_ == State::releasing ||
               state_ == State::withdrawing;
    }

    void begin(State state, uint64_t now, uint32_t xid) {
        state_ = state;
        identity_.xid = xid;
        started_ = due_ = now;
        requested_ = false;
        retries_ = 0;
    }

    void cool(uint64_t now, uint64_t delay) {
        state_ = State::cooling;
        due_ = now + delay;
    }

    void bound(uint64_t now) {
        state_ = State::bound;
        due_ = active_.renew_at > now ? active_.renew_at : now + second;
    }

    template <class Link>
    bool send(Link& link, Exchange exchange, uint32_t address, uint32_t server, Mac hop,
              uint64_t now) {
        const auto elapsed = (now - started_) / second;
        return link.send({identity_, exchange, address, server,
                          uint16_t(elapsed < UINT16_MAX ? elapsed : UINT16_MAX)},
                         hop);
    }

    template <class Link> void retry(Link& link, uint64_t now, bool accepted) {
        if (!accepted) {
            due_ = now + 10000000;
            return;
        }
        if (state_ == State::renewing || state_ == State::rebinding) {
            const auto end = state_ == State::renewing ? active_.rebind_at : active_.expires_at;
            const auto half = (end - now) / 2;
            due_ = half > 60 * second ? now + half : now + 60 * second;
            return;
        }
        const unsigned shift = retries_ < 4 ? retries_++ : 4;
        const uint64_t jitter = link.random() % (2 * second + 1);
        due_ = now + ((4ull << shift) - 1) * second + jitter;
    }

public:
    State state() const {
        return state_;
    }

    const Lease& lease() const {
        return active_;
    }

    const Identity& identity() const {
        return identity_;
    }

    uint64_t deadline() const {
        if (!active_.address || state_ == State::withdrawing || state_ == State::publishing)
            return due_;
        const auto lease_due = state_ == State::renewing ? active_.rebind_at : active_.expires_at;
        return due_ < lease_due ? due_ : lease_due;
    }

    /** Called at a configuration boundary, after any revoked route is withdrawn. */
    void configure(bool enabled, Mac mac, uint64_t now, uint32_t xid) {
        if (enabled == enabled_)
            return;
        *this = {};
        enabled_ = enabled;
        identity_.mac = mac;
        if (enabled)
            begin(State::discovering, now, xid);
    }

    bool renew(uint64_t now, uint32_t xid) {
        if (!enabled_ || state_ == State::publishing || retiring())
            return false;
        restart_ = true;
        begin(active_.address ? State::renewing : State::discovering, now, xid);
        return true;
    }

    bool release(uint64_t now, uint32_t xid) {
        if (!enabled_ || state_ == State::publishing || retiring())
            return false;
        restart_ = false;
        begin(State::releasing, now, xid);
        give_up_ = now + second;
        return true;
    }

    /** Caller already checked Ethernet destination, transport and transaction ID. */
    void receive(const Reply& reply, Mac hop, uint64_t now, uint32_t random) {
        if (state_ == State::discovering && requested_ && reply.message == Message::offer &&
            reply.lifetime) {
            offer_ = reply.address;
            server_ = reply.server;
            begin(State::requesting, now, identity_.xid);
            give_up_ = now + 32 * second;
            return;
        }
        const bool renewing = state_ == State::renewing || state_ == State::rebinding;
        if ((!renewing && state_ != State::requesting) || !requested_ ||
            (state_ == State::requesting && (now >= give_up_ || reply.server != server_)) ||
            (renewing && now >= active_.expires_at) ||
            (state_ == State::renewing && reply.server != active_.server))
            return;
        if (reply.message == Message::nak) {
            if (active_.address) {
                state_ = State::withdrawing;
                due_ = now;
            } else {
                cool(now, second + random % second);
            }
            return;
        }
        if (!make_lease(reply, renewing ? active_.address : offer_, renewing, sent_, now,
                        candidate_))
            return;
        candidate_hop_ = hop;
        probes_ = 0;
        conflict_ = false;
        state_ = State::probing;
        // Renewal of the address already owned by this client needs no new ACD.
        due_ = renewing ? now : now + random % second;
    }

    void observe_arp(const internet::Arp& arp, uint64_t now) {
        if (arp.sender == identity_.mac || state_ == State::publishing ||
            state_ == State::withdrawing || state_ == State::releasing ||
            state_ == State::declining)
            return;
        if (state_ == State::probing && !active_.address &&
            (arp.sender_ip == candidate_.address ||
             (!arp.sender_ip && arp.operation == 1 && arp.target_ip == candidate_.address))) {
            conflict_ = true;
            due_ = now;
        } else if (active_.address && arp.sender_ip == active_.address) {
            candidate_ = active_;
            state_ = State::declining;
            give_up_ = now + second;
            due_ = now;
        }
    }

    /** Exactly one response for each accepted change. A rejected new lease leaves
     * the old publication intact. A withdrawal must always succeed. */
    bool complete(bool accepted, uint64_t now) {
        if (state_ == State::withdrawing && due_ == never) {
            if (!accepted)
                return false;
            active_ = {};
            announcements_ = 0;
            if (restart_)
                cool(now, conflicts_ ? (conflicts_ >= 10 ? 60 : 10) * second : second);
            else {
                state_ = State::disabled;
                due_ = never;
            }
        } else if (state_ == State::publishing) {
            if (accepted) {
                announcements_ = active_.address ? 0 : 2;
                active_ = candidate_;
                active_hop_ = candidate_hop_;
                bound(now);
                if (announcements_)
                    due_ = now;
            } else if (active_.address)
                bound(now);
            else
                cool(now, 4 * second);
        } else
            return false;
        return true;
    }

    template <class Link> void tick(Link& link, uint64_t now) {
        if (now < deadline() || state_ == State::disabled || state_ == State::publishing)
            return;
        if (active_.address && active_.phase(now) == LeasePhase::expired &&
            state_ != State::withdrawing) {
            state_ = State::withdrawing;
            due_ = now;
        }
        if (state_ == State::cooling || (state_ == State::requesting && now >= give_up_))
            begin(State::discovering, now, link.random());
        if (state_ == State::bound) {
            if (announcements_) {
                if (link.arp(active_.address, true)) {
                    --announcements_;
                    due_ = announcements_ ? now + 2 * second : active_.renew_at;
                } else
                    due_ = now + 10000000;
                return;
            }
            begin(State::renewing, now, link.random());
        }
        if (state_ == State::renewing && now >= active_.rebind_at) {
            state_ = State::rebinding;
            due_ = now;
        }

        switch (state_) {
        case State::discovering:
        case State::requesting:
        case State::renewing:
        case State::rebinding: {
            const bool discovery = state_ == State::discovering;
            const bool selection = state_ == State::requesting;
            const bool renewal = state_ == State::renewing;
            const auto exchange = discovery   ? Exchange::discover
                                  : selection ? Exchange::select
                                  : renewal   ? Exchange::renew
                                              : Exchange::rebind;
            const auto address = discovery ? 0 : selection ? offer_ : active_.address;
            const auto server = selection ? server_ : renewal ? active_.server : 0;
            const bool accepted = send(link, exchange, address, server, active_hop_, now);
            if (accepted && !requested_) {
                sent_ = now;
                requested_ = true;
            }
            retry(link, now, accepted);
            break;
        }
        case State::probing:
            if (candidate_.phase(now) == LeasePhase::expired) {
                if (active_.address)
                    bound(now);
                else
                    cool(now, second);
            } else if (conflict_) {
                state_ = State::declining;
                give_up_ = now + second;
                due_ = now;
            } else if (!active_.address && probes_ < 3) {
                if (link.arp(candidate_.address, false)) {
                    ++probes_;
                    due_ = now + (probes_ == 3 ? 2 * second : second + link.random() % second);
                } else
                    due_ = now + 10000000;
            } else if (link.change(&candidate_)) {
                state_ = State::publishing;
                due_ = never;
            } else
                due_ = now + 10000000;
            break;
        case State::declining:
            if (now >= give_up_ ||
                send(link, Exchange::decline, candidate_.address, candidate_.server, {}, now)) {
                if (conflicts_ < 10)
                    ++conflicts_;
                if (active_.address) {
                    state_ = State::withdrawing;
                    due_ = now;
                } else
                    cool(now, (conflicts_ >= 10 ? 60 : 10) * second);
            } else
                due_ = now + 10000000;
            break;
        case State::releasing:
            if (!active_.address || now >= give_up_ ||
                send(link, Exchange::release, active_.address, active_.server, active_hop_, now)) {
                state_ = State::withdrawing;
                due_ = now;
            } else
                due_ = now + 10000000;
            break;
        case State::withdrawing:
            if (due_ != never)
                due_ = link.change(nullptr) ? never : now + 10000000;
            break;
        default:
            break;
        }
        if (state_ == State::requesting && give_up_ < due_)
            due_ = give_up_;
    }
};
}
