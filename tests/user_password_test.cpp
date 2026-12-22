// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../userspace/services/user/password.hpp"
#include <assert.h>
#include <string.h>
#include <stdio.h>
#include <thread>
#include <vector>

int main() {
    using service::users::Password;
    Password worker;
    assert(worker.verify("", "$2b$04$CCCCCCCCCCCCCCCCCCCCC.Cg0ly9t/KVBCBYYDfOmZKwry9JuXClC") == 1);
    assert(
        worker.verify(
            "",
            "$6$rounds=1000$saltstring$CF.N.0BYYN72qUcyvvSEsw6BVOF30ljypIAf09OO9srNHWPxyxF8MeuK7MXWjGoVlM.3yAAk/owEEJQEYuWsY1") ==
        1);
    // Public upstream libxcrypt yescrypt known-answer vector (empty phrase).
    assert(worker.verify("", "$y$j75$.......$/FQush7wojITE6a6KwAF4pUyKZAyYRCYJdWcgqjTeS7") == 1);
    char hash[Password::maximum_hash], other[Password::maximum_hash];
    assert(!worker.generate("a test phrase, not an account password", hash, 1));
    assert(Password::admitted(hash));
    assert(worker.verify("a test phrase, not an account password", hash) == 1);
    assert(worker.verify("wrong", hash) == 0);
    assert(!worker.generate("a test phrase, not an account password", other, 1));
    assert(strcmp(hash, other));
    assert(!Password::admitted("!") && !Password::admitted("") && !Password::admitted("$6$bad"));
    assert(!Password::admitted("$y$j9T$missing-digest"));
    assert(!worker.verify("any", "!"));
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 4; ++i)
        threads.emplace_back([&] {
            Password local;
            assert(local.verify("a test phrase, not an account password", hash) == 1);
        });
    for (auto& thread : threads)
        thread.join();
    explicit_bzero(hash, sizeof(hash));
    explicit_bzero(other, sizeof(other));
    puts(
        "PASS: standard yescrypt, fresh salts, bounded parameters, rejection and independent workers");
}
