#pragma once
#include "discovery.hpp"
#include "../configuration/buffer.hpp"

namespace network::ipv6 {
/** Owner-confined RFC 4861 neighbor cache. STALE entries are usable immediately;
 * traffic triggers DELAY then unicast PROBE instead of stalling transmission.
 * Active entries never evict unresolved work. All callbacks are bounded/nonblocking. */
class Neighbors {
public:
    enum class State { empty, incomplete, reachable, stale, delay, probe, failed };

    struct Entry {
        Address address;
        internet::Mac mac;
        State state{};
        bool router{};
        unsigned attempts{};
        uint64_t deadline{};

        bool usable() const {
            return state == State::reachable || state == State::stale || state == State::delay ||
                   state == State::probe;
        }
    };

    static constexpr uint64_t second = 1000000000;

private:
    struct Node : Entry {
        Node* next{};
        size_t timer{};
        uint64_t last_used{};
    };

    configuration::Buffer<Node*> buckets_, timers_;
    uint64_t hash_seed_{};
    // Linux NDISC collection defaults, applied independently to each link owner.
    const size_t soft_limit_, hard_limit_;
    uint64_t last_collection_{}, next_forced_collection_{};
    uint64_t reachable_ = 30 * second, retry_ = second;
    static constexpr uint64_t collection_interval = 5 * second, stale_age = 60 * second;

    static uint64_t after(uint64_t now, uint64_t delay) {
        return delay <= UINT64_MAX - now ? now + delay : UINT64_MAX;
    }

    static uint64_t mix(uint64_t value) {
        value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
        value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
        return value ^ (value >> 31);
    }

    size_t bucket(Address address, size_t capacity) const {
        uint64_t lo, hi;
        memcpy(&lo, address.bytes, sizeof(lo));
        memcpy(&hi, address.bytes + sizeof(lo), sizeof(hi));
        return size_t(mix(lo ^ mix(hi ^ hash_seed_))) & (capacity - 1);
    }

    Node* lookup(Address address) const {
        if (buckets_.count)
            for (auto* node = buckets_[bucket(address, buckets_.count)]; node; node = node->next)
                if (node->address == address)
                    return node;
        return nullptr;
    }

    bool grow_index() {
        if (timers_.count < buckets_.count)
            return true;
        configuration::Buffer<Node*> grown;
        if (buckets_.count > SIZE_MAX / 2)
            return false;
        const auto size = buckets_.count ? 2 * buckets_.count : 16;
        if (!grown.reserve(size))
            return false;
        while (grown.count < size)
            grown.append(nullptr);
        for (auto* head : buckets_)
            while (head) {
                auto* node = head;
                head = head->next;
                auto& chain = grown[bucket(node->address, size)];
                node->next = chain;
                chain = node;
            }
        buckets_ = static_cast<decltype(buckets_)&&>(grown);
        return true;
    }

    void exchange(size_t a, size_t b) {
        auto* left = timers_[a];
        auto* right = timers_[b];
        timers_[a] = right;
        timers_[b] = left;
        right->timer = a;
        left->timer = b;
    }

    void order_timer(size_t at) {
        while (at && timers_[at]->deadline < timers_[(at - 1) / 2]->deadline) {
            const auto parent = (at - 1) / 2;
            exchange(at, parent);
            at = parent;
        }
        while (at < timers_.count / 2) {
            auto child = at * 2 + 1;
            if (child + 1 < timers_.count && timers_[child + 1]->deadline < timers_[child]->deadline)
                ++child;
            if (timers_[at]->deadline <= timers_[child]->deadline)
                break;
            exchange(at, child);
            at = child;
        }
    }

    void arm(Node& node, uint64_t at) {
        node.deadline = at;
        order_timer(node.timer);
    }

    void discard(Node** link) {
        auto* node = *link;
        *link = node->next;
        const auto last = --timers_.count;
        if (node->timer != last) {
            auto* moved = timers_[last];
            timers_[node->timer] = moved;
            moved->timer = node->timer;
            order_timer(moved->timer);
        }
        free(node);
    }

    void discard(Node& node) {
        auto** link = &buckets_[bucket(node.address, buckets_.count)];
        while (*link != &node)
            link = &(*link)->next;
        discard(link);
    }

    void collect(uint64_t now) {
        last_collection_ = now;
        next_forced_collection_ = UINT64_MAX;
        // Reclaim toward the soft threshold, keeping the remaining warm entries.
        const auto target = timers_.count > soft_limit_ ? soft_limit_ : timers_.count - 1;
        for (auto& head : buckets_) {
            auto** link = &head;
            while (auto* node = *link) {
                // Leave unresolved work and active reachability probes alone.
                const auto eligible = node->state == State::stale
                    ? after(node->last_used, collection_interval)
                    : node->state == State::failed ? node->deadline : UINT64_MAX;
                if (eligible != UINT64_MAX && now >= eligible) {
                    discard(link);
                    if (timers_.count == target) {
                        next_forced_collection_ = now;
                        return;
                    }
                } else {
                    if (eligible < next_forced_collection_)
                        next_forced_collection_ = eligible;
                    link = &node->next;
                }
            }
        }
    }

    void mark_stale(Node& node, uint64_t now) {
        node.state = State::stale;
        const auto eligible = after(node.last_used, collection_interval);
        if (eligible < next_forced_collection_)
            next_forced_collection_ = eligible;
        arm(node, after(now, stale_age));
    }

