// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "thread_internal.hpp"
#include "timezone_data.hpp"
#include "wait_internal.hpp"
#include "upstream/musl/time/time_impl.h"

extern "C" int __tunix_timezone_environment(char*, size_t);
extern "C" bool __tunix_secure;

namespace {
constexpr size_t name_bytes = NAME_MAX + 1;
char legacy_names[2][name_bytes]{"UTC", "UTC"};
}

extern "C" {
char* tzname[2]{legacy_names[0], legacy_names[1]};
long timezone;
int daylight;
}

namespace {
constexpr int day_seconds = 24 * 60 * 60;
constexpr size_t rule_bytes = 2 * name_bytes + 96;

enum class RuleKind { ordinal, julian, week };

struct Rule {
    RuleKind kind;
    int day, month, week;
    int time = 2 * 60 * 60; ///< Seconds relative to local midnight before the transition.
};

struct Zone {
    char names[2][name_bytes]{"UTC", "UTC"};
    int offsets[2]{}; ///< Seconds east of UTC.
    bool daylight = false;
    Rule start{RuleKind::week, 0, 3, 2}, finish{RuleKind::week, 0, 11, 1};
};

bool digit(char c) {
    return unsigned(c) - '0' < 10;
}

bool letter(char c) {
    return (unsigned(c) | 32) - 'a' < 26;
}

struct Parser {
    const char* at;

    bool take(char c) {
        if (*at != c)
            return false;
        ++at;
        return true;
    }

    bool number(int& result, int maximum) {
        if (!digit(*at))
            return false;
        result = 0;
        do {
            result = result * 10 + (*at++ - '0');
            if (result > maximum)
                return false;
        } while (digit(*at));
        return true;
    }

    bool name(char (&out)[name_bytes]) {
        const bool quoted = take('<');
        const auto* start = at;
        while (letter(*at) || (quoted && (digit(*at) || *at == '+' || *at == '-')))
            ++at;
        const auto bytes = size_t(at - start);
        if (bytes < 3 || bytes >= name_bytes || (quoted && !take('>')))
            return false;
        memcpy(out, start, bytes);
        out[bytes] = 0;
        return true;
    }

    bool offset(int& seconds, int maximum_hours) {
        const bool negative = take('-');
        if (!negative)
            take('+');
        int hours, minutes = 0, remainder = 0;
        if (!number(hours, maximum_hours))
            return false;
        if (take(':')) {
            if (!number(minutes, 59) || (take(':') && !number(remainder, 59)))
                return false;
        }
        seconds = hours * 3600 + minutes * 60 + remainder;
        if (negative)
            seconds = -seconds;
        return true;
    }

