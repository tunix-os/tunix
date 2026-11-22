#include "../build_version.hpp"
#include "runtime.hpp"
#include <tunix/service.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

extern "C" int main(int argc, char** argv, char** environment) {
    if (tunix::service::report_version(argc, argv, "storage-srv"))
        return 0;
    if (tunix_service_role() != TU_ROLE_STORAGE || argc != 3 ||
        strcmp(argv[1], "--service-provider") || !environment || *environment || getuid() != 8 ||
        geteuid() != 8 || getgid() != 8)
        return 77;
    char* end = nullptr;
    const auto incarnation = strtoull(argv[2], &end, 10);
    if (!incarnation || !end || *end)
        return 77;
    const int error = service::storage::run(incarnation);
    if (error)
        dprintf(2, "storage-srv: stopped error=%d\n", error);
    return error ? 1 : 0;
}
