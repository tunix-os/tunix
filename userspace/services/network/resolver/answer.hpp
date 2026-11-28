/*	$KAME: getaddrinfo.c,v 1.15 2000/07/09 04:37:24 itojun Exp $	*/

/*-
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (C) 1995, 1996, 1997, and 1998 WIDE Project.
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 * 3. Neither the name of the project nor the names of its contributors
 *    may be used to endorse or promote products derived from this software
 *    without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE PROJECT AND CONTRIBUTORS ``AS IS'' AND
 * ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
 * ARE DISCLAIMED.  IN NO EVENT SHALL THE PROJECT OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS
 * OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION)
 * HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
 * LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY
 * OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF
 * SUCH DAMAGE.
 */

#pragma once
#include "wire.hpp"
#include "result_list.hpp"
#include <stdlib.h>

namespace network::resolver {
enum class AnswerKind { positive, nodata, nxdomain, followup };
enum class SelectionStatus { okay, invalid, capacity, unsupported, referral };

/** Owned result; no field points into a received DNS message or cache entry.
 * ttl is the minimum remaining lifetime across the relevant alias path/RRset.
 * A negative result is cacheable only with an applicable SOA proof and nonzero TTL.
 * Bounds are private profiles, not fixed public resolver ABI limits.
 */
struct Answer {
    static constexpr unsigned maximum_aliases = 16; // systemd-resolved CNAME_REDIRECTS_MAX.
    AnswerKind kind = AnswerKind::nodata;
    Name queried, canonical;
    Type type = Type::a;
    uint32_t ttl{};
    unsigned aliases{}, count{};
    AddressList addresses; ///< A uses first four bytes; AAAA all sixteen.
    ResultList<Name, 1> targets; ///< PTR or explicitly queried CNAME targets.
    bool negative_proof{};
};

/** Retained only when a CNAME-only response needs a further network question.
 * A coordinator must combine paths and enforce the same bound across messages;
 * resetting this history at each packet would permit cross-packet alias loops.
 */
struct AliasPath {
    ResultList<Name, 2> visited;
    uint32_t ttl = UINT32_MAX;
};

struct Selection {
    Answer answer;
    AliasPath path;
};

struct SelectionPolicy {
    unsigned aliases = Answer::maximum_aliases;
    unsigned addresses = 0; ///< Optional caller policy. Zero admits the DNS wire extent.
    unsigned targets = 0;   ///< Zero admits the DNS wire extent.

    bool valid() const {
        return aliases && aliases <= Answer::maximum_aliases && addresses <= UINT16_MAX &&
               targets <= UINT16_MAX;
    }
};

/** One reusable owner-private workspace. Decode each RR once rather than
 * repeating compressed-name walks for every alias hop. Records borrow input
 * only during selection; the resulting Selection is entirely owning.
 */
struct AnswerWorkspace {
private:
    Record small_[16];
    Record* large_ = nullptr;
    unsigned capacity_ = 0;
    unsigned* result_slots_ = nullptr;
    unsigned result_capacity_{}, result_mask_{};

public:
    struct WireValue {
        const uint8_t* bytes;
        unsigned size;
    };

private:
    template<class At> unsigned& result_slot(WireValue key, At at) {
        uint64_t hash = 14695981039346656037ull;
        for (unsigned i = 0; i < key.size; ++i)
            hash = (hash ^ key.bytes[i]) * 1099511628211ull;
        hash ^= hash >> 32;
        auto position = unsigned(hash) & result_mask_;
        while (const auto index = result_slots_[position]) {
            const auto candidate = at(index - 1);
            if (candidate.size == key.size && !memcmp(candidate.bytes, key.bytes, key.size))
                break;
            position = (position + 1) & result_mask_;
        }
        return result_slots_[position];
    }

public:
    Record* records = small_;
    unsigned count{};

    AnswerWorkspace() = default;
    AnswerWorkspace(const AnswerWorkspace&) = delete;
    AnswerWorkspace& operator=(const AnswerWorkspace&) = delete;
    ~AnswerWorkspace() {
        free(result_slots_);
        free(large_);
    }