    bool rule(Rule& rule) {
        rule = {};
        if (take('M')) {
            rule.kind = RuleKind::week;
            if (!number(rule.month, 12) || !rule.month || !take('.') || !number(rule.week, 5) ||
                !rule.week || !take('.') || !number(rule.day, 6))
                return false;
        } else {
            const bool julian = take('J');
            rule.kind = julian ? RuleKind::julian : RuleKind::ordinal;
            if (!number(rule.day, 365) || (julian && !rule.day))
                return false;
        }
        return !take('/') || offset(rule.time, 167);
    }
};

int parse(const char* input, Zone& zone) {
    if (!*input || !strcmp(input, "UTC"))
        return 0;
    if (!strcmp(input, "GMT")) {
        memcpy(zone.names[0], "GMT", 4);
        return 0;
    }
    Parser parser{input};
    int west;
    if (!parser.name(zone.names[0]) || !parser.offset(west, 24))
        return ENOTSUP; // Try the zoneinfo directory for a geographical name.
    zone.offsets[0] = -west;
    if (!*parser.at) {
        zone.offsets[1] = zone.offsets[0];
        return 0;
    }
    if (!parser.name(zone.names[1]))
        return EINVAL;
    zone.daylight = true;
    zone.offsets[1] = zone.offsets[0] + 3600;
    if (*parser.at && *parser.at != ',') {
        if (!parser.offset(west, 24))
            return EINVAL;
        zone.offsets[1] = -west;
    }
    if (!*parser.at)
        return 0; // Implementation-defined recurring US rules when no dates are given.
    return parser.take(',') && parser.rule(zone.start) && parser.take(',') &&
                   parser.rule(zone.finish) && !*parser.at
               ? 0
               : EINVAL;
}

struct Transition {
    time_t at;
    unsigned kind; ///< 0 selects standard time, 1 selects daylight time.
};

struct RuleCache {
    time_t beginning = 0, end = 0;
    Transition transitions[6]{};
};

struct Selection {
    Zone zone;
    RuleCache rules;
    char source[rule_bytes];
    char abbreviation[name_bytes];
    bool initialized = false;
    int error = 0;
    uint64_t legacy_revision = 0;
    time_t system_until = 0;
};

thread_local Selection selected;

bool file_zone(const Selection& s) {
    return s.error == ENOTSUP || s.source[0] == ':';
}

// Select an installed name, never a caller-selected absolute path for secure
// programs. A minimal recovery image has neither localtime nor tzdata.
void system_name(char (&input)[rule_bytes]) {
    constexpr char prefix[] = "/usr/share/zoneinfo/";
    char target[sizeof(prefix) + rule_bytes];
    const auto bytes = readlink("/etc/localtime", target, sizeof(target));
    input[0] = 0;
    if (bytes > ssize_t(sizeof(prefix) - 1) && bytes < ssize_t(sizeof(target)) &&
        !memcmp(target, prefix, sizeof(prefix) - 1)) {
        target[bytes] = 0;
        const char* name = target + sizeof(prefix) - 1;
        if (strlen(name) < sizeof(input) - 1) {
            input[0] = ':';
            strcpy(input + 1, name);
        }
    } else if (!__tunix_secure && bytes < 0 && errno == EINVAL) {
        strcpy(input, ":/etc/localtime"); // A manually installed TZif file.
    }
}

Selection* timezone_selection(bool refresh = false) {
    char input[rule_bytes];
    const auto error = __tunix_timezone_environment(input, sizeof(input));
    if (error == ENOENT) {
        // The common path uses the userspace clock. Only a thread actually
        // converting local time probes the link, at most once per second.
        const int saved = errno;
        timespec now{};
        const bool timed = clock_gettime(CLOCK_MONOTONIC, &now) == 0;
        if (!refresh && timed && now.tv_sec < selected.system_until)
            return &selected;
        system_name(input);
        selected.system_until = timed ? now.tv_sec + 1 : 0;
        errno = saved;
    } else if (error) {
        errno = error;
        return nullptr;
    } else {
        selected.system_until = 0;
    }
    if (!selected.initialized || strcmp(selected.source, input)) {
        selected.zone = {};
        selected.rules.beginning = selected.rules.end = 0;
        selected.legacy_revision = 0;
        selected.error = parse(input, selected.zone);
        strcpy(selected.source, input);
        selected.initialized = true;
    }
    if (selected.error && !file_zone(selected)) {
        errno = selected.error;
        return nullptr;
    }
    return &selected;
}

int weekday(time_t timestamp) {
    // This input is an exact Gregorian day boundary, even before the epoch.
    const auto day = (timestamp / day_seconds + 4) % 7;
    return day < 0 ? int(day + 7) : int(day);
}

time_t transition(long long year, const Rule& rule, int previous_offset) {
    int leap;
    const auto jan = __tunix_year_to_secs(year, &leap);
    int days = 0;
    switch (rule.kind) {
    case RuleKind::ordinal:
        days = rule.day;
        break;
    case RuleKind::julian:
        days = rule.day - 1 + (leap && rule.day >= 60);
        break;
    case RuleKind::week: {
        const auto month = __tunix_month_to_secs(rule.month - 1, leap);
        const auto start = jan + month;
        int day = (rule.day - weekday(start) + 7) % 7 + (rule.week - 1) * 7;
        const auto next =
            rule.month == 12 ? (365 + leap) * day_seconds : __tunix_month_to_secs(rule.month, leap);
        if (month + day * day_seconds >= next)
            day -= 7;
        days = month / day_seconds + day;
        break;
    }
    }
    return jan + days * day_seconds + rule.time - previous_offset;
}

bool daylight_at(const Zone& zone, RuleCache& rules, time_t seconds, unsigned& kind) {
    kind = 0;
    if (!zone.daylight)
        return true;
    if (seconds < rules.beginning || seconds >= rules.end) {
        tm utc;
        if (!gmtime_r(&seconds, &utc))
            return false;
        const long long year = utc.tm_year;
        rules.beginning = __tunix_year_to_secs(year, nullptr);
        rules.end = __tunix_year_to_secs(year + 1, nullptr);
        for (int i = 0; i != 3; ++i) {
            const auto at = year - 1 + i;
            rules.transitions[2 * i] = {transition(at, zone.start, zone.offsets[0]), 1};
            rules.transitions[2 * i + 1] = {transition(at, zone.finish, zone.offsets[1]), 0};
        }
    }
    // Rules can straddle New Year and the daylight season may span two years.
    time_t latest = INT64_MIN;
    for (const auto& change : rules.transitions) {
        if (change.at > seconds || change.at < latest)
            continue;
        latest = change.at;
        kind = change.kind;
    }
    return true;
}

bool local(Selection& selection, time_t seconds, tm& result) {
    unsigned kind;
    if (!daylight_at(selection.zone, selection.rules, seconds, kind))
        return false;
    const auto offset = selection.zone.offsets[kind];
    time_t shifted;
    if (__builtin_add_overflow(seconds, time_t(offset), &shifted)) {
        errno = EOVERFLOW;
        return false;
    }
    if (!gmtime_r(&shifted, &result))
        return false;
    result.tm_isdst = kind;
    result.tm_gmtoff = offset;
    result.tm_zone = selection.zone.names[kind];
    return true;
}

struct Snapshot {
    void* bytes = nullptr;
    tunix::timezone::File file;
    Zone footer;
    RuleCache rules;
};

tunix::sync::Lock zone_lock;
Snapshot cached;
char cached_source[rule_bytes];
char legacy_source[rule_bytes];
uint64_t legacy_revision = 1;

void publish_legacy(Selection& selection, const Zone& zone) {
    // zone_lock serializes writers. Direct application reads of these POSIX
    // globals require external synchronization with timezone changes.
    auto revision = __atomic_load_n(&legacy_revision, __ATOMIC_RELAXED);
    if (strcmp(selection.source, legacy_source)) {
        strcpy(legacy_names[0], zone.names[0]);
        strcpy(legacy_names[1], zone.names[zone.daylight]);
        timezone = -long(zone.offsets[0]);
        daylight = zone.daylight;
        strcpy(legacy_source, selection.source);
        __atomic_store_n(&legacy_revision, ++revision, __ATOMIC_RELEASE);
    }
    selection.legacy_revision = revision;
}

void recurring_legacy(Selection& selection) {
    if (selection.legacy_revision == __atomic_load_n(&legacy_revision, __ATOMIC_ACQUIRE))
        return;
    zone_lock.lock();
    publish_legacy(selection, selection.zone);
    zone_lock.unlock();
}

int zone_path(const char* source, char (&path)[PATH_MAX]) {
    if (*source == ':')
        ++source;
    if (!*source)
        return EINVAL;
    if (*source == '/') {
        if (__tunix_secure)
            return EACCES;
        strcpy(path, source);
        return 0;
    }
    for (const char* p = source; *p;) {
        const auto bytes = strcspn(p, "/");
        if (!bytes || (bytes == 1 && p[0] == '.') || (bytes == 2 && p[0] == '.' && p[1] == '.'))
            return EINVAL;
        p += bytes;
        if (*p && !*++p)
            return EINVAL;
    }
    constexpr char prefix[] = "/usr/share/zoneinfo/";
    static_assert(sizeof(prefix) + rule_bytes <= PATH_MAX);
    memcpy(path, prefix, sizeof(prefix) - 1);
    strcpy(path + sizeof(prefix) - 1, source);
    return 0;
}

int read_zone(int fd, char* bytes, off_t first, off_t end) {
    for (auto at = first; at < end;) {
        const auto got = pread(fd, bytes + at, size_t(end - at), at);
        if (got > 0)
            at += got;
        else if (!got || errno != EINTR)
            return got ? errno : EIO;
    }
    return 0;
}

int load_snapshot(const char* source, Snapshot& snapshot) {
    char path[PATH_MAX];
    if (auto error = zone_path(source, path))
        return error;
    tunix::thread::DeferCancellation defer;
    const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return errno;
    struct stat status{};
    int error = fstat(fd, &status) ? errno : 0;
    if (!error && (!S_ISREG(status.st_mode) || status.st_size < 44))
        error = EINVAL;
    char signature[5];
    if (!error)
        error = read_zone(fd, signature, 0, sizeof(signature));
    if (!error && (memcmp(signature, "TZif", 4) ||
                   (signature[4] && (signature[4] < '2' || signature[4] > '4'))))
        error = EINVAL;
    if (!error) {
        auto* bytes = static_cast<char*>(malloc(size_t(status.st_size)));
        snapshot.bytes = bytes;
        if (!bytes) {
            error = ENOMEM;
        } else {
            // Parse a private snapshot so concurrent changes cannot invalidate
            // checked offsets, counts or string termination after admission.
            memcpy(bytes, signature, sizeof(signature));
            error = read_zone(fd, bytes, sizeof(signature), status.st_size);
        }
    }
    close(fd);
    if (!error)
        error = snapshot.file.parse(snapshot.bytes, size_t(status.st_size));
    if (!error && snapshot.file.footer_bytes()) {
        char rule[rule_bytes];
        const auto bytes = snapshot.file.footer_bytes();
        if (bytes >= sizeof(rule))
            return EINVAL;
        memcpy(rule, snapshot.file.footer(), bytes);
        rule[bytes] = 0;
        error = parse(rule, snapshot.footer);
    }
    return error;
}

// Retain one process-wide snapshot while converting. File I/O and allocation
// run outside the lock. Copy the selected name before relinquishing the lease.
struct FileLease {
    void* release = nullptr;
    bool held = false;

