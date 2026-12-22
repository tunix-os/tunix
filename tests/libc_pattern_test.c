// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <fnmatch.h>
#include <regex.h>
#include <string.h>
#include <stdio.h>
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x))                                                                                  \
            return __LINE__;                                                                       \
    } while (0)

int main(void) {
    CHECK(fnmatch("a*[[:digit:]][[:digit:]]", "abc42", 0) == 0);
    CHECK(fnmatch("*", ".hidden", FNM_PERIOD) == FNM_NOMATCH);
    CHECK(fnmatch("a/*", "a/b/c", FNM_PATHNAME) == FNM_NOMATCH);
    CHECK(fnmatch("a/?", "a/b", FNM_PATHNAME) == 0);
    CHECK(fnmatch("a\\*", "a*", 0) == 0);
    CHECK(fnmatch("a\\*", "a*", FNM_NOESCAPE) == FNM_NOMATCH);
    CHECK(fnmatch("[!a-c]", "z", 0) == 0);
    CHECK(fnmatch("[", "[", 0) == 0);
    CHECK(fnmatch("[A-Z]*", "abc", FNM_CASEFOLD) == 0);
    CHECK(fnmatch("\xc3\xa9*",
                  "\xc3\xa9"
                  "clair",
                  0) == 0);
    regex_t regex;
    regmatch_t match[3];
    CHECK(regcomp(&regex, "(ab)+([0-9]{2})", REG_EXTENDED) == 0);
    CHECK(regexec(&regex, "zzabab42xx", 3, match, 0) == 0);
    CHECK(match[0].rm_so == 2 && match[0].rm_eo == 8);
    CHECK(match[2].rm_so == 6 && match[2].rm_eo == 8);
    CHECK(regexec(&regex, "none", 0, NULL, 0) == REG_NOMATCH);
    regfree(&regex);
    CHECK(regcomp(&regex, "^b$", REG_NEWLINE) == 0);
    CHECK(regexec(&regex, "a\nb\nc", 1, match, 0) == 0 && match[0].rm_so == 2);
    regfree(&regex);
    CHECK(regcomp(&regex, "\\(a.\\)\\1", 0) == 0);
    CHECK(regexec(&regex, "abab", 1, match, 0) == 0 && match[0].rm_eo == 4);
    regfree(&regex);
    int error = regcomp(&regex, "[", 0);
    CHECK(error != 0);
    char message[8];
    CHECK(regerror(error, NULL, message, sizeof(message)) > sizeof(message));
    CHECK(message[7] == 0);
    for (unsigned i = 0; i < 128; ++i) {
        CHECK(regcomp(&regex, "a*b+", REG_EXTENDED | REG_ICASE) == 0);
        CHECK(regexec(&regex, "AABBB", 0, NULL, 0) == 0);
        regfree(&regex);
    }
    char text[] = ",a,,b", *next = text;
    CHECK(!strcmp(strsep(&next, ","), ""));
    CHECK(!strcmp(strsep(&next, ","), "a"));
    CHECK(!strcmp(strsep(&next, ","), ""));
    CHECK(!strcmp(strsep(&next, ","), "b") && next == NULL);
    CHECK(strsep(&next, ",") == NULL);
    CHECK(!strcmp(strcasestr("abCDef", "cd"), "CDef"));
    return 0;
}
