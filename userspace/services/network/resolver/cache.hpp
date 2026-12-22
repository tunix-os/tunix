// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "answer.hpp"
#include <new>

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
    // Match the systemd-resolved unicast cache entry default.
    unsigned entries = 4096, reclaim_steps = 16;
    uint64_t bytes = 4 * 1024 * 1024;
    uint32_t positive_ttl = 86400, negative_ttl = 900;
};

/** Owner-confined DNS result cache. The hash index and records grow on
 * insertion. An intrusive LRU list bounds pressure work independently of size.
 * Answer copies retain their own backing even after the record is retired.
 */
class Cache {
public:
    struct Entry {
        ResolverView view;
        Answer answer;
        uint64_t expires{}, hash{};
        Entry *hash_next{}, *older{}, *newer{};
    };

    struct Statistics {
        uint64_t hits{}, misses{}, expired{}, evicted{}, invalidated{}, uncacheable{}, pressure{};
    };

private:
    Entry** buckets_{};
    size_t bucket_count_{};
    Entry *oldest_{}, *newest_{};
    unsigned live_{};
    uint64_t seed_;
    uint64_t charged_{};
    CachePolicy policy_;
    Statistics statistics_;

    uint64_t hash(const ResolverView& view, const Name& name) const {
        // Exclude type so a name-wide NXDOMAIN can invalidate every RR type.
        uint64_t value = 14695981039346656037ull ^ seed_;
        auto byte = [&](uint8_t b) { value = (value ^ b) * 1099511628211ull; };
        const uint64_t identities[]{view.provider, view.view, view.generation};
        for (auto v : identities)
            for (unsigned i = 0; i < 8; ++i)
                byte(uint8_t(v >> (i * 8)));
        for (unsigned i = 0; i < name.size(); ++i)
            byte(name.data()[i]);
        return value ^ (value >> 32);
    }

    Entry* lookup_bucket(uint64_t value) const {
        return bucket_count_ ? buckets_[value & (bucket_count_ - 1)] : nullptr;
    }

    bool resize_index(size_t count) {
        auto** buckets = static_cast<Entry**>(calloc(count, sizeof(Entry*)));
        if (!buckets)
            return false;
        for (auto* e = oldest_; e; e = e->newer) {
            auto*& head = buckets[e->hash & (count - 1)];
            e->hash_next = head;
            head = e;
        }
        free(buckets_);
        buckets_ = buckets;
        bucket_count_ = count;
        return true;
    }

    static bool wildcard(const Answer& answer) {
        return answer.kind == AnswerKind::nxdomain && !answer.aliases;
    }

    void unlink_age(Entry& e) {
        if (e.older)
            e.older->newer = e.newer;
        else
            oldest_ = e.newer;
        if (e.newer)
            e.newer->older = e.older;
        else
            newest_ = e.older;
    }

    void append(Entry& e) {
        e.older = newest_;
        e.newer = nullptr;
        if (newest_)
            newest_->newer = &e;
        else
            oldest_ = &e;
        newest_ = &e;
    }

    void drop(Entry& e) {
        auto** link = &buckets_[e.hash & (bucket_count_ - 1)];
        while (*link != &e)
            link = &(*link)->hash_next;
        *link = e.hash_next;
        unlink_age(e);
        charged_ -=
            sizeof(Entry) + e.answer.addresses.backing_bytes() + e.answer.targets.backing_bytes();
        e.~Entry();
        free(&e);
        --live_;
    }

    void trim_index() {
        if (!live_) {
            free(buckets_);
            buckets_ = nullptr;
            bucket_count_ = 0;
        } else if (bucket_count_ > 16 && live_ <= bucket_count_ / 4) {
            size_t count = bucket_count_ / 2;
            while (count > 16 && live_ <= count / 4)
                count /= 2;
            resize_index(count); // An allocation failure leaves the old index intact.
        }
    }

    void reclaim(uint64_t now) {
        if (now >= oldest_->expires)
            ++statistics_.expired;
        else
            ++statistics_.evicted;
        drop(*oldest_);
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
            return answer.count && ((answer.type == Type::a || answer.type == Type::aaaa)
                                        ? answer.count == answer.addresses.size()
                                        : answer.count == answer.targets.size());
        }
        return (answer.kind == AnswerKind::nodata || answer.kind == AnswerKind::nxdomain) &&
               !answer.count;
    }

