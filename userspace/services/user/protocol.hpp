// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/account_exec.h>
#include <tunix/accounts/records.hpp>

namespace service::users {
/** Validate the entire hostile packet before interpreting its operation. Empty
 * fields are allowed where the selected operation gives them meaning. Requiring
 * canonical zero padding prevents hidden suffixes and ambiguous log names. */
inline bool canonical(const char* text, size_t size) {
    size_t i = 0;
    while (i < size && text[i])
        ++i;
    if (i == size)
        return false;
    for (; i < size; ++i)
        if (text[i])
            return false;
    return true;
}

inline bool valid(const tunix_user_request& request, uint64_t sequence) {
    if (request.version != TUNIX_USER_VERSION || request.size != sizeof(request) || !sequence ||
        request.sequence != sequence || request.operation > TU_USER_SUDO_CACHE)
        return false;
    for (auto byte : request.reserved)
        if (byte)
            return false;
    for (auto byte : request.session_record.reserved)
        if (byte)
            return false;
    return canonical(request.session_record.name, sizeof(request.session_record.name)) &&
           canonical(request.session_record.terminal_name,
                     sizeof(request.session_record.terminal_name)) &&
           canonical(request.name, sizeof(request.name)) &&
           canonical(request.replacement, sizeof(request.replacement)) &&
           canonical(request.description, sizeof(request.description)) &&
           canonical(request.home, sizeof(request.home)) &&
           canonical(request.shell, sizeof(request.shell)) &&
           canonical(request.password, sizeof(request.password)) &&
           canonical(request.new_password, sizeof(request.new_password));
}
}
