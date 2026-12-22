// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <glob.h>
#include <getopt.h>
#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <tunix/cpu_features.h>
extern "C" auto resolve_memcpy() -> void* (*)(void*, const void*, size_t);
#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* text) {
    if (!value) {
        printf("libc expansion: FAILED %s errno=%d\n", text, errno);
        _exit(106);
    }
}
}

extern "C" void libc_expansion_tests() {
    int ends[2];
    check(!pipe(ends) && fpathconf(ends[1], _PC_PIPE_BUF) == PIPE_BUF, "pipe atomic size");
    close(ends[0]);
    close(ends[1]);
    char temporary[] = "/tmp/tunix-port-XXXXXX";
    check(mkostemp(temporary, O_DIRECTORY) == -1 && errno == EINVAL,
          "reject unsupported temporary-file flags");
    check(memcpy == resolve_memcpy(), "IFUNC capability selection");
    printf("userspace: libc IFUNC usable AVX2=%u AVX512=%u ERMS=%u FSRM=%u\n",
           unsigned(bool(__tunix_cpu_features & TU_CPU_AVX2)),
           unsigned(bool(__tunix_cpu_features & TU_CPU_AVX512)),
           unsigned(bool(__tunix_cpu_features & TU_CPU_ERMS)),
           unsigned(bool(__tunix_cpu_features & TU_CPU_FSRM)));
    char buffer[128];
    memset(buffer, 'z', sizeof(buffer));
    check(memccpy(buffer, "ab:c", ':', 4) == buffer + 3 && buffer[3] == 'z', "memccpy stop");
    check(!memccpy(buffer, "ab", ':', 2), "memccpy absent");
    const char binary[]{0, 1, 0, 2};
    check(memmem(binary, 4, binary + 2, 2) == binary + 2 && memmem(binary, 4, "", 0) == binary,
          "memmem binary/empty");
    check(strlcpy(buffer, "abcd", 3) == 4 && !strcmp(buffer, "ab"), "strlcpy truncation");
    check(strlcat(buffer, "cd", 4) == 4 && !strcmp(buffer, "abc"), "strlcat truncation");
    check(strlcat(buffer, "d", 2) == 3 && !strcmp(buffer, "abc"), "strlcat unterminated bound");
    errno = EBUSY;
    check(!strerror_r(ENOENT, buffer, sizeof(buffer)) && errno == EBUSY,
          "strerror_r errno preservation");
    check(strerror_r(ENOENT, buffer, 1) == ERANGE && !buffer[0], "strerror_r short buffer");
    check(strerror_r(-777, buffer, sizeof(buffer)) == EINVAL, "strerror_r unknown");
    char a0[] = "test", a1[] = "-ab", a2[] = "--output=x", a3[] = "--optional", a4[] = "operand";
    char* args[]{a0, a1, a2, a3, a4, nullptr};
    const option choices[]{{"output", required_argument, nullptr, 'o'},
                           {"optional", optional_argument, nullptr, 'p'},
                           {nullptr, 0, nullptr, 0}};
    optind = 0;
    opterr = 0;
    check(getopt_long(5, args, "ab", choices, nullptr) == 'a', "short cluster first");
    check(getopt_long(5, args, "ab", choices, nullptr) == 'b', "short cluster second");
    int selected = -1;
    check(getopt_long(5, args, "ab", choices, &selected) == 'o' && selected == 0 &&
              !strcmp(optarg, "x"),
          "long required");
    check(getopt_long(5, args, "ab", choices, nullptr) == 'p' && !optarg, "long optional");
    check(getopt_long(5, args, "ab", choices, nullptr) == -1 && optind == 4, "operand order");
    char ambiguous[] = "--o", missing[] = "--output";
    args[1] = ambiguous;
    optind = 0;
    check(getopt_long(2, args, ":", choices, nullptr) == '?' && optopt == 0, "long ambiguous");
    args[1] = missing;
    optind = 0;
    check(getopt_long(2, args, ":", choices, nullptr) == ':', "long missing argument");
    optind = 0;
    opterr = 1;
    auto* path = realpath("/bin/../bin/./keytest", nullptr);
    check(path && !strcmp(path, "/bin/keytest"), "realpath canonical allocation");
    free(path);
    check(!realpath("/bin/keytest/..", buffer) && errno == ENOTDIR, "realpath file traversal");
    check(!realpath("", buffer) && errno == ENOENT, "realpath empty");
    struct dirent** entries = nullptr;
    const auto count = scandir("/bin", &entries, nullptr, alphasort);
    check(count > 0, "scandir");
    for (int i = 0; i < count; ++i) {
        if (i)
            check(strcmp(entries[i - 1]->d_name, entries[i]->d_name) <= 0, "alphasort order");
    }
    for (int i = 0; i < count; ++i)
        free(entries[i]);
    free(entries);
    glob_t matches{};
    matches.gl_offs = 2;
    check(!glob("/bin/key*", GLOB_DOOFFS, nullptr, &matches) && matches.gl_pathc &&
              !matches.gl_pathv[0] && !matches.gl_pathv[1],
          "glob offsets");
    const auto before = matches.gl_pathc;
    check(!glob("/bin/child", GLOB_DOOFFS | GLOB_APPEND, nullptr, &matches) &&
              matches.gl_pathc == before + 1 && !strcmp(matches.gl_pathv[2 + before], "/bin/child"),
          "glob append");
    globfree(&matches);
    check(glob("/bin/absent-xyz-*", 0, nullptr, &matches) == GLOB_NOMATCH, "glob no match");
    check(!glob("/bin/absent-xyz-*", GLOB_NOCHECK, nullptr, &matches) && matches.gl_pathc == 1,
          "glob nocheck");
    globfree(&matches);
    check(!glob("/bin/", GLOB_MARK, nullptr, &matches) && !strcmp(matches.gl_pathv[0], "/bin/"),
          "glob directory mark");
    globfree(&matches);
    errno = EBUSY;
    check(sysconf(_SC_PAGESIZE) == 4096 && sysconf(_SC_OPEN_MAX) == TU_OPEN_MAX && errno == EBUSY,
          "sysconf limits");
    check(pathconf("/bin", _PC_NAME_MAX) == 255 && pathconf("/bin", _PC_LINK_MAX) == -1 &&
              errno == EBUSY,
          "pathconf known/indeterminate");
    check(fpathconf(-1, _PC_NAME_MAX) == -1 && errno == EBADF, "fpathconf invalid descriptor");
    puts("userspace: libc expansion strings/options/paths/glob/config passed");
}
#endif
