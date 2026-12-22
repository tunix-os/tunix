// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <string.h>
#include <stdlib.h>
#include <sys/auxv.h>
#include <sys/prctl.h>
#include <tunix/service.h>
#ifdef PRIVILEGED_DYNAMIC
extern "C" int shared_answer();
#endif
int main(int argc, char** argv) {
    if (argc != 2)
        return 10;
    const bool privileged = !strcmp(argv[1], "privileged");
    const bool nnp = !strcmp(argv[1], "nnp");
    uid_t real, effective, saved;
    gid_t gr, ge, gs, groups[2];
    if (getresuid(&real, &effective, &saved) || getresgid(&gr, &ge, &gs))
        return 11;
    if (real != 1001 || gr != 2001 || effective != (privileged ? 0u : 1001u) ||
        saved != effective || ge != (privileged ? 4001u : 2001u) || gs != ge)
        return 12;
    if (getgroups(2, groups) != 1 || groups[0] != 3001)
        return 13;
    if (getauxval(AT_UID) != real || getauxval(AT_EUID) != effective || getauxval(AT_GID) != gr ||
        getauxval(AT_EGID) != ge || getauxval(AT_SECURE) != privileged)
        return 14;
    if (prctl(PR_GET_NO_NEW_PRIVS) != nnp || tunix_service_role() != TU_ROLE_NONE)
        return 15;
    if (!getenv("SAFE") || strcmp(getenv("SAFE"), "kept"))
        return 16;
    if (privileged ? secure_getenv("SAFE") || getenv("LD_PRELOAD") || getenv("IFS")
                   : !secure_getenv("SAFE") || !getenv("LD_PRELOAD"))
        return 17;
    if (privileged) {
        for (int fd = 0; fd < 3; ++fd) {
            struct stat status;
            if (fstat(fd, &status) || !S_ISCHR(status.st_mode))
                return 18;
        }
        if (kill(getppid(), 0))
            return 19;
        if (seteuid(1001) || seteuid(0) || geteuid() != 0)
            return 20;
        // Secure loader snapshots cannot be redirected to a writable directory.
        if (open("/mnt/work/sticky/root", O_TUNIX_IMAGE) != -1 || errno != EACCES)
            return 21;
    } else if (nnp) {
        // This case forks after setting no_new_privs; its parent has the same UID.
        if (kill(getppid(), 0))
            return 22;
    } else if (kill(getppid(), 0) != -1 || errno != EPERM)
        return 22;
#ifdef PRIVILEGED_DYNAMIC
    if (shared_answer() != 42)
        return 23;
#endif
    return 0;
}
