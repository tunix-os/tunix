#include "sessions.hpp"
#include "database.hpp"
#include "protocol.hpp"
#include <errno.h>
#include <string.h>

namespace service::users {
int Sessions::open(const tunix_user_session& record, bool restore) {
    if (!record.identity || !record.terminal || !record.generation || record.pid <= 0 ||
        record.uid == UINT32_MAX || !Database::name_valid(record.name) ||
        !canonical(record.name, sizeof(record.name)) ||
        !canonical(record.terminal_name, sizeof(record.terminal_name)))
        return EINVAL;
    for (auto byte : record.reserved)
        if (byte)
            return EINVAL;
    tunix_user_session* unused = nullptr;
    for (auto& entry : entries_) {
        if (entry.identity == record.identity) {
            if (!restore)
                return EALREADY;
            return entry.terminal == record.terminal && entry.generation == record.generation &&
                           entry.pid == record.pid && entry.uid == record.uid &&
                           !strcmp(entry.name, record.name)
                       ? 0
                       : ESTALE;
        }
        if (!entry.identity && !unused)
            unused = &entry;
    }
    if (!unused)
        return ENOSPC;
    *unused = record;
    return 0;
}

int Sessions::close(uint64_t identity) {
    if (!identity)
        return EINVAL;
    for (auto& entry : entries_)
        if (entry.identity == identity) {
            entry = {};
            return 0;
        }
    return ENOENT;
}

bool Sessions::next(uint64_t after, tunix_user_session& result) const {
    const tunix_user_session* next = nullptr;
    for (const auto& entry : entries_)
        if (entry.identity > after && (!next || entry.identity < next->identity))
            next = &entry;
    result = next ? *next : tunix_user_session{};
    return next != nullptr;
}
}