    int acquire(const char* source) {
        zone_lock.lock();
        if (!cached.bytes || strcmp(cached_source, source)) {
            zone_lock.unlock();
            Snapshot candidate;
            const int error = load_snapshot(source, candidate);
            release = candidate.bytes;
            if (error)
                return error;
            zone_lock.lock();
            if (!cached.bytes || strcmp(cached_source, source)) {
                release = cached.bytes;
                cached = candidate;
                strcpy(cached_source, source);
            }
        }
        held = true;
        return 0;
    }

    ~FileLease() {
        if (held)
            zone_lock.unlock();
        if (release)
            free(release);
    }
};

tunix::timezone::LocalType lookup_type(time_t seconds) {
    if (cached.file.uses_footer(seconds)) {
        unsigned kind;
        if (!daylight_at(cached.footer, cached.rules, seconds, kind))
            return {};
        return {cached.footer.offsets[kind], kind != 0, cached.footer.names[kind]};
    }
    return cached.file.type(cached.file.type_at(seconds));
}

bool file_local(Selection& selection, time_t seconds, tm& result) {
    const auto type = lookup_type(seconds);
    if (!type.name)
        return false;
    time_t shifted;
    if (__builtin_add_overflow(seconds, time_t(type.offset), &shifted)) {
        errno = EOVERFLOW;
        return false;
    }
    if (!gmtime_r(&shifted, &result))
        return false;
    const auto length = strnlen(type.name, name_bytes);
    if (length == name_bytes) {
        errno = EINVAL;
        return false;
    }
    memcpy(selection.abbreviation, type.name, length + 1);
    result.tm_gmtoff = type.offset;
    result.tm_isdst = type.daylight;
    result.tm_zone = selection.abbreviation;
    return true;
}

bool invert_file(time_t wall, int is_dst, time_t& chosen) {
    // The format's one-byte type indexes bound this search independently of
    // historical transition count. Each candidate uses a binary UTC lookup.
    const auto count = cached.file.type_count();
    const unsigned footer_count = cached.file.footer_bytes() ? 1 + cached.footer.daylight : 0;
    int best = 0;
    for (unsigned i = 0; i < count + footer_count; ++i) {
        const auto type = i < count ? cached.file.type(i)
                                    : tunix::timezone::LocalType{cached.footer.offsets[i - count],
                                                                 i != count, nullptr};
        const time_t utc = wall - type.offset;
        const auto actual = lookup_type(utc);
        if (!actual.name)
            continue;
        const bool matches = is_dst < 0 || (is_dst != 0) == type.daylight;
        int priority = 0;
        if (type.offset == actual.offset) {
            priority = 3 + (is_dst < 0 || (is_dst != 0) == actual.daylight);
        } else {
            // A forward jump crosses between these two types in both
            // directions. Ignore offsets unrelated to the local gap.
            const auto other = lookup_type(wall - actual.offset);
            if (other.name && other.offset == type.offset)
                priority = matches ? 2 : 1;
        }
        if (priority && (priority > best || (priority == best && utc > chosen))) {
            chosen = utc;
            best = priority;
        }
    }
    return best != 0;
}

tm* convert_local(const time_t* seconds, tm* result, bool set_legacy) {
    auto* selection = timezone_selection();
    if (!selection)
        return nullptr;
    if (!file_zone(*selection)) {
        if (set_legacy)
            recurring_legacy(*selection);
        return local(*selection, *seconds, *result) ? result : nullptr;
    }
    FileLease lease;
    if (const auto error = lease.acquire(selection->source)) {
        errno = error;
        return nullptr;
    }
    if (set_legacy)
        publish_legacy(*selection, cached.footer);
    return file_local(*selection, *seconds, *result) ? result : nullptr;
}
}

