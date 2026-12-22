// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <new>
#include <stdint.h>
#include <stdlib.h>

namespace tunix::service {

template <class Record, uint64_t Record::* Member> struct MemberIdentity {
    uint64_t& operator()(Record& record) const {
        return record.*Member;
    }
};

/** Owner-local identity index. Rehashing relocates only bucket links; the
 * owner explicitly retires live records before destroying the index. */
template <class Record, class Key> class OwnerTable {
    Record** buckets_{};
    size_t bucket_count_{}, count_{};
    Record* first_{};

    static uint64_t& identity(Record& record) {
        return Key{}(record);
    }

    static size_t bucket(uint64_t id, size_t count) {
        // Mix the full identity, including keys with tagged low bits.
        id ^= id >> 33;
        id *= 0xff51afd7ed558ccdull;
        id ^= id >> 33;
        return id & (count - 1);
    }

    bool grow() {
        if (bucket_count_ > SIZE_MAX / (2 * sizeof(Record*)))
            return false;
        const size_t count = bucket_count_ ? bucket_count_ * 2 : 16;
        auto** buckets = static_cast<Record**>(calloc(count, sizeof(Record*)));
        if (!buckets)
            return false;
        for (auto* record = first_; record; record = record->next) {
            auto*& head = buckets[bucket(identity(*record), count)];
            record->hash_next = head;
            head = record;
        }
        free(buckets_);
        buckets_ = buckets;
        bucket_count_ = count;
        return true;
    }

public:
    OwnerTable() = default;
    OwnerTable(const OwnerTable&) = delete;
    OwnerTable& operator=(const OwnerTable&) = delete;

    ~OwnerTable() {
        free(buckets_);
    }

    Record* first() const {
        return first_;
    }

    struct Iterator {
        Record* record;

        Record& operator*() const {
            return *record;
        }

        void operator++() {
            record = record->next;
        }

        bool operator!=(Iterator other) const {
            return record != other.record;
        }
    };

    Iterator begin() const {
        return {first_};
    }

    Iterator end() const {
        return {nullptr};
    }

    Record* find(uint64_t id) const {
        if (!id || !bucket_count_)
            return nullptr;
        for (auto* record = buckets_[bucket(id, bucket_count_)]; record; record = record->hash_next)
            if (identity(*record) == id)
                return record;
        return nullptr;
    }

    Record* create(uint64_t id) {
        if (!id || (count_ == bucket_count_ && !grow()))
            return nullptr;
        auto* backing = malloc(sizeof(Record));
        if (!backing)
            return nullptr;
        auto* record = new (backing) Record{};
        identity(*record) = id;
        auto*& head = buckets_[bucket(id, bucket_count_)];
        record->hash_next = head;
        head = record;
        record->next = first_;
        if (first_)
            first_->previous = record;
        first_ = record;
        ++count_;
        return record;
    }

    void remove(Record& record) {
        auto** link = &buckets_[bucket(identity(record), bucket_count_)];
        while (*link != &record)
            link = &(*link)->hash_next;
        *link = record.hash_next;
        if (record.next)
            record.next->previous = record.previous;
        if (record.previous)
            record.previous->next = record.next;
        else
            first_ = record.next;
        record.~Record();
        free(&record);
        if (!--count_) {
            free(buckets_);
            buckets_ = nullptr;
            bucket_count_ = 0;
        }
    }
};
}
