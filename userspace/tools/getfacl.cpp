// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/acl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    bool access = true, defaults = true;
    int first = 1;
    while (first < argc && argv[first][0] == '-') {
        if (!strcmp(argv[first], "-a"))
            defaults = false;
        else if (!strcmp(argv[first], "-d"))
            access = false;
        else if (strcmp(argv[first], "-n")) {
            puts("usage: getfacl [-n] [-a|-d] FILE...");
            return 2;
        }
        ++first;
    }
    if (first == argc) {
        puts("usage: getfacl [-n] [-a|-d] FILE...");
        return 2;
    }
    int result = 0;
    for (int i = first; i < argc; ++i) {
        struct stat status;
        if (stat(argv[i], &status)) {
            perror(argv[i]);
            result = 1;
            continue;
        }
        printf("# file: %s\n# owner: %u\n# group: %u\n", argv[i], status.st_uid, status.st_gid);
        for (unsigned d = 0; d < 2; ++d) {
            if (d ? !defaults || !S_ISDIR(status.st_mode) : !access)
                continue;
            auto acl = acl_get_file(argv[i], d ? ACL_TYPE_DEFAULT : ACL_TYPE_ACCESS);
            if (!acl) {
                perror(argv[i]);
                result = 1;
                continue;
            }
            auto* text = acl_to_text(acl, nullptr);
            if (!text) {
                perror(argv[i]);
                result = 1;
            } else
                for (const char* line = text; *line;) {
                    const char* end = strchr(line, '\n');
                    if (!end)
                        break;
                    if (d)
                        fputs("default:", stdout);
                    fwrite(line, 1, size_t(end - line) + 1, stdout);
                    line = end + 1;
                }
            acl_free(text);
            acl_free(acl);
        }
        putchar('\n');
    }
    return result;
}
