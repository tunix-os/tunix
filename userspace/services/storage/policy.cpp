#include "policy.hpp"
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <string.h>

namespace service::storage {
int Policy::parse(const char* text, size_t bytes) {
    Policy candidate;
    unsigned seen = 0;
    size_t at = 0;
    while (at < bytes) {
        size_t end = at;
        while (end < bytes && text[end] != '\n')
            ++end;
        size_t first = at, last = end;
        while (first < last && (text[first] == ' ' || text[first] == '\t'))
            ++first;
        while (last > first &&
               (text[last - 1] == ' ' || text[last - 1] == '\t' || text[last - 1] == '\r'))
            --last;
        at = end + (end < bytes);
        if (first == last || text[first] == '#')
            continue;
        size_t equal = first;
        while (equal < last && text[equal] != '=')
            ++equal;
        unsigned bit;
        if (equal - first == 7 && !memcmp(text + first, "workers", 7))
            bit = 1;
        else if (equal - first == 11 && !memcmp(text + first, "root_rights", 11))
            bit = 2;
        else if (equal - first == 12 && !memcmp(text + first, "admin_rights", 12))
            bit = 4;
        else
            return EINVAL;
        if (seen & bit || equal + 1 >= last)
            return EINVAL;
        seen |= bit;
        unsigned value = 0;
        for (size_t i = equal + 1; i < last; ++i) {
            if (text[i] < '0' || text[i] > '9' || value > 1000)
                return EINVAL;
            value = value * 10 + unsigned(text[i] - '0');
        }
        if (bit == 1) {
            if (!value || value > 4)
                return EINVAL;
            candidate.workers = value;
        } else {
            if (value & ~(TU_STORAGE_RIGHTS & ~TU_STORAGE_DELEGATE) ||
                ((value & TU_STORAGE_LAYOUT_META) && !(value & TU_STORAGE_LAYOUT)))
                return EINVAL;
            (bit == 2 ? candidate.root_rights : candidate.admin_rights) = value;
        }
    }
    *this = candidate;
    return 0;
}

int Policy::load(const char* path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
        return errno == ENOENT ? 0 : errno;
    struct stat info;
    int error = 0;
    char text[4096];
    if (fstat(fd, &info))
        error = errno;
    else if (!S_ISREG(info.st_mode) || info.st_uid || (info.st_mode & 022) || info.st_size < 0 ||
             info.st_size > off_t(sizeof(text)))
        error = EPERM;
    else {
        size_t used = 0;
        while (used < size_t(info.st_size)) {
            const auto count = read(fd, text + used, size_t(info.st_size) - used);
            if (count < 0 && errno == EINTR)
                continue;
            if (count <= 0) {
                error = count < 0 ? errno : EIO;
                break;
            }
            used += size_t(count);
        }
        if (!error)
            error = parse(text, used);
    }
    close(fd);
    return error;
}
}
