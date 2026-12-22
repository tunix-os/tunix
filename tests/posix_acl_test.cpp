// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/posix_acl.hpp>
#include <cassert>
#include <cstdio>
#include <vector>
#include <random>
using namespace kernel::security;
using Bytes = std::vector<uint8_t>;

void word(Bytes& out, uint32_t value, unsigned bytes) {
    for (unsigned i = 0; i < bytes; ++i)
        out.push_back(value >> (8 * i));
}

void entry(Bytes& out, unsigned tag, unsigned permission, uint32_t id = UINT32_MAX) {
    word(out, tag, 2);
    word(out, permission, 2);
    if (tag == 2 || tag == 8)
        word(out, id, 4);
}

int main() {
    Bytes data;
    word(data, 1, 4);
    entry(data, 1, 6);
    entry(data, 2, 0, 1001);
    entry(data, 4, 4);
    entry(data, 8, 2, 3001);
    entry(data, 16, 6);
    entry(data, 32, 7);
    PosixAcl acl;
    assert(!PosixAcl::decode_ext2(data.data(), data.size(), acl));
    assert(acl.matches_mode(0667) && !acl.matches_mode(0647));
    Credentials c;
    c.user.effective = 2000;
    c.group.effective = 3000;
    // Owner and named user are decisive even when another class grants more.
    assert(acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 6));
    assert(!acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 1));
    c.user.effective = 1001;
    assert(!acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 4));
    c.user.effective = 1002;
    c.groups[0] = 3001;
    c.group_count = 1;
    assert(acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 4));
    assert(acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 2));
    assert(!acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 6)); // No union of group entries.
    assert(!acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 1)); // No fallback to other.
    c.group_count = 0;
    c.group.effective = 4000;
    assert(acl.allows(c, TU_S_IFREG | 0667, 2000, 3000, 7));
    c.user.effective = 0;
    assert(!acl.allows(c, TU_S_IFREG | 0600, 2000, 3000, 1));
    assert(acl.allows(c, TU_S_IFDIR | 0600, 2000, 3000, 1));
    for (size_t n = 0; n < data.size(); ++n) {
        auto out = PosixAcl::from_mode(0751);
        assert(PosixAcl::decode_ext2(data.data(), n, out) < 0 && out.count == 3 &&
               out.matches_mode(0751));
    }
    assert(acl.valid());
    uint8_t encoded[516];
    assert(acl.encode_ext2(encoded, sizeof(encoded)) == long(data.size()));
    assert(Bytes(encoded, encoded + data.size()) == data);
    auto changed = acl;
    assert(!changed.chmod(0640));
    assert(changed.matches_mode(0640) &&
           changed.entries()[3].permissions == acl.entries()[3].permissions);
    assert(!changed.inherit(0600));
    assert(changed.matches_mode(0600) && changed.valid());
    const auto basic = PosixAcl::from_mode(0751);
    assert(basic.count == 3 && basic.valid() && basic.matches_mode(0751));
    auto bad = data;
    bad[6] = 8;
    assert(PosixAcl::decode_ext2(bad.data(), bad.size(), acl) < 0);
    bad = data;
    bad.erase(bad.end() - 8, bad.end() - 4); // Named entries require mask.
    assert(PosixAcl::decode_ext2(bad.data(), bad.size(), acl) < 0);
    bad = data;
    bad.insert(bad.begin() + 16, bad.begin() + 8, bad.begin() + 16);
    assert(PosixAcl::decode_ext2(bad.data(), bad.size(), acl) < 0);
    Bytes wide;
    word(wide, 1, 4);
    entry(wide, 1, 7);
    for (unsigned uid = 1000; uid < 1400; ++uid)
        entry(wide, 2, 4, uid);
    entry(wide, 4, 0);
    entry(wide, 16, 4);
    entry(wide, 32, 0);
    assert(!PosixAcl::decode_ext2(wide.data(), wide.size(), acl) && acl.count == 404);
    c.user.effective = 1399;
    assert(acl.allows(c, TU_S_IFREG | 0740, 0, 0, 4));
    auto narrowed = acl;
    assert(!narrowed.chmod(0700) && !narrowed.allows(c, TU_S_IFREG | 0700, 0, 0, 4));
    assert(acl.allows(c, TU_S_IFREG | 0740, 0, 0, 4));
    assert(acl.encode_ext2(nullptr, 0) == long(wide.size()));
    Bytes roundtrip(wide.size());
    assert(acl.encode_ext2(roundtrip.data(), roundtrip.size()) == long(wide.size()) &&
           roundtrip == wide);
    std::mt19937 random(413);
    for (unsigned i = 0; i < 10000; ++i) {
        Bytes fuzz(random() % 600);
        for (auto& b : fuzz)
            b = random();
        PosixAcl out;
        auto result = PosixAcl::decode_ext2(fuzz.data(), fuzz.size(), out);
        if (!result)
            assert(out.count >= 3 && out.count <= PosixAcl::maximum_entries);
    }
    puts("PASS: POSIX ACL precedence, masks, supplementary groups, root and strict decoding");
}
