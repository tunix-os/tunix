// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <unistd.h>
#include <stdint.h>
#include <tunix/process_info.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pwd.h>
#include <grp.h>
#include <time.h>

// POSIX selection/formatting stays in userspace; the kernel supplies versioned
// facts rather than presentation strings, account database names or percentages.
namespace {
constexpr unsigned max_rows = 4096, max_fields = 32, max_selectors = 256;

struct Field {
    const char* key;
    char heading[128];
    unsigned width;
};

struct Selector {
    char kind;
    uint32_t id;
    char tty[TU_PROCESS_INFO_TTY];
};

struct Options {
    Field fields[max_fields]{};
    Selector selectors[max_selectors]{};
    unsigned fields_used = 0, selectors_used = 0;
    bool all = false, terminals = false, nonleaders = false, full = false, long_form = false;
};

struct Description {
    const char* key;
    const char* heading;
};

constexpr Description descriptions[] = {
    {"pid", "PID"},     {"ppid", "PPID"},    {"pgid", "PGID"},     {"sid", "SID"},
    {"ruser", "RUSER"}, {"user", "USER"},    {"rgroup", "RGROUP"}, {"group", "GROUP"},
    {"uid", "UID"},     {"gid", "GID"},      {"pcpu", "%CPU"},     {"vsz", "VSZ"},
    {"rss", "RSS"},     {"nice", "NI"},      {"etime", "ELAPSED"}, {"time", "TIME"},
    {"tty", "TT"},      {"comm", "COMMAND"}, {"args", "COMMAND"},  {"stat", "S"},
    {"nlwp", "NLWP"},   {"pri", "PRI"},      {"addr", "ADDR"},     {"wchan", "WCHAN"},
    {"flags", "F"},     {"stime", "STIME"}};
tunix_process_info_v3 rows[max_rows];
unsigned row_count;

bool separator(char c) {
    return c == ' ' || c == '\t' || c == ',';
}

void clean(char* text) {
    for (; *text; ++text)
        if (static_cast<unsigned char>(*text) < 32 || static_cast<unsigned char>(*text) >= 127)
            *text = '?';
}

bool number(const char* text, uint32_t& value) {
    if (!*text)
        return false;
    uint64_t n = 0;
    for (; *text; ++text) {
        if (*text < '0' || *text > '9')
            return false;
        n = n * 10 + unsigned(*text - '0');
        if (n > UINT32_MAX)
            return false;
    }
    value = n;
    return true;
}

bool fields(Options& options, const char* text) {
    bool added = false;
    while (*text) {
        while (separator(*text))
            ++text;
        if (!*text)
            break;
        char key[32];
        unsigned n = 0;
        while (*text && !separator(*text) && *text != '=') {
            if (n + 1 == sizeof(key))
                return false;
            key[n++] = *text++;
        }
        key[n] = 0;
        const Description* match = nullptr;
        for (const auto& d : descriptions)
            if (!strcmp(key, d.key))
                match = &d;
        if (!match || options.fields_used == max_fields)
            return false;
        auto& f = options.fields[options.fields_used++];
        f.key = match->key;
        const char* heading = match->heading;
        // POSIX: after '=' the entire remainder of this -o argument is a header.
        const bool override = *text == '=';
        if (override)
            heading = ++text;
        if (strlen(heading) >= sizeof(f.heading))
            return false;
        strcpy(f.heading, heading);
        clean(f.heading);
        f.width = strlen(*heading ? heading : match->heading);
        added = true;
        if (override)
            break;
    }
    return added;
}

bool selectors(Options& options, char kind, const char* text) {
    bool added = false;
    while (*text) {
        while (separator(*text))
            ++text;
        if (!*text)
            break;
        char word[128];
        unsigned n = 0;
        while (*text && !separator(*text)) {
            if (n + 1 == sizeof(word))
                return false;
            word[n++] = *text++;
        }
        word[n] = 0;
        if (options.selectors_used == max_selectors)
            return false;
        auto& s = options.selectors[options.selectors_used++];
        s.kind = kind;
        if (kind == 't') {
            const char* tty = !strncmp(word, "/dev/", 5) ? word + 5 : word;
            if (!*tty || strlen(tty) >= sizeof(s.tty))
                return false;
            strcpy(s.tty, tty);
        } else if (!number(word, s.id)) {
            if (kind == 'u' || kind == 'U') {
                auto* user = getpwnam(word);
                if (!user)
                    return false;
                s.id = user->pw_uid;
            } else if (kind == 'G') {
                auto* group = getgrnam(word);
                if (!group)
                    return false;
                s.id = group->gr_gid;
            } else
                return false;
        }
        if ((kind == 'p' || kind == 'g') && (!s.id || s.id > INT32_MAX))
            return false;
        added = true;
    }
    return added;
}

bool parse(Options& options, int argc, char** argv) {
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--"))
            return i + 1 == argc;
        if (argv[i][0] != '-' || !argv[i][1])
            return false;
        for (const char* at = argv[i] + 1; *at; ++at) {
            switch (*at) {
            case 'A':
            case 'e':
                options.all = true;
                break;
            case 'a':
                options.terminals = true;
                break;
            case 'd':
                options.nonleaders = true;
                break;
            case 'f':
                options.full = true;
                break;
            case 'l':
                options.long_form = true;
                break;
            case 'o':
            case 'p':
            case 'g':
            case 'G':
            case 'u':
            case 'U':
            case 't': {
                const char kind = *at;
                const char* argument = at + 1;
                if (!*argument) {
                    if (++i == argc)
                        return false;
                    argument = argv[i];
                }
                if (!(kind == 'o' ? fields(options, argument) : selectors(options, kind, argument)))
                    return false;
                at += strlen(at) - 1;
                break;
            }
            default:
                return false;
            }
        }
    }
    return true;
}

