// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include "../owner_table.hpp"

namespace network::socket {
template <class Socket, uint64_t Socket::* Identity> struct SocketIdentity {
    uint64_t& operator()(Socket& socket) const {
        if constexpr (Identity != nullptr)
            return socket.*Identity;
        else
            return socket.binding.endpoint;
    }
};

template <class Socket, uint64_t Socket::* Identity = nullptr>
using SocketTable = tunix::service::OwnerTable<Socket, SocketIdentity<Socket, Identity>>;
}
