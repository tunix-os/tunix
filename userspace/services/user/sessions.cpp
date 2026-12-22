// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "sessions.hpp"
#include "database.hpp"
#include "protocol.hpp"
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <new>

namespace service::users {
Sessions::~Sessions() {
    while (auto* node = entries_.lower_bound(0))
        close(uint64_t(node->key));
}

int Sessions::open(const tunix_user_session& record, bool restore) {
    if (!record.identity || !record.terminal || !record.generation || record.pid <= 0 ||
        record.uid == UINT32_MAX || !Database::name_valid(record.name) ||
        !canonical(record.name, sizeof(record.name)) ||
        !canonical(record.terminal_name, sizeof(record.terminal_name)))
        return EINVAL;
    for (auto byte : record.reserved)
        if (byte)
            return EINVAL;
    if (const auto* node = entries_.find(record.identity)) {
        if (!restore)
            return EALREADY;
        const auto& previous = static_cast<const Entry*>(node->object)->record;
        return previous.terminal == record.terminal && previous.generation == record.generation &&
                       previous.pid == record.pid && previous.uid == record.uid &&
                       !strcmp(previous.name, record.name)
                   ? 0
                   : ESTALE;
    }
    void* memory = malloc(sizeof(Entry));
    if (!memory)
        return ENOMEM;
    auto* entry = new (memory) Entry{{}, record};
    if (!entries_.insert(entry->node, record.identity, entry)) {
        free(entry);
        return EALREADY;
    }
    return 0;
}

int Sessions::close(uint64_t identity) {
    if (!identity)
        return EINVAL;
    auto* node = entries_.find(identity);
    if (!node)
        return ENOENT;
    auto* entry = static_cast<Entry*>(node->object);
    entries_.remove(*node);
    free(entry);
    return 0;
}

bool Sessions::next(uint64_t after, tunix_user_session& result) const {
    const auto* next = after == UINT64_MAX ? nullptr : entries_.lower_bound(after + 1);
    result = next ? static_cast<const Entry*>(next->object)->record : tunix_user_session{};
    return next != nullptr;
}
}