bool selected(const Options& options, const tunix_process_info_v3& row, uint32_t uid,
              uint64_t terminal) {
    const auto& p = row.base.base;
    if (options.all || (options.terminals && row.terminal_id && p.pid != p.sid) ||
        (options.nonleaders && p.pid != p.sid))
        return true;
    for (unsigned i = 0; i < options.selectors_used; ++i) {
        const auto& s = options.selectors[i];
        switch (s.kind) {
        case 'p':
            if (uint32_t(p.pid) == s.id)
                return true;
            break;
        case 'g':
            if (uint32_t(p.sid) == s.id)
                return true;
            break;
        case 'G':
            if (p.rgid == s.id)
                return true;
            break;
        case 'u':
            if (p.euid == s.id)
                return true;
            break;
        case 'U':
            if (p.ruid == s.id)
                return true;
            break;
        case 't':
            if (row.terminal_id && !strcmp(row.terminal, s.tty))
                return true;
            break;
        }
    }
    return !options.all && !options.terminals && !options.nonleaders && !options.selectors_used &&
           p.euid == uid && row.terminal_id == terminal;
}

void duration(char* out, size_t size, uint64_t ns) {
    const auto seconds = ns / 1000000000, days = seconds / 86400;
    if (days)
        snprintf(out, size, "%llu-%02llu:%02llu:%02llu", (unsigned long long)days,
                 (unsigned long long)(seconds / 3600 % 24), (unsigned long long)(seconds / 60 % 60),
                 (unsigned long long)(seconds % 60));
    else
        snprintf(out, size, "%02llu:%02llu:%02llu", (unsigned long long)(seconds / 3600),
                 (unsigned long long)(seconds / 60 % 60), (unsigned long long)(seconds % 60));
}

void value(const Field& field, const tunix_process_info_v3& row, char* out, size_t size) {
    const auto& p = row.base.base;
    const auto& v = row.base;
    const char* key = field.key;
    strcpy(out, "-");
    uint64_t n = 0;
    bool numeric = true;
    if (!strcmp(key, "pid"))
        n = p.pid;
    else if (!strcmp(key, "ppid"))
        n = p.ppid;
    else if (!strcmp(key, "pgid"))
        n = p.pgid;
    else if (!strcmp(key, "sid"))
        n = p.sid;
    else if (!strcmp(key, "uid"))
        n = p.euid;
    else if (!strcmp(key, "gid"))
        n = p.egid;
    else if (!strcmp(key, "nlwp"))
        n = p.threads;
    else if (!strcmp(key, "vsz") && (p.valid & TU_PROCESS_MEMORY_VALID))
        n = p.virtual_bytes / 1024;
    else if (!strcmp(key, "rss") && (p.valid & TU_PROCESS_RSS_VALID))
        n = v.resident_bytes / 1024;
    else
        numeric = false;
    if (numeric)
        snprintf(out, size, "%llu", (unsigned long long)n);
    else if (!strcmp(key, "user") || !strcmp(key, "ruser")) {
        const auto uid = key[0] == 'r' ? p.ruid : p.euid;
        auto* account = getpwuid(uid);
        if (account)
            snprintf(out, size, "%s", account->pw_name);
        else
            snprintf(out, size, "%u", uid);
    } else if (!strcmp(key, "group") || !strcmp(key, "rgroup")) {
        const auto gid = key[0] == 'r' ? p.rgid : p.egid;
        auto* account = getgrgid(gid);
        if (account)
            snprintf(out, size, "%s", account->gr_name);
        else
            snprintf(out, size, "%u", gid);
    } else if (!strcmp(key, "tty"))
        snprintf(out, size, "%s", row.terminal_id ? row.terminal : "?");
    else if (!strcmp(key, "comm") && (p.valid & TU_PROCESS_NAME_VALID))
        snprintf(out, size, "%s", p.name);
    else if (!strcmp(key, "args")) {
        if (p.valid & TU_PROCESS_ARGS_VALID)
            snprintf(out, size, "%s%s", row.args, p.valid & TU_PROCESS_ARGS_TRUNCATED ? "..." : "");
        else if (p.valid & TU_PROCESS_NAME_VALID)
            snprintf(out, size, "[%s]", p.name);
    } else if (!strcmp(key, "etime") && p.sampled_ns >= p.started_ns)
        duration(out, size, p.sampled_ns - p.started_ns);
    else if (!strcmp(key, "time") && (p.valid & TU_PROCESS_CPU_VALID) &&
             v.user_ns <= UINT64_MAX - v.kernel_ns)
        duration(out, size, v.user_ns + v.kernel_ns);
    else if (!strcmp(key, "pcpu") && (p.valid & TU_PROCESS_CPU_VALID) &&
             p.sampled_ns > p.started_ns) {
        // Presentation-only ratio; no float state or rounding enters kernel accounting.
        const double percent =
            (double(v.user_ns) + double(v.kernel_ns)) * 100.0 / double(p.sampled_ns - p.started_ns);
        snprintf(out, size, "%.1f", percent);
    } else if (!strcmp(key, "nice") && (p.valid & TU_PROCESS_NICE_VALID)) {
        snprintf(out, size, "%d", row.nice);
    } else if (!strcmp(key, "stime") && (p.valid & TU_PROCESS_START_VALID)) {
        const time_t start = row.started_realtime_ns / 1000000000;
        struct tm date;
        if (gmtime_r(&start, &date))
            strftime(out, size, "%Y-%m-%dT%H:%M:%SZ", &date);
    } else if (!strcmp(key, "stat")) {
        const char state = p.state == TU_PROCESS_ZOMBIE              ? 'Z'
                           : p.state == TU_PROCESS_STOPPED           ? 'T'
                           : p.state == TU_PROCESS_EXITING           ? 'X'
                           : !(p.valid & TU_PROCESS_RUN_STATE_VALID) ? '?'
                           : row.run_state == TU_PROCESS_RUNNABLE    ? 'R'
                                                                     : 'S';
        out[0] = state;
        out[1] = 0;
    }
    clean(out);
}
}