    /** Keep the usual small RRset linear. Larger sets index into the owning
     * result by ordinal so growing its backing cannot stale the hash table. */
    template<class At> bool classify(unsigned used, WireValue key, At at, bool& duplicate) {
        if (used < 8) {
            duplicate = false;
            for (unsigned i = 0; i < used && !duplicate; ++i) {
                const auto candidate = at(i);
                duplicate = candidate.size == key.size &&
                            !memcmp(candidate.bytes, key.bytes, key.size);
            }
            return true;
        }
        if (!result_mask_) {
            unsigned slots = 16;
            while (slots < count * 2)
                slots *= 2;
            if (slots > result_capacity_) {
                auto* storage = static_cast<unsigned*>(malloc(slots * sizeof(unsigned)));
                if (!storage)
                    return false;
                free(result_slots_);
                result_slots_ = storage;
                result_capacity_ = slots;
            }
            memset(result_slots_, 0, slots * sizeof(unsigned));
            result_mask_ = slots - 1;
            for (unsigned i = 0; i < used; ++i)
                result_slot(at(i), at) = i + 1;
        }
        auto& slot = result_slot(key, at);
        duplicate = slot != 0;
        if (!duplicate)
            slot = used + 1;
        return true;
    }

    SelectionStatus load(const Response& response) {
        count = 0;
        result_mask_ = 0;
        if (!response.records_fit())
            return SelectionStatus::invalid;

        const auto needed = response.record_count();
        records = small_;
        if (needed > sizeof(small_) / sizeof(*small_)) {
            if (needed > capacity_) {
                // The aggregate records are populated by the iterator before use.
                auto* storage = static_cast<Record*>(malloc(sizeof(Record) * needed));
                if (!storage)
                    return SelectionStatus::capacity;
                free(large_);
                large_ = storage;
                capacity_ = needed;
            }
            records = large_;
        }
        auto it = response.records();
        while (!it.done()) {
            if (!it.next(records[count])) {
                count = 0;
                return SelectionStatus::invalid;
            }
            ++count;
        }
        return it.offset() == response.packet.size ? SelectionStatus::okay : SelectionStatus::invalid;
    }
};

inline uint32_t received_ttl(uint32_t ttl) {
    return ttl & 0x80000000u ? 0 : ttl;
}

inline uint32_t lesser(uint32_t a, uint32_t b) {
    return a < b ? a : b;
}

/** Select only answer-section IN data at the exact requested owner or an
 * explicitly connected CNAME target. This adapts getanswer's canonical-owner
 * filtering; native graph traversal is order independent and validates every
 * followed alias owner. Authority/additional data never supplies addresses.
 * Failed selection preserves output; workspace is scratch and may change.
 */
inline SelectionStatus select_answer(const Response& response, AnswerWorkspace& workspace,
                                     Selection& result, const SelectionPolicy& policy = {}) {
    if (!policy.valid())
        return SelectionStatus::invalid;
    const auto loaded = workspace.load(response);
    if (loaded != SelectionStatus::okay)
        return loaded;
    if (response.rcode != 0 && response.rcode != 3)
        return SelectionStatus::unsupported;
    const auto type = response.question.type;
    if (type != Type::a && type != Type::aaaa && type != Type::ptr && type != Type::cname)
        return SelectionStatus::unsupported;
    Selection prepared;
    auto& answer = prepared.answer;
    answer.queried = answer.canonical = response.question.name;
    answer.type = type;
    if (!prepared.path.visited.append(answer.queried))
        return SelectionStatus::capacity;
    for (;;) {
        bool alias = false, data = false;
        Name target;
        uint32_t alias_ttl = UINT32_MAX;
        for (unsigned i = 0; i < workspace.count; ++i) {
            const auto& r = workspace.records[i];
            if (r.section || r.klass != 1 || r.owner != answer.canonical)
                continue;
            if (r.type == Type::cname) {
                Name next;
                if (!response.name_data(r, next) || (alias && next != target))
                    return SelectionStatus::invalid;
                target = next;
                alias = true;
                alias_ttl = lesser(alias_ttl, received_ttl(r.ttl));
            } else if (unsigned(r.type) != 24 && unsigned(r.type) != 25 && unsigned(r.type) != 30 &&
                       unsigned(r.type) != 46 && unsigned(r.type) != 47)
                data = true; // DNSSEC metadata may accompany CNAME; ordinary data may not.
        }
        if (alias && data)
            return SelectionStatus::invalid;
        if (!alias || type == Type::cname)
            break;
        for (unsigned i = 0; i < prepared.path.visited.size(); ++i)
            if (prepared.path.visited[i] == target)
                return SelectionStatus::invalid;
        if (answer.aliases == policy.aliases)
            return SelectionStatus::capacity;
        ++answer.aliases;
        if (!prepared.path.visited.append(target))
            return SelectionStatus::capacity;
        prepared.path.ttl = lesser(prepared.path.ttl, alias_ttl);
        answer.canonical = target;
    }
    uint32_t ttl = prepared.path.ttl;
    for (unsigned i = 0; i < workspace.count; ++i) {
        const auto& r = workspace.records[i];
        if (r.section || r.klass != 1 || r.type != type || r.owner != answer.canonical)
            continue;
        ttl = lesser(ttl, received_ttl(r.ttl));
        bool duplicate = false;
        if (type == Type::a || type == Type::aaaa) {
            const unsigned size = type == Type::a ? 4 : 16;
            if (r.data.size != size)
                return SelectionStatus::invalid;
            if (!workspace.classify(answer.count, {r.data.data, size},
                                    [&](unsigned i) {
                                        return AnswerWorkspace::WireValue{answer.addresses[i], size};
                                    }, duplicate))
                return SelectionStatus::capacity;
            if (!duplicate) {
                if ((policy.addresses && answer.count == policy.addresses) ||
                    !answer.addresses.append(r.data.data, size))
                    return SelectionStatus::capacity;
                ++answer.count;
            }
        } else {
            Name target;
            if (!response.name_data(r, target))
                return SelectionStatus::invalid;
            if (!workspace.classify(answer.count, {target.data(), target.size()},
                                    [&](unsigned i) {
                                        const auto& n = answer.targets[i];
                                        return AnswerWorkspace::WireValue{n.data(), n.size()};
                                    }, duplicate))
                return SelectionStatus::capacity;
            if (!duplicate) {
                if ((policy.targets && answer.count == policy.targets) ||
                    !answer.targets.append(target))
                    return SelectionStatus::capacity;
                ++answer.count;
            }
        }
    }
    if (answer.count) {
        if (response.rcode)
            return SelectionStatus::invalid;
        answer.kind = AnswerKind::positive;
        answer.ttl = ttl;
        result = prepared;
        return SelectionStatus::okay;
    }

    // Most-specific enclosing authority SOA proves negative lifetime. A same-
    // sized duplicate can only shorten it; an unrelated SOA contributes nothing.
    unsigned closest = 0;
    uint32_t negative_ttl = 0;
    unsigned referral = 0;
    bool dname = false;
    for (unsigned i = 0; i < workspace.count; ++i) {
        const auto& r = workspace.records[i];
        if (r.klass != 1)
            continue;
        if (!r.section && unsigned(r.type) == 39 && r.owner != answer.canonical &&
            r.owner.encloses(answer.canonical))
            dname = true;
        if (r.section != 1 || !r.owner.encloses(answer.canonical))
            continue;
        if (unsigned(r.type) == 2 && r.owner.size() > referral)
            referral = r.owner.size();
        if (r.type != Type::soa)
            continue;
        uint32_t bound;
        if (!response.soa_ttl(r, bound))
            return SelectionStatus::invalid;
        const auto specificity = r.owner.size();
        if (specificity > closest) {
            closest = specificity;
            negative_ttl = bound;
        } else if (specificity == closest)
            negative_ttl = lesser(negative_ttl, bound);
    }
    if (closest && referral > closest)
        return SelectionStatus::referral;
    if (closest) {
        answer.negative_proof = true;
        answer.ttl = lesser(prepared.path.ttl, negative_ttl);
    }
    if (response.rcode == 3)
        answer.kind = AnswerKind::nxdomain;
    else if (closest)
        answer.kind = AnswerKind::nodata;
    else if (dname)
        return SelectionStatus::unsupported; // Require synthesized CNAME for DNAME.
    else if (answer.aliases) {
        answer.kind = AnswerKind::followup;
        answer.ttl = prepared.path.ttl;
    } else if (referral)
        return SelectionStatus::referral;
    else
        answer.kind = AnswerKind::nodata; // Empty NOERROR without SOA is usable but never cached.
    result = prepared;
    return SelectionStatus::okay;
}
}
