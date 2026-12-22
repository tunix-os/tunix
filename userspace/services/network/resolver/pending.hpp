// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "cache.hpp"
#include "transaction.hpp"
#include "../socket_table.hpp"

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
    static_assert(Groups && PerGroup && Groups <= UINT32_MAX / PerGroup);
    static constexpr unsigned total_slots = Groups * PerGroup;
    enum class State { waiting, timeout, cancelled, stopped, detached };

    struct Group;

    struct Member : Waiter {
        State state = State::waiting;
        Group* group{};
        Member *previous{}, *next{}, *peer_previous{}, *peer_next{};
    };

    struct Group {
        uint64_t id{};
        Group *previous{}, *next{}, *hash_next{}, *stop_previous{}, *stop_next{};
        LookupKey key;
        Member* members{};
        unsigned count{}, interested{};
        bool terminal{}, stop_pending{}, stop_sent{}, retired{};
        uint64_t available_at{};
        Resolution outcome = Resolution::server_failure;
        Answer answer;
        uint32_t answer_ttl{}; // Original TTL at available_at, before delivery aging.
    };

    socket::SocketTable<Group, &Group::id> groups_;
    Member *first_{}, *last_{}, *cursor_{};
    Group *stop_first_{}, *stop_last_{};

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
    unsigned live_groups_{}, live_waiters_{};
    bool stopped_{};

    void queue_stop(Group& group) {
        if (group.stop_pending || group.stop_sent)
            return;
        group.stop_pending = true;
        group.stop_previous = stop_last_;
        (stop_last_ ? stop_last_->stop_next : stop_first_) = &group;
        stop_last_ = &group;
    }

    void unqueue_stop(Group& group) {
        if (!group.stop_pending)
            return;
        (group.stop_previous ? group.stop_previous->stop_next : stop_first_) = group.stop_next;
        (group.stop_next ? group.stop_next->stop_previous : stop_last_) = group.stop_previous;
        group.stop_previous = group.stop_next = nullptr;
        group.stop_pending = false;
    }

    void mark(Group& g, Member& w, State state) {
        if (w.state == State::waiting)
            --g.interested;
        w.state = state;
        if (!g.interested && !g.terminal)
            queue_stop(g);
    }

    void release_if_empty(Group& g) {
        if (!g.count && g.retired) {
            groups_.remove(g);
            --live_groups_;
        }
    }

    void unlink(Member& w) {
        auto& g = *w.group;
        if (cursor_ == &w)
            cursor_ = w.next;
        (w.previous ? w.previous->next : first_) = w.next;
        (w.next ? w.next->previous : last_) = w.previous;
        (w.peer_previous ? w.peer_previous->peer_next : g.members) = w.peer_next;
        if (w.peer_next)
            w.peer_next->peer_previous = w.peer_previous;
        --g.count;
        --live_waiters_;
        free(&w);
    }

    void append(Group& g, Member& w) {
        w.group = &g;
        w.previous = last_;
        (last_ ? last_->next : first_) = &w;
        last_ = &w;
        w.peer_next = g.members;
        if (g.members)
            g.members->peer_previous = &w;
        g.members = &w;
        ++g.count;
        ++g.interested;
        ++live_waiters_;
    }

    static bool terminal_answer(const LookupKey& key, const Answer* answer) {
        if (!answer || answer->queried != key.name || answer->type != key.type ||
            answer->aliases > Answer::maximum_aliases)
            return false;
        if (answer->kind == AnswerKind::positive)
            return answer->count && ((answer->type == Type::a || answer->type == Type::aaaa)
                                         ? answer->count == answer->addresses.size()
                                         : answer->count == answer->targets.size());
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

    ~Pending() {
        while (first_)
            unlink(*first_);
        while (auto* group = groups_.first())
            groups_.remove(*group);
    }

    unsigned groups() const {
        return live_groups_;
    }

    /** Whether a producer still has an interested waiter; owner-local only. */
    bool wanted(uint64_t group, uint64_t now) const {
        const auto* g = groups_.find(group);
        if (g)
            for (auto* w = g->members; w; w = w->peer_next)
                if (w->state == State::waiting && w->deadline > now)
                    return true;
        return false;
    }

    unsigned waiters() const {
        return live_waiters_;
    }

    const Statistics& statistics() const {
        return statistics_;
    }

    bool configure(const Policy& p) {
        if (!p.scan_steps || !p.completions || !p.stops)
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
        for (auto* w = first_; w; w = w->next)
            if (w->client == waiter.client) {
                if (w->request == waiter.request)
                    return reject(Admission::duplicate);
                ++charged;
            }
        if (charged >= policy_.per_client || !policy_.waiters || live_waiters_ == UINT32_MAX)
            return reject(Admission::capacity);
        Group* match = nullptr;
        for (auto& g : groups_)
            if (!g.terminal && !g.stop_pending && !g.stop_sent && g.key == key) {
                match = &g;
                break;
            }
        if (match && match->count >= policy_.waiters)
            return reject(Admission::capacity);
        if (!match && live_groups_ >= policy_.groups)
            return reject(Admission::capacity);
        if (!match && !next_)
            return reject(Admission::exhausted);

        auto* member = static_cast<Member*>(malloc(sizeof(Member)));
        if (!member)
            return reject(Admission::capacity);
        *member = Member{waiter};
        if (match) {
            append(*match, *member);
            ++statistics_.joined;
            return {Admission::joined, match->id};
        }
        auto* group = groups_.create(next_);
        if (!group) {
            free(member);
            return reject(Admission::capacity);
        }
        next_ = next_ == UINT64_MAX ? 0 : next_ + 1; // Never wrap or recycle identities.
        group->key = key;
        append(*group, *member);
        ++live_groups_;
        ++statistics_.created;
        return {Admission::created, group->id};
    }

    /** Stage a terminal result without invoking clients or releasing producer state.
     * available_at is the completion's monotonic event timestamp. A response
     * available before a waiter's deadline remains valid if delivery is delayed.
     */
    bool finish(uint64_t group, Resolution outcome, const Answer* answer, uint64_t available_at) {
        auto* g = groups_.find(group);
        if (!g || g->terminal || g->retired || available_at == UINT64_MAX ||
            !outcome_valid(outcome) ||
            (outcome == Resolution::answer ? !terminal_answer(g->key, answer) : answer != nullptr))
            return false;
        g->terminal = true;
        g->outcome = outcome;
        g->available_at = available_at;
        unqueue_stop(*g); // Producer completed; an unissued cancellation is unnecessary.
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
        for (auto* w = first_; w; w = w->next)
            if (w->client == client && w->request == request && !w->group->terminal &&
                w->state == State::waiting) {
                if (now >= w->deadline) {
                    mark(*w->group, *w, State::timeout);
                    ++statistics_.expired;
                } else {
                    mark(*w->group, *w, State::cancelled);
                    ++statistics_.cancelled;
                }
                return true;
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
        for (auto* w = first_; w; w = w->next)
            if (w->client == client && w->state != State::detached) {
                mark(*w->group, *w, State::detached);
                ++removed;
            }
        return removed;
    }

    /** Graceful stop preserves already available results; active requests stop.
     * Continue poll/retirement processing after shutdown until this registry drains.
     */
    void shutdown(uint64_t now) {
        stopped_ = true;
        for (auto* w = first_; w; w = w->next)
            if (!w->group->terminal && w->state == State::waiting) {
                if (now >= w->deadline) {
                    mark(*w->group, *w, State::timeout);
                    ++statistics_.expired;
                } else
                    mark(*w->group, *w, State::stopped);
            }
    }

    /** Acknowledgement after the producer cancellation/completion method returns.
     * This is logical producer retirement, not a NIC/DMA fence. Keep independent
     * transport/backing charges until the backend's actual retirement protocol ends.
     */
    bool wire_retired(uint64_t group) {
        auto* g = groups_.find(group);
        if (!g || g->retired || (!g->terminal && !g->stop_sent))
            return false;
        g->retired = true;
        ++statistics_.retired;
        release_if_empty(*g);
        return true;
    }

    /** Earliest waiter deadline, zero for ready work, UINT64_MAX for event-only wait. */
    uint64_t next_deadline() const {
        if (stop_first_)
            return 0;
        uint64_t deadline = UINT64_MAX;
        for (auto* w = first_; w; w = w->next) {
            if (w->group->terminal || w->state != State::waiting)
                return 0;
            if (w->deadline < deadline)
                deadline = w->deadline;
        }
        return deadline; // Retained empty groups wait for an explicit retirement event.
    }

    /** Drain bounded callbacks using a persistent cursor; callbacks must not reenter. */
    template <class Callbacks> Progress poll(uint64_t now, Callbacks& callbacks) {
        Progress progress;
        const auto visit = live_waiters_;
        while (progress.scanned < policy_.scan_steps && progress.scanned < visit && first_) {
            auto& w = *(cursor_ ? cursor_ : first_);
            cursor_ = w.next;
            ++progress.scanned;
            auto& g = *w.group;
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
            unlink(w);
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
        while (stop_first_ && progress.stops < policy_.stops) {
            auto& g = *stop_first_;
            unqueue_stop(g);
            g.stop_sent = true;
            ++progress.stops;
            ++statistics_.stop_requests;
            callbacks.stop(g.id);
        }
        const auto deadline = next_deadline();
        progress.runnable = deadline == 0 || (deadline != UINT64_MAX && deadline <= now);
        return progress;
    }
};
}