public:
    explicit Cache(uint64_t seed) : seed_(seed) {}

    ~Cache() {
        clear();
    }

    Cache(const Cache&) = delete;
    Cache& operator=(const Cache&) = delete;

    unsigned entries() const {
        return live_;
    }

    uint64_t charged_bytes() const {
        return charged_;
    }

    uint64_t index_bytes() const {
        return uint64_t(bucket_count_) * sizeof(Entry*);
    }

    const Statistics& statistics() const {
        return statistics_;
    }

    /** Owner-boundary update. Shrinking evicts only cached copies. */
    bool configure(const CachePolicy& policy) {
        if (!policy.reclaim_steps || policy.reclaim_steps > 8192 ||
            policy.positive_ttl > 0x7fffffffu || policy.negative_ttl > 0x7fffffffu)
            return false;
        policy_ = policy;
        while (live_ > policy.entries || charged_ > policy.bytes)
            reclaim(0);
        trim_index();
        return true;
    }

    void clear() {
        while (oldest_)
            drop(*oldest_);
        trim_index();
    }

    bool get(const ResolverView& view, const Name& name, Type type, uint64_t now, Answer& result) {
        if (!bucket_count_ || !view.valid() || !supported(type)) {
            ++statistics_.misses;
            return false;
        }
        const auto value = hash(view, name);
        const auto before = live_;
        for (auto* e = lookup_bucket(value); e;) {
            auto* next = e->hash_next;
            if (now >= e->expires) {
                drop(*e);
                ++statistics_.expired;
            } else if (e->hash == value && e->view == view && e->answer.queried == name &&
                       (e->answer.type == type || wildcard(e->answer))) {
                if (e != newest_) {
                    unlink_age(*e);
                    append(*e);
                }
                result = e->answer;
                result.type = type;
                result.ttl = uint32_t((e->expires - now) / 1000000000ull);
                ++statistics_.hits;
                if (before != live_)
                    trim_index();
                return true;
            }
            e = next;
        }
        ++statistics_.misses;
        if (before != live_)
            trim_index();
        return false;
    }

    bool put(const ResolverView& view, const Answer& answer, uint64_t now) {
        if (!view.valid() || !shape(answer)) {
            ++statistics_.uncacheable;
            return false;
        }
        const auto value = hash(view, answer.queried);
        for (auto* e = lookup_bucket(value); e;) {
            auto* next = e->hash_next;
            if (now >= e->expires) {
                drop(*e);
                ++statistics_.expired;
            } else if (e->hash == value && e->view == view && e->answer.queried == answer.queried &&
                       (e->answer.type == answer.type || wildcard(e->answer) || wildcard(answer))) {
                drop(*e);
                ++statistics_.invalidated;
            }
            e = next;
        }
        const bool positive = answer.kind == AnswerKind::positive;
        const uint32_t ttl = lesser(received_ttl(answer.ttl),
                                    positive ? policy_.positive_ttl : policy_.negative_ttl);
        const auto charge =
            sizeof(Entry) + answer.addresses.backing_bytes() + answer.targets.backing_bytes();
        if (!policy_.entries || charge > policy_.bytes || !ttl ||
            (!positive && !answer.negative_proof) || now >= UINT64_MAX - 1) {
            ++statistics_.uncacheable;
            trim_index();
            return false;
        }
        auto steps = policy_.reclaim_steps;
        while (steps && (live_ >= policy_.entries || charged_ > policy_.bytes - charge)) {
            --steps;
            reclaim(now);
        }
        if (live_ >= policy_.entries || charged_ > policy_.bytes - charge ||
            (live_ == bucket_count_ && (bucket_count_ > SIZE_MAX / (2 * sizeof(Entry*)) ||
                                        !resize_index(bucket_count_ ? bucket_count_ * 2 : 16)))) {
            ++statistics_.pressure;
            trim_index();
            return false;
        }
        auto* backing = malloc(sizeof(Entry));
        if (!backing) {
            ++statistics_.pressure;
            trim_index();
            return false;
        }
        const auto duration = uint64_t(ttl) * 1000000000ull;
        const auto expiry = duration >= UINT64_MAX - now ? UINT64_MAX - 1 : now + duration;
        auto*& head = buckets_[value & (bucket_count_ - 1)];
        auto* entry = new (backing) Entry{view, answer, expiry, value, head};
        head = entry;
        append(*entry);
        ++live_;
        charged_ += charge;
        return true;
    }
};
}
