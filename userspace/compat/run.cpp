#include <tunix.h>
#include <unistd.h>
#include <tunix/compatibility.h>
#include <tunix/mount_namespace.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char** argv) {
    if (argc < 2) {
        dprintf(2, "usage: compat-run command [arguments...]\n");
        return 2;
    }
    const char* value = getenv("TUNIX_COMPAT_FD");
    char* end = nullptr;
    const long scope = value ? strtol(value, &end, 10) : -1;
    if (!value || !*value || !end || *end || scope < 0 || scope > 255) {
        dprintf(2, "compat-run: no delegated compatibility service (enable COMPAT_FS=1)\n");
        return 1;
    }
    const int view = tunix_namespace_compat(int(scope));
    if (view < 0 || tunix_namespace_enter(view)) {
        dprintf(2, "compat-run: namespace setup failed errno=%d\n", errno);
        if (view >= 0)
            close(view);
        return 1;
    }
    close(view);
    execvp(argv[1], argv + 1);
    dprintf(2, "compat-run: exec %s failed errno=%d\n", argv[1], errno);
    return 127;
}
