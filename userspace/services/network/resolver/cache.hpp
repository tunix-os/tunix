#pragma once
#include "answer.hpp"

namespace network::resolver {
/** Trusted resolver-policy identity, never a capability supplied by an app.
 * Every policy generation uses a fresh key; old in-flight completions cannot
 * populate a replacement view. Provider identity also separates service restarts.
 */
struct ResolverView {
    uint64_t provider{}, view{}, generation{};

    bool valid() const {
        return provider && view && generation;
    }

    bool operator==(const ResolverView& other) const {
        return provider == other.provider && view == other.view && generation == other.generation;
    }
};

struct CachePolicy {
    unsigned entries = 256, reclaim_steps = 16;
    uint64_t bytes = 4 * 1024 * 1024;
    uint32_t positive_ttl = 86400, negative_ttl = 900;
};

/** Owner-confined four-way result cache over caller-owned prepaid backing.
 * No packet pointers, locks, allocation or cross-owner callbacks. Result copies
 * remain valid through eviction; dropping a cache entry does not clear/copy its
 * large private payload. Storage construction/replacement is outside packet work.
 */
class Cache {
public:
    static constexpr unsigned ways = 4;

    struct Entry {
        ResolverView view;
        Answer answer;
        uint64_t expires{};
        bool used{}, referenced{};
    };

    struct Set {
        Entry entries[ways];
        unsigned hand{};
    };

    struct Statistics {
        uint64_t hits{}, misses{}, expired{}, evicted{}, invalidated{}, uncacheable{}, pressure{};
    };

private:
    Set* sets_;
    unsigned count_, live_{}, hand_{};
    uint64_t seed_;
    uint64_t charged_{};
    CachePolicy policy_;
    Statistics statistics_;

    unsigned bucket(const ResolverView& view, const Name& name) const {
        // Seeded distribution, not authentication; probes remain bounded to four
        // entries even for adversarial collisions. Exclude type for NXDOMAIN reuse.
        uint64_t value = 14695981039346656037ull ^ seed_;
        auto byte = [&](uint8_t b) { value = (value ^ b) * 1099511628211ull; };
        const uint64_t identities[]{view.provider, view.view, view.generation};
        for (auto v : identities)
            for (unsigned i = 0; i < 8; ++i)
                byte(uint8_t(v >> (i * 8)));
        for (unsigned i = 0; i < name.size(); ++i)
            byte(name.data()[i]);
        value ^= value >> 32;
        return unsigned(value) & (count_ - 1);
    }

    static bool wildcard(const Answer& answer) {
        return answer.kind == AnswerKind::nxdomain && !answer.aliases;
    }

    unsigned limit() const {
        const auto by_bytes = policy_.bytes / sizeof(Entry);
        return by_bytes < policy_.entries ? unsigned(by_bytes) : policy_.entries;
    }

    void drop(Entry& entry) {
        if (entry.used) {
            charged_ -= sizeof(Entry) + entry.answer.addresses.backing_bytes();
            entry.answer.addresses.clear();
            entry.used = false;
            --live_;
        }
    }

    bool usable(Entry& entry, uint64_t now) {
        if (entry.used && now >= entry.expires) {
            drop(entry);
            ++statistics_.expired;
        }
        return entry.used;
    }

    bool reclaim(unsigned& remaining, uint64_t now, bool age) {
        while (remaining) {
            --remaining;
            auto& entry = sets_[hand_ / ways].entries[hand_ % ways];
            hand_ = (hand_ + 1) & (capacity() - 1);
            if (!entry.used)
                continue;
            if (age && now >= entry.expires) {
                drop(entry);
                ++statistics_.expired;
                return true;
            }
            if (entry.referenced) {
                entry.referenced = false;
                continue;
            }
            drop(entry);
            ++statistics_.evicted;
            return true;
        }
        return false;
    }

    static bool supported(Type type) {
        return type == Type::a || type == Type::aaaa || type == Type::ptr || type == Type::cname;
    }

    static bool shape(const Answer& answer) {
        if (answer.aliases > Answer::maximum_aliases ||
            (!answer.aliases && answer.canonical != answer.queried) ||
            (answer.kind == AnswerKind::positive && answer.type == Type::cname &&
             answer.count != 1))
            return false;
        if (answer.type != Type::a && answer.type != Type::aaaa && answer.type != Type::ptr &&
            answer.type != Type::cname)
            return false;
        if (answer.kind == AnswerKind::positive) {
            return answer.count &&
                   ((answer.type == Type::a || answer.type == Type::aaaa)
                       ? answer.count == answer.addresses.size()
                       : answer.count <= Answer::maximum_targets);
        }
        return (answer.kind == AnswerKind::nodata || answer.kind == AnswerKind::nxdomain) &&
               !answer.count;
    }

public:
    /** Storage must be value-initialized and exclusive for this Cache lifetime.
     * Power-of-two sets and the 1024-set profile cap bound indexes/accounting.
     */
    Cache(Set* storage, unsigned sets, uint64_t seed) : sets_(storage), count_(sets), seed_(seed) {
        if (!storage || !sets || (sets & (sets - 1)) || sets > 1024) {
            sets_ = nullptr;
            count_ = 0;
        }
        if (policy_.entries > capacity())
            policy_.entries = capacity();
    }

    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;

