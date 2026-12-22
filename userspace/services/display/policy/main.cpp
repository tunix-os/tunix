// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../../build_version.hpp"

#include <stdio.h>
#include <string.h>
#include <tunix/display_inventory.h>
#include <tunix/display_selection.h>
#include <fcntl.h>
#include <tunix/service.h>

#if TUNIX_WAYLAND_OUTPUT_TEST >= 2
#include "qualification.hpp"
#else
#include "session.hpp"
#endif

extern "C" int main(int argc, char** argv) {
    if (tunix::service::report_version(argc, argv, "display-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_DISPLAY_POLICY)
        return 77;
#if TUNIX_WAYLAND_OUTPUT_TEST >= 2
    struct sigaction action{};
    action.sa_handler = switch_output;
    if (sigaction(SIGUSR1, &action, nullptr))
        return 1;
    // The signed launcher installs the scoped GPU directory as descriptor 0.
    // The qualification sessions are explicit clients of the same handoff.
#if TUNIX_WAYLAND_OUTPUT_TEST == 4
    return qualify_wayland_output(0, 65534) ? 0 : 1;
#elif TUNIX_WAYLAND_OUTPUT_TEST == 2
    const bool first = qualify_wayland_output(0, 65534, true);
    const bool second = qualify_wayland_output(0, 65534);
#else
    const bool first = qualify_wayland_output(0, 65534);
    const bool second = qualify_wayland_output(0, 65533);
#endif
#if TUNIX_WAYLAND_OUTPUT_TEST != 4
    return first && second ? 0 : 1;
#endif
#else
    // Earlier endorsed drivers recognize the bootstrap supervisor for setup.
    // Init already selected their exact GPU and hands off that single scope.
    if (argc == 2 && !strcmp(argv[1], "--service-display-policy"))
        return tunix::display::policy::serve(0);
    if (argc != 2 || strcmp(argv[1], "--display-candidates"))
        return 1;
    // The bootstrap VT has first preference. A stale candidate or missing
    // connector can be skipped without reconnecting to a different incarnation.
    for (int scope = 0; fcntl(scope, F_GETFD) >= 0; scope = scope ? scope + 1 : 3) {
        if (tunix_display_bind_seat(scope))
            continue;
        tunix_seat_guard guard{};
        if (scope && tunix_seat_guard_control(TU_GUARD_INSPECT, &guard) &&
            (errno != ENOENT || tunix_rebind_display_terminal(scope)))
            continue;
        return tunix::display::policy::serve(scope);
    }
    return 1;
#endif
}
