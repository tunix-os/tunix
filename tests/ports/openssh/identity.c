// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <grp.h>
#include <tunix/user_service.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <tunix/cap_profile.h>
#include <tunix/login.h>

/* Run inside the authenticated session. An ordinary process retains its
 * login provenance across exec, including when there is no controlling PTY. */
int main(void) {
    struct tunix_login_identity login = {.version = TUNIX_LOGIN_VERSION, .size = sizeof(login)};
    if (tunix_login_control(TU_LOGIN_GET, &login) || !login.identity || login.uid != getuid() ||
        geteuid() != getuid() || strcmp(login.name, "sshuser"))
        return 1;
    struct group* extra = getgrnam("sshscale19");
    int count = getgroups(0, NULL);
    if (!extra || count <= TUNIX_USER_GROUPS)
        return 1;
    gid_t* groups = malloc((size_t)count * sizeof(*groups));
    if (!groups || getgroups(count, groups) != count)
        return 1;
    int found = 0;
    for (int i = 0; i < count; ++i)
        found |= groups[i] == extra->gr_gid;
    free(groups);
    if (!found || getgid() != getegid())
        return 1;
    if (tunix_remote_fork(TU_CAP_FORK_SESSION) != -1 || errno != EPERM)
        return 1;
    if (tunix_remote_fork(TU_CAP_FORK_MONITOR) != -1 || errno != EPERM)
        return 1;
    puts("unprivileged SSH login identity verified");
    return 0;
}
