#pragma once
#include "cache.hpp"
#include "transaction.hpp"

namespace network::resolver {
/** Exact coalescing key, built by trusted resolver admission, not by an app.
 * Policy epoch separates incompatible retry/selection snapshots without forcing
 * result-cache invalidation for execution-only tuning changes. No field grants
 * authority; provider/view/generation still come from the admitted context.
 */
struct LookupKey {
    ResolverView view;
    Name name;
    Type type = Type::a;
    uint64_t policy = 1;

    bool valid() const {
        return view.valid() && policy &&
               (type == Type::a || type == Type::aaaa || type == Type::ptr || type == Type::cname);
    }

    bool operator==(const LookupKey& other) const {
        return view == other.view && name == other.name && type == other.type &&
               policy == other.policy;
    }
};

/** One admitted client operation; identities are scoped by the peer registry. */
struct Waiter {
    uint64_t client{};   ///< Exact, nonreused peer incarnation from trusted admission.
    uint64_t request{};  ///< Peer-local operation identity, unique while outstanding.
    uint64_t deadline{}; ///< Absolute monotonic deadline; UINT64_MAX means no deadline.
};
enum class Admission { created, joined, invalid, duplicate, expired, capacity, exhausted, stopped };

struct Admitted {
    Admission status;
    uint64_t group{};
};

/** Owner-local pending lookup registry, independent of transport/socket lifetime.
 * Callers reserve completion capacity and stamp exact client/request identities
 * before join. This class detects live duplicates; the peer admission layer must
 * prevent replay of completed identities and reuse of detached client IDs.
 *
 * Callbacks reply(client, request, Resolution, const Answer*), discard(client,
 * request), stop(group) must be nonblocking and nonreentrant. Reply serializes or
 * copies owning values before returning; it cannot retain the Answer pointer.
 * Stop queues control work, processed AFTER poll returns. The transport owner then
 * acknowledges wire_retired after detaching the group's producer registration.
 * Backend retirement/DMA quotas remain charged independently until truly safe.
 */
template <unsigned Groups = 64, unsigned PerGroup = 32> class Pending {
    static_assert(Groups && Groups <= 1024 && PerGroup && PerGroup <= 256);
    static constexpr unsigned total_slots = Groups * PerGroup;
    enum class State { waiting, timeout, cancelled, stopped, detached };

    struct Member : Waiter {
        State state = State::waiting;
    };

    struct Group {
        uint64_t id{};
        LookupKey key;
        Member members[PerGroup];
        unsigned count{}, interested{};
        bool terminal{}, stop_pending{}, stop_sent{}, retired{};
        uint64_t available_at{};
        Resolution outcome = Resolution::server_failure;
        Answer answer;
        uint32_t answer_ttl{}; // Original TTL at available_at, before delivery aging.
    } groups_[Groups];

public:
    /** Quotas affect new admissions; reductions never revoke accepted work.
     * Scan/reply/stop budgets remain nonzero so existing work always progresses.
     * The native adapter exposes bounded controls; its one-request handles use
     * per-client=1 plus the broker's per-UID endpoint quota.
     */
    struct Policy {
        unsigned groups = Groups, waiters = PerGroup;
        unsigned per_client = total_slots < 64 ? total_slots : 64;
        unsigned scan_steps = total_slots < 64 ? total_slots : 64;
        unsigned completions = total_slots < 16 ? total_slots : 16;
        unsigned stops = Groups < 4 ? Groups : 4;
    };

    struct Statistics {
        uint64_t created{}, joined{}, rejected{}, replied{}, discarded{}, expired{}, cancelled{},
            stop_requests{}, retired{};
    };

    /** Work performed this turn; runnable requests another bounded owner turn. */
    struct Progress {
        unsigned scanned{}, replied{}, stops{};
        bool runnable{};
    };

private:
    Policy policy_;
    Statistics statistics_;
    uint64_t next_;
    unsigned live_groups_{}, live_waiters_{}, cursor_{};
    bool stopped_{};

    Group* find(uint64_t id) {
        if (!id)
            return nullptr;
        for (auto& g : groups_)
            if (g.id == id)
                return &g;
        return nullptr;
    }

    static void mark(Group& g, Member& w, State state) {
        if (w.state == State::waiting)
            --g.interested;
        w.state = state;
        if (!g.interested && !g.terminal)
            g.stop_pending = true;
    }

    void release_if_empty(Group& g) {
        if (g.id && !g.count && g.retired) {
            g.id = 0;
            --live_groups_; // Do not clear/copy the large private payload.
        }
    }

    static bool terminal_answer(const LookupKey& key, const Answer* answer) {
        if (!answer || answer->queried != key.name || answer->type != key.type ||
            answer->aliases > Answer::maximum_aliases)
            return false;
        if (answer->kind == AnswerKind::positive)
            return answer->count &&
                   answer->count <= ((answer->type == Type::a || answer->type == Type::aaaa)
                                         ? Answer::maximum_addresses
                                         : Answer::maximum_targets);
        return (answer->kind == AnswerKind::nodata || answer->kind == AnswerKind::nxdomain) &&
               !answer->count;
    }

    static bool outcome_valid(Resolution value) {
        return value == Resolution::answer || value == Resolution::timeout ||
               value == Resolution::server_failure || value == Resolution::capacity ||
               value == Resolution::cancelled || value == Resolution::stopped;
    }

    Admitted reject(Admission status) {
        ++statistics_.rejected;
        return {status, 0};
    }

public:
    explicit Pending(uint64_t first_identity = 1) : next_(first_identity) {}

    Pending(const Pending&) = delete;
    Pending& operator=(const Pending&) = delete;

    unsigned groups() const {
        return live_groups_;
    }

    /** Whether a producer still has an interested waiter; owner-local only. */
    bool wanted(uint64_t group, uint64_t now) const {
        for (const auto& g : groups_)
            if (g.id == group && group) {
                for (const auto& w : g.members)
                    if (w.request && w.state == State::waiting && w.deadline > now)
                        return true;
                return false;
            }
        return false;
    }

    unsigned waiters() const {
        return live_waiters_;
    }

    const Statistics& statistics() const {
        return statistics_;
    }

    bool configure(const Policy& p) {
        if (p.groups > Groups || p.waiters > PerGroup || p.per_client > total_slots ||
            !p.scan_steps || p.scan_steps > total_slots || !p.completions ||
            p.completions > total_slots || !p.stops || p.stops > Groups)
            return false;
        policy_ = p;
        return true;
    }

    /** Attach a waiter or create a producer group; no transport work is submitted.
     * Completion capacity must already be reserved by the admission layer.
     */
    Admitted join(const LookupKey& key, Waiter waiter, uint64_t now) {
        if (stopped_)
            return reject(Admission::stopped);
        if (!key.valid() || !waiter.client || !waiter.request || !waiter.deadline ||
            now == UINT64_MAX)
            return reject(Admission::invalid);
        if (waiter.deadline <= now)
            return reject(Admission::expired);
        unsigned charged = 0;
        Group* match = nullptr;
        Group* empty = nullptr;
        for (auto& g : groups_) {
            if (!g.id) {
                if (!empty)
                    empty = &g;
                continue;
            }
            for (const auto& w : g.members)
                if (w.request && w.client == waiter.client) {
                    if (w.request == waiter.request)
                        return reject(Admission::duplicate);
                    ++charged;
                }
            if (!g.terminal && !g.stop_pending && !g.stop_sent && g.key == key)
                match = &g;
        }
        if (charged >= policy_.per_client || !policy_.waiters)
            return reject(Admission::capacity);
        if (match) {
            if (match->count >= policy_.waiters)
                return reject(Admission::capacity);
            for (auto& w : match->members)
                if (!w.request) {
                    static_cast<Waiter&>(w) = waiter;
                    w.state = State::waiting;
                    ++match->count;
                    ++match->interested;
                    ++live_waiters_;
                    ++statistics_.joined;
                    return {Admission::joined, match->id};
                }
            return reject(Admission::capacity);
        }
        if (!empty || live_groups_ >= policy_.groups)
            return reject(Admission::capacity);
        if (!next_)
            return reject(Admission::exhausted);
        const auto id = next_;
        next_ = id == UINT64_MAX ? 0 : id + 1; // Never wrap or recycle identities.
        auto& g = *empty;
        g.id = id;
        g.key = key;
        g.count = g.interested = 1;
        g.terminal = g.stop_pending = g.stop_sent = g.retired = false;
        g.available_at = 0;
        for (auto& w : g.members)
            w.request = 0;
        static_cast<Waiter&>(g.members[0]) = waiter;
        g.members[0].state = State::waiting;
        ++live_groups_;
        ++live_waiters_;
        ++statistics_.created;
        return {Admission::created, id};
    }

    /** Stage a terminal result without invoking clients or releasing producer state.
     * available_at is the completion's monotonic event timestamp. A response
     * available before a waiter's deadline remains valid if delivery is delayed.
     */
    bool finish(uint64_t group, Resolution outcome, const Answer* answer, uint64_t available_at) {
        auto* g = find(group);
        if (!g || g->terminal || g->retired || available_at == UINT64_MAX ||
            !outcome_valid(outcome) ||
            (outcome == Resolution::answer ? !terminal_answer(g->key, answer) : answer != nullptr))
            return false;
        g->terminal = true;
        g->outcome = outcome;
        g->available_at = available_at;
        g->stop_pending = false; // Producer completed; no unissued cancellation is needed.
        if (outcome == Resolution::answer && g->interested) {
            g->answer = *answer;
            g->answer_ttl = answer->ttl;
        }
        return true;
    }

    /** Cancel a still-pending waiter; a staged terminal result wins the race. */
    bool cancel(uint64_t client, uint64_t request, uint64_t now) {
        if (!client || !request)
            return false;
        for (auto& g : groups_)
            if (g.id && !g.terminal) {
                for (auto& w : g.members)
                    if (w.client == client && w.request == request && w.state == State::waiting) {
                        if (now >= w.deadline) {
                            mark(g, w, State::timeout);
                            ++statistics_.expired;
                        } else {
                            mark(g, w, State::cancelled);
                            ++statistics_.cancelled;
                        }
                        return true;
                    }
            }
        return false;
    }

    /** Peer loss discards outstanding results/credits, never sends to a new peer
     * incarnation. Caller admission must reject all future uses of this client ID.
     */
    unsigned detach(uint64_t client) {
        unsigned removed = 0;
        if (!client)
            return 0;
        for (auto& g : groups_)
            if (g.id)
                for (auto& w : g.members)
                    if (w.request && w.client == client && w.state != State::detached) {
                        mark(g, w, State::detached);
                        ++removed;
                    }
        return removed;
    }

    /** Graceful stop preserves already available results; active requests stop.
     * Continue poll/retirement processing after shutdown until this registry drains.
     */
    void shutdown(uint64_t now) {
        stopped_ = true;
        for (auto& g : groups_)
            if (g.id && !g.terminal)
                for (auto& w : g.members)
                    if (w.request && w.state == State::waiting) {
                        if (now >= w.deadline) {
                            mark(g, w, State::timeout);
                            ++statistics_.expired;
                        } else
                            mark(g, w, State::stopped);
                    }
    }

    /** Acknowledgement after the producer cancellation/completion method returns.
     * This is logical producer retirement, not a NIC/DMA fence. Keep independent
     * transport/backing charges until the backend's actual retirement protocol ends.
     */
    bool wire_retired(uint64_t group) {
        auto* g = find(group);
        if (!g || g->retired || (!g->terminal && !g->stop_sent))
            return false;
        g->retired = true;
        ++statistics_.retired;
        release_if_empty(*g);
        return true;
    }

    /** Earliest waiter deadline, zero for ready work, UINT64_MAX for event-only wait. */
    uint64_t next_deadline() const {
        uint64_t deadline = UINT64_MAX;
        for (const auto& g : groups_)
            if (g.id) {
                if ((g.stop_pending && !g.stop_sent) || (g.terminal && g.count))
                    return 0;
                for (const auto& w : g.members)
                    if (w.request) {
                        if (w.state != State::waiting)
                            return 0;
                        if (w.deadline < deadline)
                            deadline = w.deadline;
                    }
            }
        return deadline; // Retained empty groups wait for an explicit retirement event.
    }

    /** Drain bounded callbacks using a persistent cursor; callbacks must not reenter. */
    template <class Callbacks> Progress poll(uint64_t now, Callbacks& callbacks) {
        Progress progress;
        while (progress.scanned < policy_.scan_steps) {
            const auto slot = cursor_;
            cursor_ = (cursor_ + 1) % total_slots;
            ++progress.scanned;
            auto& g = groups_[slot / PerGroup];
            if (!g.id)
                continue;
            if (g.stop_pending && !g.stop_sent && progress.stops < policy_.stops) {
                g.stop_sent = true;
                ++progress.stops;
                ++statistics_.stop_requests;
                callbacks.stop(g.id);
            }
            auto& w = g.members[slot % PerGroup];
            if (!w.request)
                continue;
            if (!g.terminal && w.state == State::waiting && now >= w.deadline) {
                mark(g, w, State::timeout);
                ++statistics_.expired;
            }
            if (progress.replied == policy_.completions ||
                (!g.terminal && w.state == State::waiting))
                continue;
            const auto client = w.client, request = w.request;
            Resolution outcome = g.outcome;
            const bool discard = w.state == State::detached;
            switch (w.state) {
            case State::waiting:
                if (g.available_at >= w.deadline) {
                    outcome = Resolution::timeout;
                    ++statistics_.expired;
                }
                --g.interested;
                break;
            case State::timeout:
                outcome = Resolution::timeout;
                break;
            case State::cancelled:
                outcome = Resolution::cancelled;
                break;
            case State::stopped:
                outcome = Resolution::stopped;
                break;
            case State::detached:
                break;
            }
            w.request = 0;
            --g.count;
            --live_waiters_;
            ++progress.replied;
            if (discard) {
                ++statistics_.discarded;
                callbacks.discard(client, request);
            } else {
                ++statistics_.replied;
                if (outcome == Resolution::answer) {
                    const auto age = now > g.available_at ? (now - g.available_at) / 1000000000 : 0;
                    g.answer.ttl = age >= g.answer_ttl ? 0 : g.answer_ttl - uint32_t(age);
                }
                callbacks.reply(client, request, outcome,
                                outcome == Resolution::answer ? &g.answer : nullptr);
            }
            release_if_empty(g);
        }
        const auto deadline = next_deadline();
        progress.runnable = deadline == 0 || (deadline != UINT64_MAX && deadline <= now);
        return progress;
    }
};
}
