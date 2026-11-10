#pragma once
#include "policy.hpp"
#include <poll.h>

namespace network::resolver {
/** Descriptor adapter on an existing socket owner. CREATE only reserves prepaid
 * state; its ACK begins lookup after kernel FD publication. Result offers retain
 * their bytes across failed copyout. Final RELEASE detaches a value identity;
 * pending jobs and protocol orphans retain their own retirement accounting.
 */
template <class Backend, unsigned Capacity = 64> class Service {
    struct Session {
        bool used{}, published{}, complete{}, consumed{}, dirty{};
        uint64_t endpoint{}, cookie{}, provider{}, sequence{}, completed_at{};
        uint64_t offer{}, request{}, last_offer{}, last_request{};
        socket::Operation offered{}, last_finish{};
        tunix_resolve_query query{};
        tunix_resolve_result result{};
    } sessions_[Capacity];

    Backend& backend_;
    Policy& policy_;
    Owner<Backend> owner_;
    tunix_dns_config config_{};
    bool stopped_{};
    uint64_t now_{};

    Session* find(uint64_t id) {
        for (auto& s : sessions_)
            if (s.used && s.endpoint == id)
                return &s;
        return nullptr;
    }

    static bool name(const tunix_resolve_query& q, Name& out) {
        if (q.version != TUNIX_RESOLVE_VERSION || q.size != sizeof(q) ||
            (q.flags & ~TUNIX_RESOLVE_NONBLOCK) || !q.name_bytes || q.name_bytes > 255 ||
            (q.type != 1 && q.type != 5 && q.type != 12 && q.type != 28) ||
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
        policy_.snapshot(config_);
        const auto& c = config_;
        if (!owner_.configure_work({c.jobs_per_turn, c.events_per_turn}) ||
            !owner_.configure_pending(
                {c.groups, c.waiters, 1, c.scan_steps, c.completions, c.stops}) ||
            !owner_.configure_cache(
                {c.cache_entries, c.reclaim_steps, c.cache_bytes, c.positive_ttl, c.negative_ttl}))
            backend_.fatal();
    }

    void result(Session& s, unsigned status, const Answer* a = nullptr) {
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
        s.completed_at = now_;
        s.complete = s.dirty = true;
    }

    void begin(Session& s, uint64_t now) {
        refresh();
        if (stopped_) {
            result(s, TU_RESOLVE_STOPPED);
            return;
        }
        Lookup l;
        if (!name(s.query, l.key.name)) {
            backend_.fatal();
        }
        const auto& c = config_;
        l.key.view = {s.provider, 1, c.generation};
        l.key.policy = c.generation;
        l.key.type = Type(s.query.type);
        l.count = c.count;
        for (unsigned i = 0; i < c.count; ++i) {
            const auto& v = c.servers[i];
            l.servers[i] = {v.address, v.port, v.interface_id, v.attachment};
        }
        l.retry = {c.timeout_ns,      c.retry_ns, c.retry_cap_ns,
                   c.backpressure_ns, c.rounds,   c.udp_payload};
        l.selection = {c.aliases, c.addresses, c.targets};
        if (!c.count) {
            result(s, TU_RESOLVE_UNAVAILABLE);
            return;
        }
        const auto admitted = owner_.admit(
            l, {s.endpoint, 1, s.query.deadline_ns ? s.query.deadline_ns : UINT64_MAX}, now);
        if (admitted.status == Admission::expired)
            result(s, TU_RESOLVE_TIMEOUT);
        else if (admitted.status != Admission::created && admitted.status != Admission::joined)
            result(s, TU_RESOLVE_RESOURCE);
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

    bool contains(uint64_t id) {
        return find(id);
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
        Session* s = find(r.endpoint);
        int error = 0;
        if (r.abi_version != socket::version || r.flags || r.reserved || !r.request || !r.cookie ||
            !r.incarnation)
            error = EINVAL;
        else if (r.operation == Op::create) {
            tunix_resolve_query query{};
            Name parsed;
            if (r.endpoint || r.argument[0] != 3 || r.argument[1] ||
                r.payload_bytes != sizeof(query))
                error = EINVAL;
            else {
                memcpy(&query, m.data, sizeof(query));
                if (!name(query, parsed))
                    error = EINVAL;
                for (const auto& old : sessions_)
                    if (old.used && old.cookie == r.cookie && old.provider == r.incarnation)
                        error = EINVAL;
            }
            if (!error) {
                for (auto& slot : sessions_)
                    if (!slot.used) {
                        s = &slot;
                        break;
                    }
                if (!s)
                    error = ENOBUFS;
                else {
                    s->used = true;
                    s->query = query;
                    s->cookie = r.cookie;
                    s->provider = r.incarnation;
                    s->endpoint = backend_.endpoint();
                    if (!s->endpoint || !offer(*s, m, Op::create)) {
                        *s = {};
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
                owner_.detach(s->endpoint);
                *s = {};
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
                        *s = {};
                        s = nullptr;
                    }
                } else if (commit)
                    s->consumed = true;
            }
        } else if (!s->published)
            error = EAGAIN;
        else if (r.operation == Op::receive) {
            if (r.payload_bytes || r.argument[1] != 1 || r.argument[0] < sizeof(s->result) ||
                r.argument[0] > 8164)
                error = EINVAL;
            else if (!s->complete)
                error = EAGAIN;
            else if (!s->consumed) {
                if (!offer(*s, m, Op::receive))
                    error = EBUSY;
                else {
                    const socket::Datagram d{{}, sizeof(s->result), 0};
                    memcpy(m.data, &d, sizeof(d));
                    memcpy(m.data + sizeof(d), &s->result, sizeof(s->result));
                    auto& returned = *reinterpret_cast<tunix_resolve_result*>(m.data + sizeof(d));
                    const auto elapsed =
                        now >= s->completed_at ? (now - s->completed_at) / 1000000000 : UINT64_MAX;
                    returned.ttl = elapsed < returned.ttl ? returned.ttl - uint32_t(elapsed) : 0;
                    m.reply.result = sizeof(s->result);
                    m.reply.payload_bytes = sizeof(d) + sizeof(s->result);
                }
            }
        } else
            error = ENOTSUP;
        m.reply.error = error;
        if (s)
            state(*s, m);
    }

    void reply(uint64_t client, uint64_t, Resolution reason, const Answer* answer) {
        auto* s = find(client);
        if (!s)
            return; // Detached ID never aliases a replacement session.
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
        // Inactive resolver modules must not scan waiters/sessions on every
        // ordinary UDP/TCP packet turn. Immediate admission failures publish
        // readiness in their command reply, so no completion can be hidden here.
        if (owner_.drained())
            return false;
        const auto p = owner_.turn(now, *this);
        // Completion publication is bounded by prepaid session capacity. No
        // result payload is copied here; only the kernel's readiness changes.
        for (auto& s : sessions_)
            if (s.used && s.published && s.dirty) {
                socket::Message m;
                state(s, m);
                publish(m);
            }
        return p.runnable;
    }

    uint64_t next_deadline() const {
        return owner_.drained() ? UINT64_MAX : owner_.next_deadline();
    }

    void shutdown(uint64_t now) {
        if (!stopped_) {
            stopped_ = true;
            owner_.shutdown(now);
        }
    }

    bool drained() const {
        return owner_.drained();
    }
};
}
