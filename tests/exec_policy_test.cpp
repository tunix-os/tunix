// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/exec_policy.hpp>
#include <cassert>
#include <cstdio>
using namespace kernel;

int main() {
    security::Credentials before;
    before.user = {1001, 1001, 1001};
    before.group = {2001, 2001, 2001};
    before.group_count = 1;
    before.groups[0] = 3001;
    vfs::ImageMetadata image{1024, TU_S_IFREG | 06755, 0, 4001, false};
    security::ExecIdentity result;
    assert(!security::exec_identity(before, image, false, result));
    assert(result.secure && result.credentials.user.real == 1001 &&
           result.credentials.user.effective == 0 && result.credentials.user.saved == 0);
    assert(result.credentials.group.real == 2001 && result.credentials.group.effective == 4001 &&
           result.credentials.group.saved == 4001);
    assert(result.credentials.group_count == 1 && result.credentials.groups[0] == 3001);
    assert(!security::exec_identity(before, image, true, result) && !result.secure &&
           result.credentials.user.effective == 1001);
    image.nosuid = true;
    assert(!security::exec_identity(before, image, false, result) && !result.secure &&
           result.credentials.group.effective == 2001);
    image.nosuid = false;
    image.mode = TU_S_IFREG | 02705;
    assert(!security::exec_identity(before, image, false, result) &&
           !result.secure); // No executable group class.
    image.mode = TU_S_IFREG | 04755;
    image.uid = UINT32_MAX;
    assert(security::exec_identity(before, image, false, result) == -TU_EOVERFLOW);
    image.mode = TU_S_IFREG | 0755;
    before.user.effective = 0;
    assert(!security::exec_identity(before, image, false, result) && result.secure &&
           result.credentials.user.saved == 0);
    puts("PASS: exec IDs, saved credentials, supplementary groups, nosuid and no_new_privs policy");
}
