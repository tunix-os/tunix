// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "rules.hpp"
#include <tunix/internal/device_names.hpp>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

namespace device_policy {
namespace {
using namespace tunix::devices;

enum Field {
    kind,
    vendor,
    product,
    device_class,
    transport,
    candidate,
    parent_kind,
    parent_vendor,
    parent_product,
    uuid,
    partuuid,
    mode,
    uid,
    gid,
    alias,
    driver,
    last
};

constexpr const char* keys[]{
    "kind",        "vendor",        "product",        "class", "transport", "candidate",
    "parent_kind", "parent_vendor", "parent_product", "uuid",  "partuuid",  "mode",
    "uid",         "gid",           "alias",          "driver"};
static_assert(sizeof(keys) / sizeof(*keys) == last);

bool number(const char* text, unsigned base, uint32_t limit, uint32_t& result) {
    if (!*text)
        return false;
    result = 0;
    for (; *text; ++text) {
        char c = *text;
        unsigned digit = c >= '0' && c <= '9'   ? c - '0'
                         : c >= 'a' && c <= 'f' ? c - 'a' + 10
                         : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                : base;
        if (digit >= base || digit > limit || result > (limit - digit) / base)
            return false;
        result = result * base + digit;
    }
    return true;
}

template <size_t N> bool word(char (&out)[N], const char* in) {
    const auto length = strlen(in);
    if (length >= N)
        return false;
    memcpy(out, in, length + 1);
    return true;
}

// Accept canonical ext/GPT UUIDs, FAT serials and MBR signature-slot
// identifiers. Reject partial selectors instead of quietly matching a prefix.
bool identifier(char (&out)[37], const char* in, bool partition) {
    const auto length = strlen(in);
    if (length != 36 && length != (partition ? 11u : 9u))
        return false;
    for (size_t i = 0; i < length; ++i) {
        const char c = in[i];
        if (length == 36 ? (i == 8 || i == 13 || i == 18 || i == 23) : i == (partition ? 8u : 4u)) {
            if (c != '-')
                return false;
            out[i] = c;
        } else if ((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))
            out[i] = c;
        else if (c >= 'A' && c <= 'F')
            out[i] = c - 'A' + 'a';
        else
            return false;
    }
    out[length] = 0;
    return true;
}

const tunix_device_record* parent_of(const tunix_device_list& list, uint64_t id) {
    size_t lo = 0, hi = list.count;
    while (lo < hi) {
        const auto mid = lo + (hi - lo) / 2;
        if (list.records[mid].id == id)
            return &list.records[mid];
        if (list.records[mid].id < id)
            lo = mid + 1;
        else
            hi = mid;
    }
    return nullptr;
}

bool trusted(int fd, unsigned type) {
    struct stat info{};
    if (fstat(fd, &info))
        return false;
    if ((info.st_mode & S_IFMT) == type && info.st_uid == 0 && !(info.st_mode & 0022))
        return true;
    errno = EPERM;
    return false;
}

// Walk from a trusted root. Do not follow even an intermediate symlink or
// open a missing directory relative to a mutable current working directory.
struct Source {
    DIR* stream = nullptr;

    ~Source() {
        if (stream)
            closedir(stream);
    }

    bool open(int root, const char* const* components) {
        int fd = root;
        for (; *components; ++components) {
            const int next =
                openat(fd, *components, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            const int error = errno;
            if (fd != root)
                close(fd);
            if (next < 0) {
                errno = error;
                return error == ENOENT;
            }
            fd = next;
            if (!trusted(fd, S_IFDIR)) {
                close(fd);
                return false;
            }
        }
        stream = fdopendir(fd);
        if (!stream)
            close(fd);
        return stream;
    }
};

struct File {
    char name[sizeof(dirent::d_name)];
    unsigned priority;
    int directory;
};

struct Files {
    File* files = nullptr;
    size_t count = 0, capacity = 0;

    ~Files() {
        free(files);
    }

