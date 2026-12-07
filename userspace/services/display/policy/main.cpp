#include "../../build_version.hpp"

#include <stdio.h>
#include <tunix/display_inventory.h>
#include <tunix/service.h>

#if TUNIX_WAYLAND_OUTPUT_TEST >= 2
#include "qualification.hpp"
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
#if TUNIX_WAYLAND_OUTPUT_TEST == 2
    const bool first = qualify_wayland_output(0, 65534, true);
    const bool second = qualify_wayland_output(0, 65534);
#else
    const bool first = qualify_wayland_output(0, 65534);
    const bool second = qualify_wayland_output(0, 65533);
#endif
    return first && second ? 0 : 1;
#else
    fputs("display-srv: no graphical session requested\n", stderr);
    return 0;
#endif
}
