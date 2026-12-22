// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#include <libgen.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysmacros.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x))                                                                                  \
            return __LINE__;                                                                       \
    } while (0)

int main(void) {
    char a[] = "///one//two///";
    char b[] = "///one//two///";
    char c[] = "////";
    char d[] = "single";
    CHECK(!strcmp(basename(a), "two"));
    CHECK(!strcmp(dirname(b), "///one"));
    CHECK(!strcmp(basename(c), "/"));
    CHECK(!strcmp(dirname(c), "/"));
    CHECK(!strcmp(dirname(d), "."));
    CHECK(!strcmp(basename(NULL), "."));
    CHECK(!strcmp(dirname(NULL), "."));
    CHECK(major(makedev(0xfedcba98, 0x87654321)) == 0xfedcba98);
    CHECK(minor(makedev(0xfedcba98, 0x87654321)) == 0x87654321);

    char* argv[] = {"test", "-abvalue", "-c", "next", "--", "-a", NULL};
    optind = 0;
    opterr = 0;
    CHECK(getopt(6, argv, "ab:c:") == 'a');
    CHECK(getopt(6, argv, "ab:c:") == 'b' && !strcmp(optarg, "value"));
    CHECK(getopt(6, argv, "ab:c:") == 'c' && !strcmp(optarg, "next"));
    CHECK(getopt(6, argv, "ab:c:") == -1 && optind == 5);
    CHECK(getopt(6, argv, "ab:c:") == -1 && optind == 5);
    char* missing[] = {"test", "-z", "-b", NULL};
    optind = 0;
    CHECK(getopt(3, missing, ":b:") == '?' && optopt == 'z');
    CHECK(getopt(3, missing, ":b:") == ':' && optopt == 'b');
    CHECK(getopt(3, missing, ":b:") == -1);
    char* optional[] = {"test", "-b", "operand", "-a", NULL};
    optind = 0;
    CHECK(getopt(4, optional, "ab::") == 'b' && optarg == NULL);
    CHECK(getopt(4, optional, "ab::") == -1 && optind == 2);
    char* cluster[] = {"test", "-aa", NULL};
    optind = 0;
    CHECK(getopt(2, cluster, "a") == 'a');
    optind = 0; // Reset in the middle of a cluster.
    CHECK(getopt(2, cluster, "a") == 'a');
    CHECK(getopt(2, cluster, "a") == 'a');
    CHECK(getopt(2, cluster, "a") == -1);

    char* text = NULL;
    CHECK(asprintf(&text, "%s:%d:%08x", "test", -42, 0xab) == 17);
    CHECK(!strcmp(text, "test:-42:000000ab"));
    free(text);
    CHECK(asprintf(&text, "%0300d", 1) == 300);
    CHECK(strlen(text) == 300 && text[299] == '1');
    free(text);
    CHECK(asprintf(&text, "%s", "") == 0 && !*text);
    free(text);
    return 0;
}
