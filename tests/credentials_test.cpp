// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/credentials.hpp>
#include <cassert>
#include <cstdio>

int main() {
    using kernel::security::Credentials;
    Credentials root;
    assert(root.allows(TU_S_IFREG | 0000, 100, 100, 6));
    assert(!root.allows(TU_S_IFREG | 0600, 0, 0, 1));
    assert(root.allows(TU_S_IFREG | 0001, 100, 100, 1));
    assert(root.allows(TU_S_IFDIR | 0000, 100, 100, 1));
    Credentials user;
    user.user = {100, 101, 102};
    user.group = {200, 201, 202};
    user.group_count = 2;
    user.groups[0] = 300;
    user.groups[1] = 301;
    assert(user.member(201) && user.member(300) && !user.member(200));
    uint32_t many[64];
    for (unsigned i = 0; i < 64; ++i)
        many[i] = i * 2 + 1000;
    static bool retired;
    kernel::security::GroupBlock extended{1, many, [](auto&) { retired = true; }};
    {
        Credentials large;
        large.adopt_groups(extended, 64);
        Credentials copy = large;
        assert(copy.member(1126) && !copy.member(1125) && !copy.member(1128));
        large.clear_groups();
        assert(!retired && copy.member(1000));
    }
    assert(retired);
    assert(user.allows(TU_S_IFREG | 0600, 101, 999, 6));
    assert(!user.allows(TU_S_IFREG | 0066, 101, 201, 4)); // Owner class wins.
    assert(user.allows(TU_S_IFREG | 0640, 999, 300, 4));
    assert(!user.allows(TU_S_IFREG | 0640, 999, 300, 2));
    assert(!user.allows(TU_S_IFREG | 0606, 999, 201, 4)); // Group class wins.
    assert(user.allows(TU_S_IFREG | 0604, 999, 999, 4));
    assert(!user.allows(TU_S_IFDIR | 0644, 999, 999, 1));
    Credentials target;
    target.user = {500, 101, 600};
    assert(!user.may_signal(target)); // Target effective UID alone is insufficient.
    target.user.saved = 100;
    assert(user.may_signal(target));
    target.user = {101, 500, 600};
    assert(user.may_signal(target) && root.may_signal(user));
    assert(!user.may_signal(root));
    puts("PASS: credential permission classes and signal authority");
}
