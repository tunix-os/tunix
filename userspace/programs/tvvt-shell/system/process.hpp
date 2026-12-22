// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <QProcess>

namespace tunix::shell {

/// Background helpers and launched applications use the public display.
/// Qt uses Tunix close_range(CLOSE_RANGE_CLOEXEC) in the fork child. This
/// covers descriptors opened by another thread between setup and fork too.
inline void prepareChild(QProcess& child) {
    auto env = QProcessEnvironment::systemEnvironment();
    for (const char* key : {"WAYLAND_SOCKET", "TVVT_PANEL_RECOVERY", "TUNIX_PANEL_PROFILE",
                            "TUNIX_LAUNCHER_TRACE", "QT_QUICK_BACKEND", "QSG_RHI_BACKEND"})
        env.remove(key);
    child.setProcessEnvironment(env);
    child.setUnixProcessParameters(QProcess::UnixProcessFlag::ResetSignalHandlers |
                                   QProcess::UnixProcessFlag::CloseFileDescriptors);
}
} // namespace tunix::shell
