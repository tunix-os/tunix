#pragma once

namespace terminal_service {
/// Fixed pool of migratable logical owners; no per-PTY thread or CPU affinity.
bool start_pty_workers();
}
