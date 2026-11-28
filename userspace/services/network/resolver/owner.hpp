#pragma once
#include "continuation.hpp"
#include "pending.hpp"
#include "socket_transport.hpp"

namespace network::resolver {
/** Trusted immutable lookup policy. The admission layer supplies view/epoch and
 * upstreams after checking the selected network context. No numeric field here
 * grants authority. Retry/selection changes require a fresh execution epoch;
 * changes to resolver visibility/upstreams require a fresh view generation.
 */
struct Lookup {
    LookupKey key;
    Server servers[8];
    unsigned count{};
    RetryPolicy retry;
    SelectionPolicy selection;

    bool valid() const {
        if (!key.valid() || !count || count > 8 || !retry.valid() || !selection.valid())
            return false;
        for (unsigned i = 0; i < count; ++i) {
            if (!servers[i].valid())
                return false;
            for (unsigned j = 0; j < i; ++j)
                if (servers[i] == servers[j])
                    return false;
        }
        return true;
    }

    bool same_policy(const Lookup& other) const {
        if (!(key == other.key) || count != other.count ||
            retry.timeout_ns != other.retry.timeout_ns || retry.retry_ns != other.retry.retry_ns ||
            retry.retry_cap_ns != other.retry.retry_cap_ns ||
            retry.backpressure_ns != other.retry.backpressure_ns ||
            retry.rounds != other.retry.rounds || retry.udp_payload != other.retry.udp_payload ||
            selection.aliases != other.selection.aliases ||
            selection.addresses != other.selection.addresses ||
            selection.targets != other.selection.targets)
            return false;
        for (unsigned i = 0; i < count; ++i)
            if (!(servers[i] == other.servers[i]))
                return false;
        return true;
    }
};

/** One resolver shard on an existing logical socket owner, not a new thread.
 * Backend has SocketTransport's native-engine interface and a CSPRNG random().
 * Cache, waiters, packet parsing and jobs are prepaid and confined to this owner.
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
template <class Backend, unsigned Jobs = 8, unsigned Waiters = 32, unsigned Sets = 16,
          unsigned Wires = 4>
class Owner {
    static_assert(Jobs && Jobs <= 1024 && Sets && !(Sets & (Sets - 1)) && Sets <= 1024);
    using Registry = Pending<Jobs, Waiters>;

    struct Job {
        bool active{}, final{}, followup{}, stop_requested{};
        uint64_t group{}, wire{}, deadline{};
        Lookup lookup;
        Transaction transaction;
        Continuation path;
        Selection selected;
        ContinuationStatus step = ContinuationStatus::invalid;
        Answer result;
    } jobs_[Jobs];

    Backend& backend_;
    SocketTransport<Backend, Wires> transport_;
    Registry pending_;
    Cache::Set sets_[Sets]{};
    Cache cache_;
    AnswerWorkspace workspace_;
    uint64_t now_{};
    unsigned cursor_{};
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

    Job* group(uint64_t id) {
        for (auto& j : jobs_)
            if (j.active && j.group == id)
                return &j;
        return nullptr;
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
            return owner.transport_.start(id, mode, server, query, owner.now_);
        }

        void stop(Attempt id) {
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
        return j.transaction.begin(j.wire, j.path.next_name(), j.lookup.key.type, j.lookup.servers,
                                   j.lookup.count, j.lookup.retry, now_, j.deadline);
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
            j.active = false;
            j.wire = 0;
        }
    }

    static bool fits(const Answer& answer, const SelectionPolicy& p) {
        const bool address = answer.type == Type::a || answer.type == Type::aaaa;
        const auto limit = address ? p.addresses : p.targets;
        return answer.aliases <= p.aliases && (!limit || answer.count <= limit);
    }

public:
    explicit Owner(Backend& backend, uint64_t cache_seed, uint64_t first_group = 1)
        : backend_(backend), transport_(backend), pending_(first_group),
          cache_(sets_, Sets, cache_seed) {}

    Owner(const Owner&) = delete;
    Owner& operator=(const Owner&) = delete;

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
        return cache_.configure(p);
    }

    void clear_cache() {
        cache_.clear();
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
            if (j.active && j.lookup.key == lookup.key && !j.lookup.same_policy(lookup))
                return {Admission::invalid, 0}; // Same epoch cannot describe conflicting snapshots.
        const auto admitted = pending_.join(lookup.key, waiter, now);
        if (admitted.status == Admission::joined) {
            ++statistics_.joined;
            return admitted;
        }
        if (admitted.status != Admission::created)
            return admitted;
        ++statistics_.admitted;
        Job* slot = nullptr;
        for (auto& j : jobs_)
            if (!j.active) {
                slot = &j;
                break;
            }
        if (!slot)
            backend_.fatal(); // Each live producer owns one of the bounded pending groups.
        auto& j = *slot;
        j.group = admitted.group;
        j.final = j.followup = j.stop_requested = false;
        j.lookup = lookup;
        if (cache_.get(lookup.key.view, lookup.key.name, lookup.key.type, now, j.result) &&
            fits(j.result, lookup.selection)) {
            ++statistics_.cached;
            finish(j, Resolution::answer, &j.result);
            if (!pending_.wire_retired(j.group))
                backend_.fatal(); // No transport producer existed for this completion.
            return admitted;
        }
        j.active = true;
        j.deadline = lookup.retry.timeout_ns >= UINT64_MAX - now ? UINT64_MAX - 1
                                                                 : now + lookup.retry.timeout_ns;
        j.path.~Continuation();
        new (&j.path) Continuation;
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
                auto* j = owner.group(id);
                if (!j)
                    owner.backend_.fatal();
                j->stop_requested = true; // Never cancel recursively from Pending::poll.
            }
        } delivery{*this, callbacks};

        const auto pending = pending_.poll(now, delivery);
        Progress progress{0, 0, pending.replied, pending.stops, false};
        for (unsigned n = 0; n < work_.jobs; ++n) {
            auto& j = jobs_[cursor_];
            cursor_ = (cursor_ + 1) % Jobs;
            if (!j.active)
                continue;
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
        for (unsigned n = 0; n < work_.events && transport_.poll(now, Wires, event); ++n) {
            ++progress.events;
            Job* found = nullptr;
            for (auto& j : jobs_)
                if (j.active && j.wire == event.attempt.request) {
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
            if (j.active)
                j.stop_requested = true;
    }

    /** Earliest protocol/waiter deadline, zero for local work, UINT64_MAX when idle. */
    uint64_t next_deadline() const {
        auto next = pending_.next_deadline();
        const auto wire = transport_.next_deadline();
        if (wire < next)
            next = wire;
        for (const auto& j : jobs_)
            if (j.active) {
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
