// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <tunix/accounts/records.hpp>
#include <cassert>
#include <cstring>
#include <cstdio>
#include <initializer_list>
using namespace tunix::accounts;

int main() {
    Passwd p;
    const char valid[] = "alice:x:1000:100:Alice:/home/alice:/usr/bin/zsh\r\n";
    assert(passwd(valid, sizeof(valid) - 1, p) && p.uid == 1000 && p.gid == 100);
    assert(equal(p.value[0], "alice") && equal(p.value[6], "/usr/bin/zsh"));
    for (const char* bad :
         {"a:x:-1:0::/:/bin/sh", "a:x:4294967295:0::/:/bin/sh", "a:x:4294967296:0::/:/bin/sh",
          ":x:0:0::/:/bin/sh", "a:x:0:0::/:/bin/sh:extra", "a:x:0:0::/\t:/bin/sh"})
        assert(!passwd(bad, strlen(bad), p));
    const char nul[] = "a:x:0:0:\0:/:/bin/sh";
    assert(!passwd(nul, sizeof(nul) - 1, p));
    Group g;
    const char group_line[] = "staff:x:100:alice,bob\n";
    assert(group(group_line, sizeof(group_line) - 1, g) && g.gid == 100);
    assert(member(g.value[3], "alice") && member(g.value[3], "bob") && !member(g.value[3], "ali"));
    for (const char* bad : {"staff:x:100:,alice", "staff:x:100:alice,", "staff:x:100:alice,,bob"})
        assert(!group(bad, strlen(bad), g));
    assert(group("empty:x:0:", 10, g) && !member(g.value[3], ""));
    puts("PASS: bounded account records, ID overflow, malformed fields and membership");
}
