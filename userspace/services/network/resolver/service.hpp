#pragma once
#include "policy.hpp"
#include "../socket_table.hpp"
#include <poll.h>

namespace network::resolver {
/** Descriptor adapter on an existing socket owner. CREATE reserves private
 * state; its ACK begins lookup after kernel FD publication. Result offers retain
 * their bytes across failed copyout. Final RELEASE detaches a value identity;
 * pending jobs and protocol orphans retain their own retirement accounting.
 */
template <class Backend> class Service {
    struct Session {
        bool published{}, complete{}, consumed{}, dirty{};
        uint64_t endpoint{}, cookie{}, provider{}, sequence{}, completed_at{};
        Session *next{}, *previous{}, *hash_next{}, *work_next{}, *work_previous{};
        uint64_t offer{}, request{}, last_offer{}, last_request{};
        socket::Operation offered{}, last_finish{};
        tunix_resolve_query query{};
        tunix_resolve_result result{};
        tunix_resolve_addresses_result addresses{};
        unsigned page_offset{};

        struct Leg {
            bool done{};
            Resolution reason = Resolution::server_failure;
            AnswerKind kind = AnswerKind::nodata;
            Name canonical;
            AddressList bytes;
        } legs[2];

        // Frozen request policy, not references into the mutable publication.
        SearchCandidates<6> candidates;
        uint64_t masks[7]{}, deadline{};
        unsigned candidate{}, next_candidate{};
        bool scoped[7]{}, used_scope{};
        bool advance{};
        Lookup frozen;
    };
    socket::SocketTable<Session, &Session::endpoint> sessions_;
    Session *work_head_{}, *work_tail_{};

    Backend& backend_;
    Policy& policy_;
    Owner<Backend> owner_;
    tunix_dns_config config_{};
    uint32_t learned_sources_[8]{};
    Server endpoints_[8]{};
    bool stopped_{};
    uint64_t now_{}, route_epoch_ = 1;

    bool queued(const Session& s) const {
        return s.work_previous || work_head_ == &s;
    }

    void queue(Session& s) {
        if (queued(s))
            return;
        s.work_previous = work_tail_;
        (work_tail_ ? work_tail_->work_next : work_head_) = &s;
        work_tail_ = &s;
    }

    void unlink(Session& s) {
        if (!queued(s))
            return;
        (s.work_previous ? s.work_previous->work_next : work_head_) = s.work_next;
        (s.work_next ? s.work_next->work_previous : work_tail_) = s.work_previous;
        s.work_previous = s.work_next = nullptr;
    }

    void retire(Session& s) {
        unlink(s);
        owner_.detach(s.endpoint);
        sessions_.remove(s);
    }

    void complete(Session& s) {
        s.completed_at = now_;
        s.complete = s.dirty = true;
        queue(s);
    }

    static bool paged(const Session& s) { return s.query.flags & TUNIX_RESOLVE_PAGED; }

    static bool name(const tunix_resolve_query& q, Name& out) {
        if (q.version != TUNIX_RESOLVE_VERSION || q.size != sizeof(q) ||
            (q.flags & ~(TUNIX_RESOLVE_NONBLOCK | TUNIX_RESOLVE_SEARCH | TUNIX_RESOLVE_PAGED)) ||
            ((q.flags & TUNIX_RESOLVE_PAGED) && q.type != TU_RESOLVE_A &&
             q.type != TU_RESOLVE_AAAA && q.type != TU_RESOLVE_ADDRESSES) || !q.name_bytes ||
            q.name_bytes > 255 ||
            (q.type != 1 && q.type != 5 && q.type != 12 && q.type != 28 &&
             q.type != TU_RESOLVE_ADDRESSES) ||
            q.deadline_ns == UINT64_MAX)
            return false;
        // Public names are uncompressed. Checking label boundaries separately
        // prevents decode() from accepting a pointer into this request's buffer.
        unsigned at = 0;
        while (at < q.name_bytes) {
            const unsigned n = q.name[at++];
            if (n > 63 || n > q.name_bytes - at)
                return false;
            if (!n) {
                if (at != q.name_bytes)
                    return false;
                size_t offset = 0;
                return Name::decode(q.name, q.name_bytes, offset, out) && offset == q.name_bytes;
            }
            at += n;
        }
        return false;
    }

    void refresh() {
        if (config_.generation == policy_.revision())
            return;
        policy_.effective(config_, learned_sources_, endpoints_);
        const auto& c = config_;
        if (!owner_.configure_work({c.jobs_per_turn, c.events_per_turn}) ||
            !owner_.configure_pending(
                {c.groups, c.waiters, 2, c.scan_steps, c.completions, c.stops}) ||
            !owner_.configure_cache(
                {c.cache_entries, c.reclaim_steps, c.cache_bytes, c.positive_ttl, c.negative_ttl}))
            backend_.fatal();
    }

    void result(Session& s, unsigned status, const Answer* a = nullptr) {
        if (s.query.type == TU_RESOLVE_ADDRESSES || paged(s)) {
            s.addresses = {};
            s.addresses.version = TUNIX_RESOLVE_VERSION;
            s.addresses.size = sizeof(s.addresses);
            s.addresses.status = status;
            if (a) {
                auto& r = s.addresses;
                r.kind = a->kind == AnswerKind::positive ? TU_RESOLVE_POSITIVE
                       : a->kind == AnswerKind::nodata ? TU_RESOLVE_NODATA : TU_RESOLVE_NXDOMAIN;
                r.queried_bytes = a->queried.size();
                r.canonical_bytes = a->canonical.size();
                memcpy(r.queried, a->queried.data(), r.queried_bytes);
                memcpy(r.canonical, a->canonical.data(), r.canonical_bytes);
                r.count = a->count;
                s.legs[a->type == Type::a].bytes = a->addresses;
            } else
                for (auto& leg : s.legs)
                    leg.bytes.clear();
            complete(s);
            return;
        }
        auto& r = s.result;
        r = {};
        r.version = TUNIX_RESOLVE_VERSION;
        r.size = sizeof(r);
        r.status = status;
        r.type = s.query.type;
        if (a) {
            r.kind = a->kind == AnswerKind::positive ? TU_RESOLVE_POSITIVE
                     : a->kind == AnswerKind::nodata ? TU_RESOLVE_NODATA
                                                     : TU_RESOLVE_NXDOMAIN;
            r.ttl = a->ttl;
            r.aliases = a->aliases;
            r.canonical_bytes = a->canonical.size();
            memcpy(r.canonical, a->canonical.data(), r.canonical_bytes);
            if (a->type == Type::a || a->type == Type::aaaa) {
                if (a->count > TUNIX_RESOLVE_ADDRESSES) {
                    result(s, TU_RESOLVE_RESOURCE);
                    return;
                }
                r.addresses_count = a->count;
                for (unsigned i = 0; i < a->count; ++i)
                    memcpy(r.addresses[i], a->addresses[i], a->type == Type::a ? 4 : 16);
            } else {
                r.targets_count = a->count;
                for (unsigned i = 0; i < a->count; ++i) {
                    r.targets_bytes[i] = a->targets[i].size();
                    memcpy(r.targets[i], a->targets[i].data(), r.targets_bytes[i]);
                }
            }
        }
        complete(s);
    }

    void submit(Session& s, uint64_t now) {
        if (stopped_) {
            result(s, TU_RESOLVE_STOPPED);
            return;
        }
        if (now >= s.deadline) {
            result(s, TU_RESOLVE_TIMEOUT);
            return;
        }
        Lookup l = s.frozen;
        l.key.name = *s.candidates.candidate(s.candidate);
        s.used_scope |= s.scoped[s.candidate];
        const auto mask = s.masks[s.candidate];
        if (!mask) {
            result(s, TU_RESOLVE_UNAVAILABLE);
            return;
        }
        const auto count = s.frozen.servers.size();
        if (mask != ((uint64_t(1) << count) - 1)) {
            configuration::Buffer<Server> selected;
            for (size_t i = 0; i < count; ++i)
                if ((mask & (uint64_t(1) << i)) && !selected.append(s.frozen.servers[i])) {
                    result(s, TU_RESOLVE_RESOURCE);
                    return;
                }
            if (!l.servers.replace(static_cast<configuration::Buffer<Server>&&>(selected))) {
                result(s, TU_RESOLVE_RESOURCE);
                return;
            }
        }
        if (s.query.type != TU_RESOLVE_ADDRESSES) {
            const auto admitted = owner_.admit(l, {s.endpoint, s.candidate + 1, s.deadline}, now);
            if (admitted.status == Admission::expired)
                result(s, TU_RESOLVE_TIMEOUT);
            else if (admitted.status != Admission::created && admitted.status != Admission::joined)
                result(s, TU_RESOLVE_RESOURCE);
            return;
        }
        for (unsigned i = 0; i < 2; ++i) {
            s.legs[i] = {};
            l.key.type = i ? Type::a : Type::aaaa;
            const auto admitted =
                owner_.admit(l, {s.endpoint, s.candidate * 2 + i + 1, s.deadline}, now);
            if (admitted.status != Admission::created && admitted.status != Admission::joined) {
                s.legs[i].done = true;
                s.legs[i].reason = admitted.status == Admission::expired ? Resolution::timeout
                                                                         : Resolution::capacity;
            }
        }
        if (s.legs[0].done && s.legs[1].done)
            complete_addresses(s);
    }

    void begin(Session& s, uint64_t now) {
        refresh();
        Name original;
        if (!name(s.query, original))
            backend_.fatal();
        const auto& c = config_;
        Name suffixes[6];
        unsigned count = 0;
        for (unsigned i = 0; i < c.domain_count; ++i)
            if (c.domains[i].flags & TUNIX_DNS_DOMAIN_SEARCH) {
                size_t at = 0;
                if (count == 6 || !Name::decode(c.domains[i].name, c.domains[i].name_bytes, at,
                                                suffixes[count++]))
                    backend_.fatal();
            }
        if (!s.candidates.prepare(original, suffixes, count, c.ndots,
                                  s.query.flags & TUNIX_RESOLVE_SEARCH))
            backend_.fatal();
        s.candidate = 0;
        s.advance = false;
        for (unsigned i = 0; i < s.candidates.count(); ++i)
            s.masks[i] = Policy::select(c, *s.candidates.candidate(i), &s.scoped[i]);
        auto& l = s.frozen;
        l.key.view = {s.provider, route_epoch_, c.generation};
        l.key.policy = c.generation;
        l.key.type = Type(s.query.type);
        if (!l.servers.replace(endpoints_, c.count)) {
            result(s, TU_RESOLVE_RESOURCE);
            return;
        }
        l.retry = {c.timeout_ns,      c.retry_ns, c.retry_cap_ns,
                   c.backpressure_ns, c.rounds,   c.udp_payload};
        l.selection = {c.aliases, c.addresses, c.targets};
        s.deadline = c.timeout_ns >= UINT64_MAX - now ? UINT64_MAX - 1 : now + c.timeout_ns;
        if (s.query.deadline_ns && s.query.deadline_ns < s.deadline)
            s.deadline = s.query.deadline_ns;
        submit(s, now);
    }

    bool advance_negative(Session& s) {
        auto next = s.candidate + 1;
        while (next < s.candidates.count() && s.used_scope && !s.scoped[next])
            ++next;
        if (next == s.candidates.count())
            return false;
        s.next_candidate = next;
        s.advance = true;
        queue(s);
        return true;
    }

    static unsigned failure(Resolution reason) {
        return reason == Resolution::timeout     ? TU_RESOLVE_TIMEOUT
               : reason == Resolution::capacity  ? TU_RESOLVE_RESOURCE
               : reason == Resolution::cancelled ? TU_RESOLVE_CANCELLED
               : reason == Resolution::stopped   ? TU_RESOLVE_STOPPED
                                                 : TU_RESOLVE_FAILURE;
    }

    void complete_addresses(Session& s) {
        const bool positive[2]{s.legs[0].reason == Resolution::answer &&
                                   s.legs[0].kind == AnswerKind::positive && s.legs[0].bytes.size(),
                               s.legs[1].reason == Resolution::answer &&
                                   s.legs[1].kind == AnswerKind::positive && s.legs[1].bytes.size()};
        if (!positive[0] && !positive[1]) {
            for (const auto& leg : s.legs)
                if (leg.reason != Resolution::answer) {
                    result(s, failure(leg.reason));
                    return;
                }
            if (advance_negative(s))
                return;
        }
        if (positive[0] && positive[1] && s.legs[0].canonical != s.legs[1].canonical) {
            result(s, TU_RESOLVE_FAILURE);
            return;
        }
        auto& r = s.addresses;
        r = {};
        r.version = TUNIX_RESOLVE_VERSION;
        r.size = sizeof(r);
        r.status = TU_RESOLVE_SUCCESS;
        r.kind = positive[0] || positive[1] ? TU_RESOLVE_POSITIVE
                                            : (s.legs[0].kind == AnswerKind::nxdomain &&
                                                       s.legs[1].kind == AnswerKind::nxdomain
                                                   ? TU_RESOLVE_NXDOMAIN
                                                   : TU_RESOLVE_NODATA);
        const auto& queried = *s.candidates.candidate(s.candidate);
        r.queried_bytes = queried.size();
        memcpy(r.queried, queried.data(), queried.size());
        const auto& canonical = positive[0]   ? s.legs[0].canonical
                                : positive[1] ? s.legs[1].canonical
                                              : queried;
        r.canonical_bytes = canonical.size();
        memcpy(r.canonical, canonical.data(), canonical.size());
        for (unsigned family = 0; family < 2; ++family)
            if (positive[family]) {
                const auto& leg = s.legs[family];
                if (paged(s)) {
                    r.count += leg.bytes.size();
                    continue;
                }
                for (unsigned i = 0; i < leg.bytes.size(); ++i) {
                    if (!family)
                        r.ipv6 |= uint64_t(1) << r.count;
                    memcpy(r.addresses[r.count++], leg.bytes[i], 16);
                }
            }
        complete(s);
    }

    static unsigned page_count(const Session& s) {
        const auto left = s.addresses.count - s.page_offset;
        return left < TUNIX_RESOLVE_PAGE_ADDRESSES ? left : TUNIX_RESOLVE_PAGE_ADDRESSES;
    }

    static void page(const Session& s, void* output) {
        const auto& r = s.addresses;
        tunix_resolve_address_page result{TUNIX_RESOLVE_VERSION, sizeof(result), r.status, r.kind,
            r.count, r.status == TU_RESOLVE_SUCCESS ? s.legs[0].bytes.size() : 0,
            s.page_offset, page_count(s), r.canonical_bytes, r.queried_bytes, {}, {}, {}};
        memcpy(result.canonical, r.canonical, r.canonical_bytes);
        memcpy(result.queried, r.queried, r.queried_bytes);
        for (unsigned i = 0; i < result.count; ++i) {
            const auto index = s.page_offset + i;
            const bool v6 = index < result.ipv6_total;
            memcpy(result.addresses[i], s.legs[!v6].bytes[v6 ? index : index - result.ipv6_total], 16);
        }
        memcpy(output, &result, sizeof(result));
    }

    bool offer(Session& s, socket::Message& m, socket::Operation op) {
        if (s.offer)
            return false;
        const auto token = backend_.token();
        if (!token)
            return false;
        s.offer = token;
        s.request = m.request.request;
        s.offered = op;
        m.reply.outcome = socket::Outcome::offered;
        m.reply.token = token;
        return true;
    }

    void state(Session& s, socket::Message& m) {
        if (s.sequence == UINT64_MAX)
            backend_.fatal();
        s.dirty = false;
        if (!s.advance)
            unlink(s);
        m.state_endpoint = s.endpoint;
        m.state_sequence = ++s.sequence;
        m.readiness = s.published && s.complete ? POLLIN : 0;
    }

public:
    /** Cold CREATE routing only. Equivalent canonical questions reach one owner,
     * so cache/coalescing work across applications. Type is deliberately omitted
     * for name-wide NXDOMAIN reuse; policy/provider separation stays in LookupKey.
     * A bucket is placement, never authority or a CPU-affinity request.
     */
    static uint64_t placement(const tunix_resolve_query& query, uint64_t seed) {
        Name canonical;
        uint64_t hash = seed ^ 14695981039346656037ull;
        if (name(query, canonical))
            for (unsigned i = 0; i < canonical.size(); ++i)
                hash = (hash ^ canonical.data()[i]) * 1099511628211ull;
        return hash;
    }

    Service(Backend& b, Policy& p) : backend_(b), policy_(p), owner_(b, b.random()) {
        refresh();
    }

    ~Service() {
        // The enclosing worker drains jobs and protocol orphans first.
        while (auto* s = sessions_.first())
            sessions_.remove(*s);
    }

    bool contains(uint64_t id) {
        return sessions_.find(id);
    }

    bool observe(const socket::Message& m) {
        return !owner_.drained() && owner_.observe(m);
    }

    /** Copied trusted broker messages only; app pointers never enter this layer. */
    void request(socket::Message& m, uint64_t now) {
        now_ = now;
        using Op = socket::Operation;
        const auto r = m.request;
        m.reply = {socket::version,
                   r.operation,
                   socket::Outcome::completed,
                   r.request,
                   r.endpoint,
                   r.incarnation,
                   r.cookie,
                   0,
                   0,
                   0,
                   0};
        m.readiness = m.state_endpoint = m.state_sequence = 0;
        Session* s = sessions_.find(r.endpoint);
        int error = 0;
        if (r.abi_version != socket::version || r.flags || r.reserved || !r.request || !r.cookie ||
            !r.incarnation)
            error = EINVAL;
        else if (r.operation == Op::create) {
            tunix_resolve_query query{};
            Name parsed;
            if (r.endpoint || r.argument[1] ||
                r.payload_bytes != sizeof(query))
                error = EINVAL;
            else {
                memcpy(&query, m.data, sizeof(query));
                const auto kind = query.flags & TUNIX_RESOLVE_PAGED ? socket::resolver_paged_kind
                                : query.type == TU_RESOLVE_ADDRESSES ? 4u : 3u;
                if (!name(query, parsed) || r.argument[0] != kind)
                    error = EINVAL;
            }
            if (!error) {
                // CREATE is fetched once for a nonrecycled kernel cookie.
                // Provider endpoint identity remains independent of that cookie.
                const auto id = backend_.endpoint();
                if (!id)
                    error = EOVERFLOW;
                else if (!(s = sessions_.create(id)))
                    error = ENOBUFS;
                else {
                    s->query = query;
                    s->cookie = r.cookie;
                    s->provider = r.incarnation;
                    if (!offer(*s, m, Op::create)) {
                        retire(*s);
                        s = nullptr;
                        error = EOVERFLOW;
                    } else
                        m.reply.result = s->endpoint;
                }
            }
        } else if (!s || s->cookie != r.cookie || s->provider != r.incarnation)
            error = EBADF;
        else if (r.operation == Op::release) {
            if (r.argument[0] || r.argument[1] || r.payload_bytes)
                error = EINVAL;
            else {
                retire(*s);
                s = nullptr;
            }
        } else if (r.operation == Op::acknowledge || r.operation == Op::cancel) {
            if (r.payload_bytes || !r.argument[0] || !r.argument[1])
                error = EINVAL;
            else if (r.argument[0] == s->last_request && r.argument[1] == s->last_offer &&
                     r.operation == s->last_finish) {
            } else if (!s->offer || s->request != r.argument[0] || s->offer != r.argument[1])
                error = EINVAL;
            else {
                const bool commit = r.operation == Op::acknowledge;
                const auto offered = s->offered;
                s->last_request = s->request;
                s->last_offer = s->offer;
                s->last_finish = r.operation;
                s->offer = s->request = 0;
                if (offered == Op::create) {
                    if (commit) {
                        s->published = true;
                        begin(*s, now);
                    } else {
                        retire(*s);
                        s = nullptr;
                    }
                } else if (commit) {
                    if (paged(*s)) {
                        s->page_offset += page_count(*s);
                        s->consumed = s->page_offset == s->addresses.count;
                        if (s->consumed)
                            for (auto& leg : s->legs)
                                leg.bytes.clear();
                    } else
                        s->consumed = true;
                }
            }
        } else if (!s->published)
            error = EAGAIN;
        else if (r.operation == Op::receive) {
            const bool coupled = s->query.type == TU_RESOLVE_ADDRESSES;
            const auto size = paged(*s) ? sizeof(tunix_resolve_address_page)
                            : coupled ? sizeof(s->addresses) : sizeof(s->result);
            if (r.payload_bytes || r.argument[1] != 1 || r.argument[0] != size)
                error = EINVAL;
            else if (!s->complete)
                error = EAGAIN;
            else if (!s->consumed) {
                if (!offer(*s, m, Op::receive))
                    error = EBUSY;
                else {
                    const socket::Datagram d{{}, uint32_t(size), 0};
                    memcpy(m.data, &d, sizeof(d));
                    if (paged(*s))
                        page(*s, m.data + sizeof(d));
                    else if (coupled)
                        memcpy(m.data + sizeof(d), &s->addresses, size);
                    else {
                        memcpy(m.data + sizeof(d), &s->result, size);
                        auto& returned =
                            *reinterpret_cast<tunix_resolve_result*>(m.data + sizeof(d));
                        const auto elapsed = now >= s->completed_at
                                                 ? (now - s->completed_at) / 1000000000
                                                 : UINT64_MAX;
                        returned.ttl =
                            elapsed < returned.ttl ? returned.ttl - uint32_t(elapsed) : 0;
                    }
                    m.reply.result = size;
                    m.reply.payload_bytes = sizeof(d) + size;
                }
            }
        } else
            error = ENOTSUP;
        m.reply.error = error;
        if (s)
            state(*s, m);
    }

    void reply(uint64_t client, uint64_t request, Resolution reason, const Answer* answer) {
        auto* s = sessions_.find(client);
        if (!s)
            return;
        if (s->query.type == TU_RESOLVE_ADDRESSES) {
            const auto base = s->candidate * 2 + 1;
            if (request < base || request > base + 1)
                return;
            auto& leg = s->legs[request - base];
            if (leg.done)
                backend_.fatal();
            leg.done = true;
            leg.reason = reason;
            if (answer) {
                leg.kind = answer->kind;
                leg.canonical = answer->canonical;
                if (leg.kind == AnswerKind::positive) {
                    if (answer->type != (request == base ? Type::aaaa : Type::a))
                        backend_.fatal();
                    if (!paged(*s) && answer->count > TUNIX_RESOLVE_ADDRESSES)
                        leg.reason = Resolution::capacity;
                    else
                        leg.bytes = answer->addresses;
                }
            }
            if (s->legs[0].done && s->legs[1].done)
                complete_addresses(*s);
            return;
        }
        if (request != s->candidate + 1)
            return;
        if (reason == Resolution::answer && answer && answer->kind != AnswerKind::positive &&
            advance_negative(*s))
            return;
        const unsigned status = reason == Resolution::answer      ? TU_RESOLVE_SUCCESS
                                : reason == Resolution::timeout   ? TU_RESOLVE_TIMEOUT
                                : reason == Resolution::capacity  ? TU_RESOLVE_RESOURCE
                                : reason == Resolution::cancelled ? TU_RESOLVE_CANCELLED
                                : reason == Resolution::stopped   ? TU_RESOLVE_STOPPED
                                                                  : TU_RESOLVE_FAILURE;
        result(*s, status, answer);
    }

    void discard(uint64_t, uint64_t) {}

    template <class Publish> bool turn(uint64_t now, Publish publish) {
        now_ = now;
        refresh();
        const bool runnable = !owner_.drained() && owner_.turn(now, *this).runnable;
        // Visit callbacks with work, regardless of how many completed or idle
        // descriptors remain open. Policy bounds work per turn independently.
        for (unsigned i = 0; i < config_.completions && work_head_; ++i) {
            auto& s = *work_head_;
            unlink(s);
            if (s.advance) {
                s.advance = false;
                s.candidate = s.next_candidate;
                submit(s, now);
            }
            if (s.published && s.dirty) {
                socket::Message m;
                state(s, m);
                publish(m);
            }
        }
        return runnable || next_deadline() == 0;
    }

    uint64_t next_deadline() const {
        return work_head_ ? 0 : owner_.drained() ? UINT64_MAX : owner_.next_deadline();
    }

    void shutdown(uint64_t now) {
        if (!stopped_) {
            stopped_ = true;
            owner_.shutdown(now);
        }
    }

    /** Called after a trusted route/attachment publication. Old jobs keep their
     * own view; late answers cannot populate the new routing view's cache.
     */
    void route_changed() {
        if (route_epoch_ == UINT64_MAX)
            backend_.fatal();
        ++route_epoch_;
        owner_.clear_cache();
    }

    bool drained() const {
        return !work_head_ && owner_.drained();
    }
};
}