int posix_ps(int argc, char** argv) {
    Options options;
    if (!parse(options, argc, argv)) {
        fprintf(
            stderr,
            "usage: ps [-aAdefl] [-p pids] [-g sessions] [-G groups] [-u users] [-U users] [-t terminals] [-o format]...\n");
        return 2;
    }
    if (!options.fields_used) {
        const char* format =
            options.long_form
                ? (options.full
                       ? "flags stat uid pid ppid pcpu pri nice addr vsz wchan stime tty time args"
                       : "flags stat uid pid ppid pcpu pri nice addr vsz wchan tty time comm")
            : options.full ? "user pid ppid pcpu stime tty time args"
                           : "pid tty time comm";
        fields(options, format);
    }
    struct tunix_process_query_v3 query{};
    query.version = 3;
    query.bytes = sizeof(query);
    query.pid = getpid();
    if (tunix_process_query_v3(&query) || query.count != 1) {
        perror("ps self");
        return 1;
    }
    const auto uid = query.records[0].base.base.euid;
    const auto terminal = query.records[0].terminal_id;
    query.after = query.limit = 0;
    query.pid = 0;
    row_count = 0;
    do {
        if (tunix_process_query_v3(&query)) {
            perror("ps query");
            return 1;
        }
        for (unsigned i = 0; i < query.count; ++i) {
            if (row_count == max_rows) {
                fprintf(stderr, "ps: snapshot exceeds 4096 records\n");
                return 1;
            }
            rows[row_count++] = query.records[i];
        }
    } while (query.count);
    char text[TU_PROCESS_INFO_ARGS + 4];
    unsigned shown = 0;
    bool heading = false;
    for (unsigned j = 0; j < options.fields_used; ++j)
        heading |= options.fields[j].heading[0] != 0;
    for (unsigned i = 0; i < row_count; ++i) {
        if (!selected(options, rows[i], uid, terminal))
            continue;
        ++shown;
        for (unsigned j = 0; j < options.fields_used; ++j) {
            auto& f = options.fields[j];
            value(f, rows[i], text, sizeof(text));
            if (strlen(text) > f.width)
                f.width = strlen(text);
        }
    }
    if (heading) {
        for (unsigned j = 0; j < options.fields_used; ++j) {
            const auto& f = options.fields[j];
            if (j + 1 == options.fields_used)
                printf("%s\n", f.heading);
            else
                printf("%-*s ", int(f.width), f.heading);
        }
    }
    for (unsigned i = 0; i < row_count; ++i) {
        if (!selected(options, rows[i], uid, terminal))
            continue;
        for (unsigned j = 0; j < options.fields_used; ++j) {
            const auto& f = options.fields[j];
            value(f, rows[i], text, sizeof(text));
            if (j + 1 == options.fields_used)
                printf("%s\n", text);
            else
                printf("%-*s ", int(f.width), text);
        }
    }
    return fflush(stdout) || ferror(stdout) || !shown ? 1 : 0;
}