    Node* allocate(Address address, uint64_t now) {
        if (timers_.count &&
            ((timers_.count >= hard_limit_ && now >= next_forced_collection_) ||
             (timers_.count >= soft_limit_ && now >= after(last_collection_, collection_interval))))
            collect(now);
        if (timers_.count >= hard_limit_ || !grow_index() || !timers_.reserve(timers_.count + 1))
            return nullptr;
        auto* storage = malloc(sizeof(Node));
        if (!storage)
            return nullptr;
        auto* node = new (storage) Node{};
        node->address = address;
        node->last_used = now;
        auto& chain = buckets_[bucket(address, buckets_.count)];
        node->next = chain;
        chain = node;
        node->timer = timers_.count;
        timers_.append(node); // Prepaid before publishing the record.
        return node;
    }

public:
    explicit Neighbors(size_t soft_limit = 512, size_t hard_limit = 1024)
        : soft_limit_(soft_limit), hard_limit_(hard_limit) {}

    ~Neighbors() { clear(); }

    /// Set the hash seed on an empty cache.
    void seed(uint64_t value) {
        if (!timers_.count)
            hash_seed_ = value;
    }

    void timers(uint64_t reachable, uint64_t retry) {
        if (reachable)
            reachable_ = reachable;
        if (retry)
            retry_ = retry;
    }

    const Entry* find(Address address) const { return lookup(address); }

    /// Borrowed result, valid until a subsequent mutation can reclaim it.
    const Entry* resolve(Address address, uint64_t now, bool* timers_changed = nullptr) {
        if (!address.unicast())
            return nullptr;
        if (auto* node = lookup(address)) {
            node->last_used = now;
            if (node->state == State::stale ||
                (node->state == State::reachable && now >= node->deadline)) {
                node->state = State::delay;
                arm(*node, after(now, 5 * second));
                if (timers_changed) *timers_changed = true;
            }
            return node;
        }
        auto* node = allocate(address, now);
        if (!node)
            return nullptr;
        node->state = State::incomplete;
        arm(*node, now);
        if (timers_changed) *timers_changed = true;
        return node;
    }

    /** NS/RA source learning creates STALE state, never reachability proof. */
    void learn(Address address, internet::Mac mac, bool router, uint64_t now) {
        if (!mac.unicast())
            return;
        auto* entry = lookup(address);
        if (!entry && address.unicast())
            entry = allocate(address, now);
        if (!entry)
            return;
        entry->last_used = now;
        if (!entry->usable() || entry->state == State::stale || !(entry->mac == mac)) {
            entry->mac = mac;
            mark_stale(*entry, now);
        }
        entry->router = router;
    }

    /** Advertisement processing must not create unsolicited new cache entries.
     * A non-override changed MAC invalidates reachability without replacing it. */
    bool advertise(const Discovery& message, uint64_t now) {
        auto* entry = lookup(message.target);
        if (!entry || message.type != 136)
            return false;
        if (entry->state == State::incomplete || entry->state == State::failed) {
            if (!message.has_mac)
                return false;
            entry->mac = message.mac;
            entry->state = message.solicited ? State::reachable : State::stale;
        } else {
            const bool changed = message.has_mac && !(entry->mac == message.mac);
            if (changed && !message.override_link) {
                if (entry->state == State::reachable) {
                    mark_stale(*entry, now);
                }
                return false;
            }
            if (message.has_mac)
                entry->mac = message.mac;
            if (message.solicited)
                entry->state = State::reachable;
            else if (changed)
                entry->state = State::stale;
        }
        entry->router = message.router;
        entry->last_used = now;
        if (entry->state == State::reachable) {
            entry->attempts = 0;
            arm(*entry, after(now, reachable_));
        } else if (entry->state == State::stale) {
            entry->attempts = 0;
            mark_stale(*entry, now);
        }
        return true;
    }

    void confirm(Address address, uint64_t now) {
        if (auto* entry = lookup(address); entry && entry->usable()) {
            entry->state = State::reachable;
            entry->attempts = 0;
            entry->last_used = now;
            arm(*entry, after(now, reachable_));
        }
    }

    template <class Probe, class Failed> void tick(uint64_t now, Probe probe, Failed failed) {
        // Limit protocol work per owner turn. Remaining due timers keep their
        // deadline and cause an immediate retry after the other owner work.
        constexpr unsigned timer_batch = 64;
        for (unsigned i = 0; i < timer_batch; ++i) {
            const auto at = deadline();
            if (at == UINT64_MAX || at > now)
                break;
            auto& entry = *timers_[0];
            if (entry.state == State::reachable) {
                mark_stale(entry, now);
                continue;
            }
            if (entry.state == State::stale || entry.state == State::failed) {
                discard(entry);
                continue;
            }
            if (entry.state == State::delay) {
                entry.state = State::probe;
                entry.attempts = 0;
            }
            if (entry.attempts == 3) {
                entry.state = State::failed;
                arm(entry, after(now, retry_));
                failed(entry.address);
            } else {
                probe(entry.address, entry.state == State::probe, entry.mac);
                ++entry.attempts;
                arm(entry, after(now, retry_));
            }
        }
        if (!timers_.count && buckets_.count)
            clear();
    }

    uint64_t deadline() const {
        return timers_.count ? timers_[0]->deadline : UINT64_MAX;
    }

    void clear() {
        for (auto* node : timers_)
            free(node);
        timers_.clear();
        buckets_.clear();
        last_collection_ = next_forced_collection_ = 0;
    }
};
}