    bool collect(DIR* stream, unsigned priority) {
        if (!stream)
            return true;
        for (;;) {
            errno = 0;
            auto* item = readdir(stream);
            if (!item)
                return !errno;
            const auto length = strlen(item->d_name);
            if (item->d_name[0] == '.' || length <= 6 ||
                strcmp(item->d_name + length - 6, ".rules"))
                continue;
            if (count == capacity) {
                auto* next =
                    static_cast<File*>(reallocarray(files, count ? 2 * count : 1, sizeof(File)));
                if (!next)
                    return false;
                files = next;
                capacity = count ? 2 * count : 1;
            }
            auto& file = files[count++];
            file.priority = priority;
            file.directory = dirfd(stream);
            if (file.directory < 0 || !word(file.name, item->d_name))
                return false;
        }
    }
};
}

struct Rule {
    unsigned fields, values[last], mask;
    char match_driver[64], selection[64], link[256], fs_id[37], partition_id[37];

    bool has(Field f) const {
        return fields & (1u << f);
    }

    bool field(Field f, const char* value) {
        if (has(f) || !*value)
            return false;
        fields |= 1u << f;
        auto& v = values[f];
        switch (f) {
        case kind:
        case parent_kind:
            for (unsigned i = 1; i < TU_DEV_POLICY; ++i)
                if (!strcmp(value, kinds[i])) {
                    v = i;
                    return true;
                }
            return false;
        case vendor:
        case product:
        case parent_vendor:
        case parent_product:
            return strlen(value) == 4 && number(value, 16, UINT16_MAX, v);
        case device_class: {
            const auto n = strlen(value);
            if ((n != 2 && n != 4 && n != 6) || !number(value, 16, 0xffffff, v))
                return false;
            const unsigned shift = (6 - n) * 4;
            mask = 0xffffffu & (0xffffffu << shift);
            v <<= shift;
            return true;
        }
        case transport:
            for (unsigned i = 1; i <= TU_DISK_USB; ++i)
                if (!strcmp(value, transports[i])) {
                    v = i;
                    return true;
                }
            return false;
        case uuid:
            return identifier(fs_id, value, false);
        case partuuid:
            return identifier(partition_id, value, true);
        case candidate:
            return word(match_driver, value) && driver_name(match_driver) && strcmp(value, "off") &&
                   strcmp(value, "embedded");
        case alias:
            return !strcmp(value, "-") || (word(link, value) && component(link, sizeof(link)));
        case driver:
            return !strcmp(value, "default") || (word(selection, value) && driver_name(selection));
        case mode:
            return number(value, 8, 0444, v) && !(v & ~0444u);
        case uid:
        case gid:
            return number(value, 10, UINT32_MAX - 1, v);
        default:
            return false;
        }
    }

    bool valid() const {
        if (!has(kind) || !(has(uid) || has(gid) || has(mode) || has(driver) || has(alias)))
            return false;
        const auto k = values[kind];
        if ((has(uuid) || has(partuuid)) && k != TU_DEV_PARTITION)
            return false;
        if ((has(driver) || has(candidate)) && k != TU_DEV_PCI)
            return false;
        if ((has(vendor) || has(product)) && k != TU_DEV_PCI && k != TU_DEV_USB)
            return false;
        if (has(transport) && k != TU_DEV_DISK && k != TU_DEV_PARTITION)
            return false;
        return !has(device_class) || k == TU_DEV_PCI || k == TU_DEV_USB || k == TU_DEV_INPUT;
    }

