#include <grp.h>
#include <pwd.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <assert.h>
#include <string>
#include <thread>
#include <vector>
#include <atomic>

namespace {
char passwd_path[256], group_path[256];
}

#define TUNIX_PASSWD_PATH passwd_path
#define TUNIX_GROUP_PATH group_path
// Exercise the production implementation without interposing the host libc's
// own account queries or changing the host's actual /etc or credentials.
#define getlogin account_getlogin
#define getlogin_r account_getlogin_r
#define getpwuid_r account_getpwuid_r
#define getpwnam_r account_getpwnam_r
#define getgrgid_r account_getgrgid_r
#define getgrnam_r account_getgrnam_r
#define getpwuid account_getpwuid
#define getpwnam account_getpwnam
#define getgrgid account_getgrgid
#define getgrnam account_getgrnam
#define getpwent account_getpwent
#define setpwent account_setpwent
#define endpwent account_endpwent
#define getgrent account_getgrent
#define setgrent account_setgrent
#define endgrent account_endgrent
#define getgrouplist account_getgrouplist
#define initgroups account_initgroups
#include "../userspace/libc/account.cpp"

// The host fixture uses host FILE objects; guest tests exercise native stdio.
extern "C" ssize_t __tunix_getdelim_limit(char** p, size_t* cap, int delim, FILE* f, size_t limit) {
    const auto n = getdelim(p, cap, delim, f);
    if (n > ssize_t(limit)) {
        clearerr(f); // Native bounded input stops on the excess byte, before EOF.
        errno = EOVERFLOW;
        return -1;
    }
    return n;
}

extern "C" int tunix_login_control(unsigned, tunix_login_identity*) {
    errno = ENXIO;
    return -1;
}

namespace {
void write_file(const char* path, const std::string& text) {
    FILE* file = fopen(path, "w");
    assert(file);
    assert(fwrite(text.data(), 1, text.size(), file) == text.size());
    assert(!fclose(file));
}
}

int main() {
    char directory[] = "/tmp/tunix-accounts-XXXXXX";
    assert(mkdtemp(directory));
    snprintf(passwd_path, sizeof(passwd_path), "%s/passwd", directory);
    snprintf(group_path, sizeof(group_path), "%s/group", directory);
    write_file(passwd_path, "# comment\ninvalid\nroot:!:0:0:root:/root:/bin/sh\n"
                            "alice:x:1000:100:Alice:/home/alice:/usr/bin/zsh\r\n"
                            "bad:x:4294967295:0::/:/bin/sh\n"
                            "bob:x:1001:100:Bob:/home/bob:/bin/sh");
    write_file(group_path, "root:!:0:\nstaff:x:100:alice,bob\n"
                           "admin:x:101:alice\nalias:x:101:alice\nwrong:x:102:alicex\n");
    char login_name[33];
    errno = EDOM;
    assert(getlogin_r(login_name, sizeof(login_name)) == ENXIO && errno == EDOM);
    assert(!getlogin() && errno == ENXIO);
    passwd entry{}, *result = nullptr;
    char buffer[256];
    memset(buffer, 0x5a, sizeof(buffer));
    errno = EDOM;
    assert(getpwnam_r("alice", &entry, buffer, 1, &result) == ERANGE);
    assert(!result && buffer[0] == 0x5a && errno == EDOM);
    assert(!getpwnam_r("alice", &entry, buffer, sizeof(buffer), &result));
    assert(result == &entry && entry.pw_uid == 1000 && entry.pw_gid == 100);
    assert(!strcmp(entry.pw_dir, "/home/alice") && errno == EDOM);
    assert(!getpwuid_r(999, &entry, buffer, sizeof(buffer), &result) && !result);
    group team{}, *group_result = nullptr;
    assert(!getgrnam_r("staff", &team, buffer + 1, sizeof(buffer) - 1, &group_result));
    assert(group_result == &team && uintptr_t(team.gr_mem) % alignof(char*) == 0);
    assert(!strcmp(team.gr_mem[0], "alice") && !strcmp(team.gr_mem[1], "bob") && !team.gr_mem[2]);
    int count = 0;
    assert(getgrouplist("alice", 100, nullptr, &count) == -1 && count == 2);
    gid_t groups[4]{};
    count = 1;
    assert(getgrouplist("alice", 100, groups, &count) == -1 && count == 2 && groups[0] == 100);
    count = 4;
    assert(getgrouplist("alice", 100, groups, &count) == 2 && count == 2 && groups[1] == 101);
    count = 4;
    assert(getgrouplist("nobody", 555, groups, &count) == 1 && groups[0] == 555);
    setpwent();
    assert(getpwent()->pw_uid == 0);
    assert(getpwent()->pw_uid == 1000);
    assert(getpwent()->pw_uid == 1001);
    assert(!getpwent());
    setpwent();
    endpwent();
    assert(!getpwent());
    std::atomic<unsigned> seen{0};
    setpwent();
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < 8; ++i)
        threads.emplace_back([&] {
            while (auto* record = getpwent()) {
                const unsigned bit = record->pw_uid == 0 ? 1 : record->pw_uid == 1000 ? 2 : 4;
                assert(!(seen.fetch_or(bit) & bit));
            }
            auto* record = getpwnam("alice");
            assert(record && record->pw_uid == 1000);
            record->pw_name[0] = 'X';
            assert(!strcmp(getpwnam("alice")->pw_name, "alice"));
        });
    for (auto& thread : threads)
        thread.join();
    assert(seen == 7);
    std::string long_group = "many:x:200:";
    for (unsigned i = 0; i < 2000; ++i)
        long_group += (i ? "," : "") + std::string("member") + std::to_string(i);
    write_file(group_path, long_group);
    auto* many = getgrgid(200);
    assert(many && !strcmp(many->gr_mem[1999], "member1999") && !many->gr_mem[2000]);
    write_file(passwd_path, std::string(65537, 'x'));
    assert(getpwuid_r(0, &entry, buffer, sizeof(buffer), &result) == EOVERFLOW && !result);
    assert(!unlink(passwd_path));
    errno = EDOM;
    assert(getpwuid_r(0, &entry, buffer, sizeof(buffer), &result) == ENOENT && errno == EDOM);
    assert(!unlink(group_path) && !rmdir(directory));
    puts("PASS: file-backed accounts, reentrant copies, groups, concurrent enumeration and limits");
}