    unsigned capacity() const {
        return count_ * ways;
    }

    unsigned entries() const {
        return live_;
    }

    uint64_t charged_bytes() const {
        return charged_;
    }

    uint64_t backing_bytes() const {
        return uint64_t(count_) * sizeof(Set);
    }

    const Statistics& statistics() const {
        return statistics_;
    }

    /** Owner-boundary update. Reducing limits evicts cached values, never live
     * application results. This does not resize/free the caller's backing.
     */
    bool configure(const CachePolicy& policy) {
        if (!count_ || policy.entries > capacity() || !policy.reclaim_steps ||
            policy.reclaim_steps > 8192 || policy.positive_ttl > 0x7fffffffu ||
            policy.negative_ttl > 0x7fffffffu)
            return false;
        policy_ = policy;
        auto steps = capacity() * 2;
        while (live_ > limit() || charged_ > policy_.bytes)
            if (!reclaim(steps, 0, false))
                return false;
        return true;
    }

    void clear() {
        for (unsigned i = 0; i < count_; ++i)
            for (auto& e : sets_[i].entries)
                drop(e);
    }

    bool get(const ResolverView& view, const Name& name, Type type, uint64_t now, Answer& result) {
        if (!count_ || !view.valid() || !limit() || !supported(type)) {
            ++statistics_.misses;
            return false;
        }
        for (auto& e : sets_[bucket(view, name)].entries) {
            if (!usable(e, now) || !(e.view == view) || e.answer.queried != name ||
                (e.answer.type != type && !wildcard(e.answer)))
                continue;
            e.referenced = true;
            ++statistics_.hits;
            result = e.answer;
            result.type = type;
            result.ttl = uint32_t((e.expires - now) / 1000000000ull);
            return true;
        }
        ++statistics_.misses;
        return false;
    }

    bool put(const ResolverView& view, const Answer& answer, uint64_t now) {
        if (!count_ || !view.valid() || !shape(answer)) {
            ++statistics_.uncacheable;
            return false;
        }
        auto& set = sets_[bucket(view, answer.queried)];
        for (auto& e : set.entries) {
            if (!usable(e, now) || !(e.view == view) || e.answer.queried != answer.queried)
                continue;
            if (e.answer.type == answer.type || wildcard(e.answer) || wildcard(answer)) {
                drop(e);
                ++statistics_.invalidated;
            }
        }
        const bool positive = answer.kind == AnswerKind::positive;
        uint32_t ttl = lesser(received_ttl(answer.ttl),
                              positive ? policy_.positive_ttl : policy_.negative_ttl);
        const auto charge = sizeof(Entry) + answer.addresses.backing_bytes();
        if (!limit() || charge > policy_.bytes || !ttl || (!positive && !answer.negative_proof) ||
            now >= UINT64_MAX - 1) {
            ++statistics_.uncacheable;
            return false;
        }
        Entry* chosen = nullptr;
        for (auto& e : set.entries)
            if (!usable(e, now)) {
                chosen = &e;
                break;
            }
        if (!chosen) {
            // Local second chance bounds collision eviction to at most eight probes.
            for (unsigned i = 0; i < ways * 2; ++i) {
                auto& e = set.entries[set.hand++ % ways];
                if (e.referenced) {
                    e.referenced = false;
                    continue;
                }
                chosen = &e;
                drop(e);
                ++statistics_.evicted;
                break;
            }
        }
        auto steps = policy_.reclaim_steps;
        while (chosen && (live_ >= limit() || charged_ > policy_.bytes - charge))
            if (!reclaim(steps, now, true))
                chosen = nullptr;
        if (!chosen) {
            ++statistics_.pressure;
            return false;
        }
        const auto duration = uint64_t(ttl) * 1000000000ull;
        const auto expiry = duration >= UINT64_MAX - now ? UINT64_MAX - 1 : now + duration;
        chosen->view = view;
        chosen->answer = answer;
        chosen->expires = expiry;
        chosen->referenced = chosen->used = true;
        ++live_;
        charged_ += charge;
        return true;
    }
};
}
