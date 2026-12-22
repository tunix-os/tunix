// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/acl.h>
#include <sys/stat.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char** argv) {
    bool defaults = false;
    int first = 1;
    if (first < argc && !strcmp(argv[first], "-d")) {
        defaults = true;
        ++first;
    }
    if (first >= argc) {
        puts("usage: setfacl [-d] --set ACL FILE... | setfacl -b|-k FILE...");
        return 2;
    }
    const char* operation = argv[first++];
    acl_t acl = nullptr;
    if (!strcmp(operation, "--set")) {
        if (first >= argc)
            return 2;
        acl = acl_from_text(argv[first++]);
        if (!acl) {
            perror("setfacl: invalid ACL (use numeric qualifiers)");
            return 2;
        }
    } else if (strcmp(operation, "-b") && strcmp(operation, "-k")) {
        puts("setfacl: supported operations are --set, -b and -k");
        return 2;
    }
    if (first == argc) {
        acl_free(acl);
        return 2;
    }
    int result = 0;
    for (int i = first; i < argc; ++i) {
        int error;
        if (!strcmp(operation, "-k"))
            error = acl_delete_def_file(argv[i]);
        else if (!strcmp(operation, "-b")) {
            // A base ACL projects the current mode while removing named entries.
            struct stat status;
            if (stat(argv[i], &status))
                error = -1;
            else {
                char text[64];
                auto p = [](unsigned mode, unsigned bit, char c) { return mode & bit ? c : '-'; };
                snprintf(text, sizeof(text), "u::%c%c%c,g::%c%c%c,o::%c%c%c",
                         p(status.st_mode, 0400, 'r'), p(status.st_mode, 0200, 'w'),
                         p(status.st_mode, 0100, 'x'), p(status.st_mode, 0040, 'r'),
                         p(status.st_mode, 0020, 'w'), p(status.st_mode, 0010, 'x'),
                         p(status.st_mode, 0004, 'r'), p(status.st_mode, 0002, 'w'),
                         p(status.st_mode, 0001, 'x'));
                auto basic = acl_from_text(text);
                error = basic ? acl_set_file(argv[i], ACL_TYPE_ACCESS, basic) : -1;
                acl_free(basic);
            }
        } else
            error = acl_set_file(argv[i], defaults ? ACL_TYPE_DEFAULT : ACL_TYPE_ACCESS, acl);
        if (error) {
            perror(argv[i]);
            result = 1;
        }
    }
    acl_free(acl);
    return result;
}
