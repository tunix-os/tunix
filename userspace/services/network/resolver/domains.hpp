// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "name.hpp"
#include "../configuration/buffer.hpp"

namespace network::resolver {
/** Count DNS labels, excluding the root. Names already enforce wire framing. */
inline unsigned labels(const Name& name) {
    unsigned count = 0;
    for (unsigned at = 0; at + 1 < name.size(); at += name.data()[at] + 1)
        ++count;
    return count;
}

/** Pure longest-suffix selection over trusted, already-admitted scopes.
 * Scope values are identities, not capabilities. A publisher must independently
 * validate attachment lifetimes, upstream authority and contribution precedence.
 * Equal-best scopes are retained together; iteration order is configuration order.
 * A root rule is an explicit catch-all, distinct from having no matching rule.
 */
template <unsigned Capacity = 16> class DomainRoutes {
    static_assert(Capacity && Capacity <= 64);

public:
    struct Rule {
        Name domain;
        uint64_t scope{};
    };

    struct Selection {
        uint64_t rules{};
        unsigned specificity{};

        bool matched() const {
            return rules != 0;
        }
    };

private:
    Rule rules_[Capacity];
    unsigned count_{};

public:
    bool add(const Name& domain, uint64_t scope) {
        if (!scope || count_ == Capacity)
            return false;
        for (unsigned i = 0; i < count_; ++i)
            if (rules_[i].scope == scope && rules_[i].domain == domain)
                return false;
        rules_[count_++] = {domain, scope};
        return true;
    }

    unsigned count() const {
        return count_;
    }

    const Rule* rule(unsigned index) const {
        return index < count_ ? &rules_[index] : nullptr;
    }

    Selection select(const Name& question) const {
        Selection out;
        for (unsigned i = 0; i < count_; ++i) {
            const auto& r = rules_[i];
            if (!r.domain.encloses(question))
                continue;
            const auto depth = labels(r.domain);
            if (!out.matched() || depth > out.specificity)
                out = {uint64_t(1) << i, depth};
            else if (depth == out.specificity)
                out.rules |= uint64_t(1) << i;
        }
        return out;
    }
};

/** Immutable candidate snapshot for one caller name. Search suffixes contain no
 * routing authority; route-only domains must never be passed as suffixes here.
 * Caller chooses allow_search from presentation syntax (a terminal dot forbids
 * search). Every candidate remains a separate absolute cache/coalescing key.
 * An executor must retain one overall deadline and frozen policy for the sequence.
 */
class SearchCandidates {
    configuration::Buffer<Name> names_;

    bool add(const Name& name) {
        for (const auto& existing : names_)
            if (existing == name)
                return true;
        return names_.append(name);
    }

    static bool join(const Name& name, const Name& suffix, Name& out) {
        const auto size = name.size() - 1 + suffix.size();
        if (size > 255 || name.root())
            return false;
        uint8_t wire[255];
        memcpy(wire, name.data(), name.size() - 1);
        memcpy(wire + name.size() - 1, suffix.data(), suffix.size());
        size_t at = 0;
        return Name::decode(wire, size, at, out) && at == size;
    }

public:
    /** Prepare atomically. Impossible overlong expansions are omitted, not
     * truncated; the exact absolute name is always retained. ndots is 0..15.
     */
    bool prepare(const Name& name, const Name* suffixes, size_t count, unsigned ndots,
                 bool allow_search) {
        if ((count && !suffixes) || ndots > 15)
            return false;
        SearchCandidates next;
        const bool exact_first = !allow_search || name.root() || labels(name) - 1 >= ndots;
        if (exact_first && !next.add(name))
            return false;
        if (allow_search && !name.root())
            for (size_t i = 0; i < count; ++i) {
                Name expanded;
                if (join(name, suffixes[i], expanded) && !next.add(expanded))
                    return false;
            }
        if (!exact_first && !next.add(name))
            return false;
        *this = static_cast<SearchCandidates&&>(next);
        return true;
    }

    size_t count() const {
        return names_.count;
    }

    const Name* candidate(size_t index) const {
        return index < names_.count ? &names_[index] : nullptr;
    }
};
}
