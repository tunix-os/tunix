// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2027 Tunix contributors

#pragma once
#include <kernel/ipc.hpp>

namespace kernel::ipc::socket_graph {
/// Incoming queue of an anonymous socketpair endpoint. A queued reference to
/// another endpoint keeps that endpoint's incoming queue alive. The peer
/// endpoint alone does not keep this queue alive after close.
struct Vertex {
    SocketRights* outgoing = nullptr;
    Vertex* pending = nullptr; ///< Walk scratch protected by the graph mutex.
    Vertex* visited = nullptr;
};

/// Borrow the vertex through a pinned file. Null for non-pair and leaf FDs.
Vertex* target(const vfs::File& file);

/// Reserve a batch before the first byte can become visible. Thread context,
/// outside all queue and FD locks. Returns -ENOTSUP for a reference cycle.
/// The owner calls release_socket_rights on rollback or after consumption.
long reserve(Vertex& receiver, SocketRights& batch);
}