namespace tunix::timezone {
int validate_installed_zone(const char* name) {
    if (!name || !*name || *name == '/' || *name == ':' || strlen(name) >= rule_bytes)
        return EINVAL;
    Snapshot candidate;
    const int error = load_snapshot(name, candidate);
    free(candidate.bytes);
    return error;
}
} // namespace tunix::timezone

extern "C" struct tm* localtime_r(const time_t* seconds, struct tm* result) {
    return convert_local(seconds, result, false);
}

extern "C" struct tm* __tunix_localtime(const time_t* seconds, struct tm* result) {
    return convert_local(seconds, result, true);
}

extern "C" time_t mktime(struct tm* value) {
    auto* selection = timezone_selection();
    if (!selection)
        return -1;

    // Normalize month/day/sub-day fields before testing the two UTC candidates.
    const time_t wall = __tunix_tm_to_secs(value);
    if (file_zone(*selection)) {
        FileLease lease;
        if (const auto error = lease.acquire(selection->source)) {
            errno = error;
            return -1;
        }
        publish_legacy(*selection, cached.footer);
        time_t utc = 0;
        if (!invert_file(wall, value->tm_isdst, utc)) {
            errno = EOVERFLOW;
            return -1;
        }
        tm converted{};
        if (!file_local(*selection, utc, converted))
            return -1;
        *value = converted;
        return utc;
    }
    recurring_legacy(*selection);
    const auto& zone = selection->zone;
    const time_t standard = wall - zone.offsets[0];
    const time_t daylight = wall - zone.offsets[1];
    auto chosen = standard;
    if (zone.daylight) {
        unsigned at_standard, at_daylight;
        if (!daylight_at(zone, selection->rules, standard, at_standard) ||
            !daylight_at(zone, selection->rules, daylight, at_daylight))
            return -1;
        if (value->tm_isdst > 0 || (value->tm_isdst < 0 && at_standard && at_daylight))
            chosen = daylight;
        // With no exact wall-time match (a forward jump), choose the candidate
        // that normalizes to the first later wall time.
        if (value->tm_isdst < 0 && at_standard && !at_daylight && daylight > standard)
            chosen = daylight;
    }

    tm converted{};
    if (!local(*selection, chosen, converted))
        return -1;
    *value = converted;
    return chosen;
}

extern "C" void tzset() {
    auto* selection = timezone_selection(true);
    if (!selection)
        return;
    if (!file_zone(*selection)) {
        recurring_legacy(*selection);
        return;
    }
    FileLease lease;
    if (const auto error = lease.acquire(selection->source))
        errno = error;
    else
        publish_legacy(*selection, cached.footer);
}

extern "C" void __tunix_timezone_prefork() {
    zone_lock.lock();
}

extern "C" void __tunix_timezone_postfork(long result) {
    if (!result)
        __atomic_store_n(&zone_lock.state, 0, __ATOMIC_RELEASE);
    else
        zone_lock.unlock();
}
