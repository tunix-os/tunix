// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../services/user/password.hpp"
#include <tunix.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

namespace {
using service::users::Password;
constexpr char vector[] = "$y$j75$.......$/FQush7wojITE6a6KwAF4pUyKZAyYRCYJdWcgqjTeS7";

void require(bool value, const char* reason) {
    if (!value) {
        printf("user-auth: FAIL %s errno=%d\n", reason, errno);
        _exit(1);
    }
}

void* worker(void*) {
    Password password;
    require(password.verify("", vector) == 1, "independent worker known answer");
    return nullptr;
}

uint64_t now() {
    timespec value{};
    require(!clock_gettime(CLOCK_MONOTONIC, &value), "password clock");
    return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}
}

extern "C" void user_password_tests() {
    Password password;
    char hash[Password::maximum_hash], other[Password::maximum_hash];
    const uint64_t start = now();
    require(password.verify("", vector) == 1, "upstream yescrypt known answer");
    require(!password.generate("native test phrase", hash), "default-cost hash");
    const uint64_t generated = now();
    require(password.verify("native test phrase", hash) == 1, "correct phrase");
    require(password.verify("wrong", hash) == 0, "incorrect phrase");
    require(!password.generate("native test phrase", other, 1) && strcmp(hash, other),
            "fresh salt");
    require(!Password::admitted("$y$jzzzzzzzzzz$invalid$invalid"), "unbounded work rejected");
    pthread_t threads[2];
    for (auto& thread : threads)
        require(!pthread_create(&thread, nullptr, worker, nullptr), "password worker creation");
    for (auto thread : threads)
        require(!pthread_join(thread, nullptr), "password worker retirement");
    explicit_bzero(hash, sizeof(hash));
    explicit_bzero(other, sizeof(other));
    printf("user-auth: yescrypt default generation=%llu us; native salt/KAT/workers passed\n",
           (unsigned long long)((generated - start) / 1000));
}
