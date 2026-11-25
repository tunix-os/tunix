#include <errno.h>
#include <grp.h>
#include <tunix/user_service.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <tunix/cap_profile.h>
#include <tunix/login.h>

/* Run inside the authenticated session. An ordinary process retains its
 * login provenance across exec, including when there is no controlling PTY. */
int main(void)
{
    struct tunix_login_identity login = {
        .version = TUNIX_LOGIN_VERSION, .size = sizeof(login)
    };
    if (tunix_login_control(TU_LOGIN_GET, &login) || !login.identity ||
        login.uid != getuid() || geteuid() != getuid() || strcmp(login.name, "sshuser"))
        return 1;
    struct group *extra = getgrnam("sshfixture");
    gid_t groups[TUNIX_USER_GROUPS];
    int count = getgroups(TUNIX_USER_GROUPS, groups);
    int found = 0;
    for (int i = 0; extra && i < count; ++i)
        found |= groups[i] == extra->gr_gid;
    if (!found || getgid() != getegid())
        return 1;
    if (tunix_remote_fork(TU_CAP_FORK_SESSION) != -1 || errno != EPERM)
        return 1;
    if (tunix_remote_fork(TU_CAP_FORK_MONITOR) != -1 || errno != EPERM)
        return 1;
    puts("unprivileged SSH login identity verified");
    return 0;
}
