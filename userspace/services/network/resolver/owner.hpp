// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "continuation.hpp"
#include "pending.hpp"
#include "socket_transport.hpp"
#if TUNIX_DNS_SECURITY
#include "secure.hpp"
#endif
#include "../configuration/shared_array.hpp"

namespace network::resolver {
/** Trusted immutable lookup policy. The admission layer supplies view/epoch and
 * upstreams after checking the selected network context. No numeric field here
 * grants authority. Retry/selection changes require a fresh execution epoch;
 * changes to resolver visibility/upstreams require a fresh view generation.
 */
struct Lookup {
    LookupKey key;
    configuration::SharedArray<Server> servers;
    RetryPolicy retry;
    SelectionPolicy selection;
    unsigned dnssec{};

    bool valid() const {
        if (!key.valid() || !servers.size() || !retry.valid() || !selection.valid())
            return false;
        for (size_t i = 0; i < servers.size(); ++i) {
            if (!servers[i].valid())
                return false;
            for (size_t j = 0; j < i; ++j)
                if (servers[i] == servers[j])
                    return false;
        }
        return true;
    }

    bool same_policy(const Lookup& other) const {
        if (!(key == other.key) || dnssec != other.dnssec ||
            servers.size() != other.servers.size() || retry.timeout_ns != other.retry.timeout_ns ||
            retry.retry_ns != other.retry.retry_ns ||
            retry.retry_cap_ns != other.retry.retry_cap_ns ||
            retry.backpressure_ns != other.retry.backpressure_ns ||
            retry.rounds != other.retry.rounds || retry.udp_payload != other.retry.udp_payload ||
            selection.aliases != other.selection.aliases ||
            selection.addresses != other.selection.addresses ||
            selection.targets != other.selection.targets)
            return false;
        for (size_t i = 0; i < servers.size(); ++i)
            if (!(servers[i] == other.servers[i]))
                return false;
        return true;
    }
};

/** One resolver shard on an existing logical socket owner, not a new thread.
 * Backend has SocketTransport's native-engine interface and a CSPRNG random().
 * Cache entries, waiters and jobs allocate on demand. Packet parsing shares one
 * owner-local workspace.
 * Group IDs are shard-local: admission must retain owner/provider identity.
 * Only callbacks reply(client, request, Resolution, const Answer*) and
 * discard(client, request) cross the admission/completion boundary; they copy
 * values nonblockingly, cannot retain pointers and must not reenter this object.
 *
 * The enclosing owner refreshes a monotonic clock after packet input and before
 * turn(). Readiness for internal sockets goes through observe(), before kernel
 * FD publication. Shutdown must drain completions and producer registrations
 * before this object or the native socket engines are destroyed.
 */
template <class Backend, unsigned Jobs = 8, unsigned Waiters = 32, unsigned Wires = 4> class Owner {
    static_assert(Jobs);
    using Registry = Pending<Jobs, Waiters>;

    struct Job {
        bool final{}, followup{}, stop_requested{};
        Job *next{}, *previous{}, *hash_next{};
        uint64_t group{}, wire{}, deadline{};
        Lookup lookup;
        Transaction transaction;
        Continuation path;
        Selection selected;
        ContinuationStatus step = ContinuationStatus::invalid;
        Answer result;
    };

    socket::SocketTable<Job, &Job::group> jobs_;

    Backend& backend_;
    SocketTransport<Backend> transport_;
#if TUNIX_DNS_SECURITY
    ProtectedTransport protected_{transport_, backend_};
    CachePolicy cache_policy_;
#endif
    Registry pending_;
    Cache cache_;
    AnswerWorkspace workspace_;
    uint64_t now_{};
    Job *oldest_{}, *cursor_{};
    unsigned active_jobs_{};
    bool stopped_{};

public:
    /** Per-turn work counts; zero is forbidden so accepted work always progresses. */
    struct WorkPolicy {
        unsigned jobs = Jobs < 4 ? Jobs : 4;
        unsigned events = Wires < 4 ? Wires : 4;
    };

    /** Owner-local group counters; admitted counts groups, joined counts waiters. */
    struct Statistics {
        uint64_t admitted{}, joined{}, cached{}, completed{}, followups{}, stale_events{};
    };

    /** Bounded work completed; runnable prevents parking with queued local work. */
    struct Progress {
        unsigned jobs{}, events{}, replies{}, stops{};
        bool runnable{};
    };

private:
    WorkPolicy work_;
    Statistics statistics_;

    bool clock(uint64_t now) {
        if (now < now_ || now == UINT64_MAX)
            return false;
        now_ = now;
        return true;
    }

    void retire(Job& job) {
        if (cursor_ == &job)
            cursor_ = job.previous;
        if (oldest_ == &job)
            oldest_ = job.previous;
        --active_jobs_;
        jobs_.remove(job);
    }

    void finish(Job& j, Resolution result, const Answer* answer = nullptr) {
        if (!pending_.finish(j.group, result, answer, now_))
            backend_.fatal();
        j.result.addresses.clear();
        j.selected.answer.addresses.clear();
        j.final = true;
        ++statistics_.completed;
    }

    /** Callback facade never resets or destroys the executing Transaction. */
    struct Io {
        Owner& owner;
        Job& job;

        Submission start(Attempt id, Transport mode, const Server& server, View query) {
#if TUNIX_DNS_SECURITY
            if (job.lookup.dnssec || server.https.size())
                return owner.protected_.start(id, mode, server, query, job.lookup.key.view,
                                              job.lookup.dnssec, owner.cache_policy_,
                                              job.lookup.retry, owner.now_);
#endif
            return owner.transport_.start(id, mode, server, query, owner.now_);
        }

        void stop(Attempt id) {
#if TUNIX_DNS_SECURITY
            if (owner.protected_.stop(id, owner.now_))
                return;
#endif
            if (!owner.transport_.stop(id, owner.now_))
                owner.backend_.fatal();
        }

        Acceptance classify(const Response& response) {
            const auto status =
                select_answer(response, owner.workspace_, job.selected, job.lookup.selection);
            if (status == SelectionStatus::capacity)
                return Acceptance::capacity;
            if (status != SelectionStatus::okay)
                return Acceptance::next_server;
            // consume is atomic on failure. Acceptance::accept immediately calls
            // complete in this same nonreentrant transaction method.
            job.step = job.path.consume(job.selected, owner.now_, job.result);
            if (job.step == ContinuationStatus::capacity)
                return Acceptance::capacity;
            return job.step == ContinuationStatus::invalid ? Acceptance::next_server
                                                           : Acceptance::accept;
        }

        void complete(uint64_t wire, Resolution result, const Response*) {
            if (wire != job.wire)
                owner.backend_.fatal();
            if (result != Resolution::answer) {
                owner.finish(job, result);
                return;
            }
            if (job.step == ContinuationStatus::followup) {
                job.followup = true;
                return;
            }
            if (job.step != ContinuationStatus::complete)
                owner.backend_.fatal();
            // Cache admission failure never turns a valid lookup into an error.
            // A validating context already holds the authenticated RRsets.
            // Never extend its trust through a separate monotonic TTL cache.
            if (!job.lookup.dnssec)
                owner.cache_.put(job.lookup.key.view, job.result, owner.now_);
            owner.finish(job, Resolution::answer, &job.result);
        }
    };

    bool begin_wire(Job& j) {
        j.wire = backend_.token();
        if (!j.wire)
            return false;
        j.transaction.~Transaction();
        new (&j.transaction) Transaction;
        return j.transaction.begin(j.wire, j.path.next_name(), j.lookup.key.type,
                                   j.lookup.servers.begin(), j.lookup.servers.size(),
                                   j.lookup.retry, now_, j.deadline);
    }

    /** Run only AFTER drive/receive/cancel returns and its producer stop finished. */
    void settle(Job& j) {
        if (j.followup) {
            j.followup = false;
            ++statistics_.followups;
            if (!begin_wire(j))
                finish(j, now_ >= j.deadline ? Resolution::timeout : Resolution::capacity);
        }
        if (j.final) {
            if (!pending_.wire_retired(j.group))
                backend_.fatal();
            retire(j);
        }
    }

    static bool fits(const Answer& answer, const SelectionPolicy& p) {
        const bool address = answer.type == Type::a || answer.type == Type::aaaa;
        const auto limit = address ? p.addresses : p.targets;
        return answer.aliases <= p.aliases && (!limit || answer.count <= limit);
    }

public:
    explicit Owner(Backend& backend, uint64_t cache_seed, uint64_t first_group = 1)
        : backend_(backend), transport_(backend), pending_(first_group), cache_(cache_seed) {}

    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;

    ~Owner() {
        while (auto* j = jobs_.first())
            jobs_.remove(*j);
    }

    /** Work limits apply next turn; pending/cache policies use their own
     * documented admission/shrink boundaries. No live job policy is overwritten.
     */
    bool configure_work(const WorkPolicy& p) {
        if (!p.jobs || p.jobs > Jobs || !p.events || p.events > Wires)
            return false;
        work_ = p;
        return true;
    }

    bool configure_pending(const typename Registry::Policy& p) {
        return pending_.configure(p);
    }

    bool configure_cache(const CachePolicy& p) {
        if (!cache_.configure(p))
            return false;
#if TUNIX_DNS_SECURITY
        protected_.clear();
        cache_policy_ = p;
#endif
        return true;
    }

    void clear_cache() {
        cache_.clear();
#if TUNIX_DNS_SECURITY
        protected_.clear();
#endif
    }

    const Statistics& statistics() const {
        return statistics_;
    }

    const Cache::Statistics& cache_statistics() const {
        return cache_.statistics();
    }

    unsigned groups() const {
        return pending_.groups();
    }

    unsigned waiters() const {
        return pending_.waiters();
    }

    bool drained() const {
        return !pending_.groups();
    }

    /** Reserve the pending ledger before any wire submission or cache completion.
     * Cache hits use the same duplicate, quota, cancellation and delivery path.
     */
    Admitted admit(const Lookup& lookup, Waiter waiter, uint64_t now) {
        if (!lookup.valid() || !clock(now))
            return {Admission::invalid, 0};
        for (const auto& j : jobs_)
            if (j.lookup.key == lookup.key && !j.lookup.same_policy(lookup))
                return {Admission::invalid, 0}; // Same epoch cannot describe conflicting snapshots.
        const auto admitted = pending_.join(lookup.key, waiter, now);
        if (admitted.status == Admission::joined) {
            ++statistics_.joined;
            return admitted;
        }
        if (admitted.status != Admission::created)
            return admitted;
        ++statistics_.admitted;
        auto* slot = jobs_.create(admitted.group);
        if (!slot) {
            if (!pending_.finish(admitted.group, Resolution::capacity, nullptr, now_) ||
                !pending_.wire_retired(admitted.group))
                backend_.fatal();
            ++statistics_.completed;
            return admitted;
        }
        ++active_jobs_;
        if (!oldest_)
            oldest_ = slot;
        auto& j = *slot;
        j.lookup = lookup;
        if (!lookup.dnssec &&
            cache_.get(lookup.key.view, lookup.key.name, lookup.key.type, now, j.result) &&
            fits(j.result, lookup.selection)) {
            ++statistics_.cached;
            finish(j, Resolution::answer, &j.result);
            settle(j);
            return admitted;
        }
        j.deadline = lookup.retry.timeout_ns >= UINT64_MAX - now ? UINT64_MAX - 1
                                                                 : now + lookup.retry.timeout_ns;
        if (!j.path.begin(lookup.key.name, lookup.key.type, now, lookup.selection.aliases) ||
            !begin_wire(j)) {
            finish(j, Resolution::capacity);
            settle(j);
        }
        return admitted;
    }

    /** Cancel one waiter without cancelling other clients sharing its producer. */
    bool cancel(uint64_t client, uint64_t request, uint64_t now) {
        return clock(now) && pending_.cancel(client, request, now);
    }

    /** Peer loss discards that exact incarnation's credits and pending replies. */
    unsigned detach(uint64_t client) {
        return pending_.detach(client);
    }

    bool interest(pollfd& descriptor) const {
#if TUNIX_DNS_SECURITY
        return protected_.interest(descriptor);
#else
        (void)descriptor;
        return false;
#endif
    }

    bool observe(const socket::Message& m) {
        return transport_.observe(m);
    }

    /** Run one owner turn after packet delivery, outside all admission/table locks. */
    template <class Callbacks> Progress turn(uint64_t now, Callbacks& callbacks) {
        if (!clock(now))
            backend_.fatal(); // Private owner clocks must be monotonic and qualified.

        struct Delivery {
            Owner& owner;
            Callbacks& callbacks;

            void reply(uint64_t client, uint64_t request, Resolution reason, const Answer* answer) {
                callbacks.reply(client, request, reason, answer);
            }

            void discard(uint64_t client, uint64_t request) {
                callbacks.discard(client, request);
            }

            void stop(uint64_t id) {
                auto* j = owner.jobs_.find(id);
                if (!j)
                    owner.backend_.fatal();
                j->stop_requested = true; // Never cancel recursively from Pending::poll.
            }
        } delivery{*this, callbacks};

        const auto pending = pending_.poll(now, delivery);
        Progress progress{0, 0, pending.replied, pending.stops, false};
        const auto visit = active_jobs_;
        for (unsigned n = 0; n < work_.jobs && n < visit && oldest_; ++n) {
            auto& j = *(cursor_ ? cursor_ : oldest_);
            cursor_ = j.previous;
            ++progress.jobs;
            Io io{*this, j};
            if (j.stop_requested || !pending_.wanted(j.group, now_))
                j.transaction.cancel(io, stopped_);
            else {
                auto random = [&] { return backend_.random(); };
                j.transaction.drive(now, io, random);
            }
            settle(j);
        }
        SocketEvent event;
        for (unsigned n = 0; n < work_.events; ++n) {
#if TUNIX_DNS_SECURITY
            const bool secure = protected_.poll(now, Wires, event);
            if (!secure && !transport_.poll(now, Wires, event))
                break;
            ++progress.events;
            if (!secure && protected_.intercept(event, now))
                continue;
#else
            if (!transport_.poll(now, Wires, event))
                break;
            ++progress.events;
#endif
            Job* found = nullptr;
            for (auto& j : jobs_)
                if (j.wire == event.attempt.request) {
                    found = &j;
                    break;
                }
            if (!found) {
                ++statistics_.stale_events;
                transport_.stop(event.attempt, now);
                continue;
            }
            auto& j = *found;
            Io io{*this, j};
            if (event.failed)
                j.transaction.failed(event.attempt, now, io);
            else
                j.transaction.receive(event.attempt, event.transport, event.server, event.packet,
                                      now, io);
            settle(j);
        }
        const auto next = next_deadline();
        progress.runnable = next == 0 || (next != UINT64_MAX && next <= now);
        return progress;
    }

    /** Refuse new work and queue stops; keep calling turn until drained(). */
    void shutdown(uint64_t now) {
        if (!clock(now))
            backend_.fatal();
        stopped_ = true;
        pending_.shutdown(now);
        for (auto& j : jobs_)
            j.stop_requested = true;
    }

    /** Earliest protocol/waiter deadline, zero for local work, UINT64_MAX when idle. */
    uint64_t next_deadline() const {
        auto next = pending_.next_deadline();
#if TUNIX_DNS_SECURITY
        const auto secure = protected_.next_deadline();
        if (secure < next)
            next = secure;
#endif
        const auto wire = transport_.next_deadline();
        if (wire < next)
            next = wire;
        for (const auto& j : jobs_) {
            if (j.stop_requested || !pending_.wanted(j.group, now_))
                return 0;
            const auto due = j.transaction.next_deadline();
            if (due < next)
                next = due;
        }
        return next;
    }
};
}
