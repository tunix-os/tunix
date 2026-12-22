// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "answer.hpp"

namespace network::resolver {
enum class ContinuationStatus { followup, complete, invalid, capacity };

/** One owner-local lookup path spanning multiple wire transactions.
 * Preserve the original resolver view and client/wire deadline outside this
 * object. Received selections must come from that lookup's matched transactions.
 * Alias expiry is absolute: a slow follow-up cannot reset an earlier CNAME TTL.
 */
class Continuation {
    ResultList<Name, 2> visited_;
    unsigned maximum_{};
    Type type_{};
    uint64_t alias_expiry_ = UINT64_MAX, received_{};
    bool done_{};

public:
    bool begin(const Name& name, Type type, uint64_t now,
               unsigned maximum = Answer::maximum_aliases) {
        if (visited_.size() || !maximum || maximum > Answer::maximum_aliases || now == UINT64_MAX ||
            (type != Type::a && type != Type::aaaa && type != Type::ptr && type != Type::cname))
            return false;
        if (!visited_.append(name))
            return false;
        maximum_ = maximum;
        type_ = type;
        received_ = now;
        return true;
    }

    const Name& next_name() const {
        return visited_[visited_.size() ? visited_.size() - 1 : 0];
    }

    bool done() const {
        return done_;
    }

    /** Failed steps preserve this path and output. A followup changes only the
     * path; complete publishes an owning result keyed by the original question.
     * Zero-TTL aliases remain usable for this lookup but prevent combined caching.
     */
    ContinuationStatus consume(const Selection& selection, uint64_t received, Answer& result) {
        const auto& local = selection.answer;
        const auto& path = selection.path;
        const auto points = path.visited.size();
        if (!visited_.size() || done_ || received < received_ || received == UINT64_MAX ||
            local.type != type_ || local.queried != next_name() || !points ||
            points != local.aliases + 1 || points > Answer::maximum_aliases + 1 ||
            path.visited[0] != local.queried || path.visited[points - 1] != local.canonical)
            return ContinuationStatus::invalid;
        if (local.aliases > maximum_ - (visited_.size() - 1))
            return ContinuationStatus::capacity;
        for (unsigned i = 1; i < points; ++i) {
            for (unsigned j = 0; j < visited_.size(); ++j)
                if (path.visited[i] == visited_[j])
                    return ContinuationStatus::invalid;
            for (unsigned j = 1; j < i; ++j)
                if (path.visited[i] == path.visited[j])
                    return ContinuationStatus::invalid;
        }
        const bool follow = local.kind == AnswerKind::followup;
        if (follow && (!local.aliases || local.count || local.negative_proof))
            return ContinuationStatus::invalid;
        if (!follow && local.kind != AnswerKind::positive && local.kind != AnswerKind::nodata &&
            local.kind != AnswerKind::nxdomain)
            return ContinuationStatus::invalid;
        uint64_t expiry = alias_expiry_;
        if (local.aliases) {
            const auto duration = uint64_t(received_ttl(path.ttl)) * 1000000000ull;
            const auto until =
                duration >= UINT64_MAX - received ? UINT64_MAX - 1 : received + duration;
            if (until < expiry)
                expiry = until;
            // Prepare the expanded history before modifying the live path.
            auto visited = visited_;
            for (unsigned i = 1; i < points; ++i)
                if (!visited.append(path.visited[i]))
                    return ContinuationStatus::capacity;
            visited_ = visited;
        }
        alias_expiry_ = expiry;
        received_ = received;
        if (follow)
            return ContinuationStatus::followup;
        Answer completed = local;
        completed.queried = visited_[0];
        completed.aliases = visited_.size() - 1;
        if (completed.aliases) {
            const auto seconds = expiry <= received ? 0 : (expiry - received) / 1000000000ull;
            completed.ttl = lesser(completed.ttl, uint32_t(seconds));
        }
        done_ = true;
        result = completed;
        return ContinuationStatus::complete;
    }
};
}