    bool matches(const tunix_device_record& r, const tunix_device_record* parent) const {
        if (values[kind] != r.kind || (has(vendor) && values[vendor] != r.vendor) ||
            (has(product) && values[product] != r.product) ||
            (has(device_class) && values[device_class] != (r.class_code & mask)) ||
            (has(transport) && values[transport] != r.transport) ||
            (has(uuid) && strcmp(fs_id, r.uuid)) ||
            (has(partuuid) && strcmp(partition_id, r.partuuid)) ||
            (has(candidate) && strcmp(match_driver, r.candidate)) ||
            (has(driver) && !r.candidate[0]))
            return false;
        return (!has(parent_kind) || (parent && values[parent_kind] == parent->kind)) &&
               (!has(parent_vendor) || (parent && values[parent_vendor] == parent->vendor)) &&
               (!has(parent_product) || (parent && values[parent_product] == parent->product));
    }
};

Rules::~Rules() {
    free(rules_);
}

void Rules::swap(Rules& other) {
    auto exchange = [](auto& a, auto& b) {
        auto old = a;
        a = b;
        b = old;
    };
    exchange(rules_, other.rules_);
    exchange(count_, other.count_);
    exchange(capacity_, other.capacity_);
}

bool Rules::parse(char* line) {
    if (auto* comment = strchr(line, '#'))
        *comment = 0;
    Rule rule{};
    char* state = nullptr;
    constexpr const char* space = " \t\r\n";
    for (auto* pair = strtok_r(line, space, &state); pair;
         pair = strtok_r(nullptr, space, &state)) {
        auto* value = strchr(pair, '=');
        if (!value)
            return false;
        *value++ = 0;
        unsigned f = 0;
        while (f != last && strcmp(pair, keys[f]))
            ++f;
        if (f == last || !rule.field(Field(f), value))
            return false;
    }
    if (!rule.fields)
        return true;
    if (!rule.valid())
        return false;
    if (count_ == capacity_) {
        const auto capacity = count_ ? count_ * 2 : 1;
        auto* next = static_cast<Rule*>(reallocarray(rules_, capacity, sizeof(Rule)));
        if (!next)
            return false;
        rules_ = next;
        capacity_ = capacity;
    }
    rules_[count_++] = rule;
    return true;
}

bool Rules::read_file(int directory, const char* name) {
    int fd = openat(directory, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return false;
    FILE* file = trusted(fd, S_IFREG) ? fdopen(fd, "r") : nullptr;
    if (!file) {
        close(fd);
        return false;
    }
    bool okay = true;
    char* line = nullptr;
    size_t capacity = 0, number = 0;
    for (;;) {
        const auto n = getline(&line, &capacity, file);
        if (n < 0) {
            okay = feof(file) && !ferror(file);
            break;
        }
        ++number;
        if (memchr(line, 0, size_t(n)) || !parse(line)) {
            dprintf(2, "device-srv: invalid rule in %s at line %zu\n", name, number);
            okay = false;
            errno = EINVAL;
            break;
        }
    }
    free(line);
    return !fclose(file) && okay;
}

bool Rules::load(int root) {
    static constexpr const char* defaults[]{"usr", "lib", "tunix", "device-rules.d", nullptr};
    static constexpr const char* overrides[]{"etc", "device-rules.d", nullptr};
    Source package, local;
    Files files;
    if (!trusted(root, S_IFDIR) || !package.open(root, defaults) || !local.open(root, overrides) ||
        !files.collect(package.stream, 0) || !files.collect(local.stream, 1))
        return false;
    if (files.count)
        qsort(files.files, files.count, sizeof(File), [](const void* a, const void* b) {
            const auto& x = *static_cast<const File*>(a);
            const auto& y = *static_cast<const File*>(b);
            int order = strcmp(x.name, y.name);
            return order ? order : int(x.priority) - int(y.priority);
        });
    Rules next;
    for (size_t i = 0; i < files.count; ++i) {
        auto& file = files.files[i];
        if (i + 1 < files.count && !strcmp(file.name, files.files[i + 1].name))
            continue;
        if (!next.read_file(file.directory, file.name))
            return false;
    }
    swap(next);
    return true;
}

tunix_device_rule Rules::evaluate(const tunix_device_list& list,
                                  const tunix_device_record& record) const {
    tunix_device_rule result{};
    result.id = record.id;
    result.mode = 0444;
    const auto* parent = record.parent ? parent_of(list, record.parent) : nullptr;
    for (size_t i = 0; i < count_; ++i) {
        const auto& rule = rules_[i];
        if (!rule.matches(record, parent))
            continue;
        if (rule.has(mode))
            result.mode = rule.values[mode];
        if (rule.has(uid))
            result.uid = rule.values[uid];
        if (rule.has(gid))
            result.gid = rule.values[gid];
        if (rule.has(alias))
            memcpy(result.alias, rule.link, sizeof(result.alias));
        if (rule.has(driver))
            memcpy(result.driver, rule.selection, sizeof(result.driver));
    }
    return result;
}
}
