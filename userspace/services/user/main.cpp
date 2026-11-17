#include "runtime.hpp"
#include <tunix/service.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

extern "C" int main(int argc, char** argv, char** environment) {
    if (tunix_service_role() != TU_ROLE_USER || argc != 3 ||
        strcmp(argv[1], "--service-provider") || !environment || *environment || getuid() != 0 ||
        geteuid() != 0 || getgid() != 0)
        return 77;
    char* end = nullptr;
    const uint64_t incarnation = strtoull(argv[2], &end, 10);
    if (!incarnation || !end || *end)
        return 77;
    const int error = service::users::run(incarnation);
    if (error)
        dprintf(2, "user-srv: stopped with error=%d\n", error);
    return error ? 1 : 0;
}
