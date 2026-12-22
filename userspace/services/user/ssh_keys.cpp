// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "auth.hpp"
#include <tunix/crypto/sha256.hpp>
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace service::users {
namespace {
// Keep every checked directory pinned through the next open. The account DB
// supplies home and UID; the remote monitor never supplies filesystem paths.
int open_member(int parent, const char* name, uid_t uid, bool directory) {
    const int fd =
        openat(parent, name,
               O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | (directory ? O_DIRECTORY : 0));
    if (fd < 0)
        return -1;
    struct stat st{};
    if (fstat(fd, &st) || (directory ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode)) ||
        (st.st_uid != 0 && st.st_uid != uid) || (st.st_mode & 0022)) {
        close(fd);
        return -1;
    }
    return fd;
}

int authorized_file(int root, const Account& account) {
    if (account.home[0] != '/')
        return -1;
    int dir = fcntl(root, F_DUPFD_CLOEXEC, 0);
    char home[sizeof(account.home)];
    strcpy(home, account.home);
    char* rest = nullptr;
    for (char* component = strtok_r(home, "/", &rest); component && dir >= 0;
         component = strtok_r(nullptr, "/", &rest)) {
        const bool dot = !strcmp(component, ".") || !strcmp(component, "..");
        int next = dot ? -1 : open_member(dir, component, account.uid, true);
        close(dir);
        dir = next;
    }
    if (dir < 0)
        return -1;
    const int keys = open_member(dir, ".ssh", account.uid, true);
    close(dir);
    if (keys < 0)
        return -1;
    const int file = open_member(keys, "authorized_keys", account.uid, false);
    close(keys);
    return file;
}

// Match only unrestricted lines with the exact canonical key type and base64
// blob. Options precede the key type in OpenSSH, so an option-bearing record
// cannot match. Ignore the trailing comment. Storage is independent of line size.
class KeyLine {
    enum Field { leading, algorithm, separator, blob, comment } field_ = leading;

    tunix::crypto::Sha256 hash_{};

    static bool space(char c) {
        return c == ' ' || c == '\t' || c == '\r' || c == '\n';
    }

    bool matches(const char* wanted) {
        unsigned char digest[32];
        hash_.finish(digest);
        constexpr char hex[] = "0123456789abcdef";
        bool matched = true;
        for (unsigned i = 0; i < sizeof(digest); ++i)
            if (wanted[2 * i] != hex[digest[i] >> 4] || wanted[2 * i + 1] != hex[digest[i] & 15])
                matched = false;
        return matched;
    }

public:
    bool feed(const char* data, size_t size, const char* wanted) {
        // A read may split any field. Hash each contiguous token fragment in
        // place, and normalize only the whitespace between type and blob.
        for (size_t i = 0; i < size;) {
            if (space(data[i])) {
                if (field_ == blob) {
                    if (matches(wanted))
                        return true;
                    field_ = comment;
                } else if (field_ == algorithm) {
                    field_ = separator;
                }
                if (data[i++] == '\n')
                    field_ = leading;
                continue;
            }

            const size_t start = i++;
            while (i < size && !space(data[i]))
                ++i;
            if (field_ == comment)
                continue;
            if (field_ == leading) {
                hash_.init();
                field_ = algorithm;
            } else if (field_ == separator) {
                hash_.update(" ", 1);
                field_ = blob;
            }
            hash_.update(data + start, i - start);
        }
        return false;
    }
};
}

bool authorized_ssh_key_at(int root, const Account& account, const char* digest) {
    if (strlen(digest) != 64)
        return false;
    for (const char* p = digest; *p; ++p)
        if (!(*p >= '0' && *p <= '9') && !(*p >= 'a' && *p <= 'f'))
            return false;
    const int fd = authorized_file(root, account);
    if (fd < 0)
        return false;
    KeyLine line;
    bool found = false;
    char buffer[4096];
    struct timespec start{}, now{};
    // Bound time spent by an account worker on a user-controlled sparse or
    // continuously growing file. No global account lock spans reads.
    if (!clock_gettime(CLOCK_MONOTONIC, &start))
        while (!found && !clock_gettime(CLOCK_MONOTONIC, &now) && now.tv_sec - start.tv_sec < 2) {
            const auto n = read(fd, buffer, sizeof(buffer));
            if (n <= 0) {
                found = n == 0 && line.feed("\n", 1, digest);
                break;
            }
            found = line.feed(buffer, size_t(n), digest);
        }
    close(fd);
    return found;
}

bool authorized_ssh_key(const Account& account, const char* digest) {
    const int root = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (root < 0)
        return false;
    const bool allowed = authorized_ssh_key_at(root, account, digest);
    close(root);
    return allowed;
}
}
