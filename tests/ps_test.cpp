// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise the production parser, selection and rendering without inventing a
// second model of its behavior. Live exec/query coverage runs in the guest.
#include "../userspace/tools/ps.cpp"
#include <cassert>

extern "C" int tunix_process_query_v3(struct tunix_process_query_v3*) {
    return -1;
}

int main() {
    Options o;
    char a[] = "ps", b[] = "-ef", c[] = "-p", d[] = "1, 42", e[] = "-o", f[] = "pid=PROCESS ID";
    char* argv[]{a, b, c, d, e, f};
    assert(parse(o, 6, argv) && o.all && o.full && o.selectors_used == 2);
    assert(o.fields_used == 1 && !strcmp(o.fields[0].heading, "PROCESS ID"));
    Options bad;
    assert(!fields(bad, "unknown"));
    assert(!selectors(bad, 'p', "4294967296"));
    assert(!selectors(bad, 'p', "0"));
    assert(!selectors(bad, 'p', "-1"));
    assert(!selectors(bad, 'p', ""));
    Options empty;
    assert(fields(empty, "pid=") && !empty.fields[0].heading[0] && empty.fields[0].width == 3);
    for (unsigned i = 1; i < max_fields; ++i)
        assert(fields(empty, "pid"));
    assert(!fields(empty, "pid"));
    tunix_process_info_v3 row{};
    auto& p = row.base.base;
    p.pid = 42;
    p.ppid = 1;
    p.sid = 7;
    p.pgid = 9;
    p.euid = 100;
    p.ruid = 101;
    p.rgid = 55;
    row.terminal_id = 2;
    strcpy(row.terminal, "tty2");
    Options defaults;
    assert(selected(defaults, row, 100, 2));
    assert(!selected(defaults, row, 101, 2) && !selected(defaults, row, 100, 1));
    Options list;
    assert(selectors(list, 'g', "9") && !selected(list, row, 100, 2)); // session, not group
    assert(selectors(list, 'U', "101") && selected(list, row, 0, 0));  // union, not intersection
    Options tty;
    assert(selectors(tty, 't', "/dev/tty2") && selected(tty, row, 0, 0));
    row.terminal_id = 0;
    assert(!selected(tty, row, 0, 0));
    Options nonleaders;
    nonleaders.nonleaders = true;
    assert(selected(nonleaders, row, 0, 0));
    p.sid = p.pid;
    assert(!selected(nonleaders, row, 0, 0));
    char text[1024];
    duration(text, sizeof(text), 90061000000000ull);
    assert(!strcmp(text, "1-01:01:01"));
    Field field{"pcpu", {}, 0};
    p.sampled_ns = 2000000000;
    p.started_ns = 1000000000;
    p.valid = TU_PROCESS_CPU_VALID;
    row.base.user_ns = 2000000000;
    row.base.kernel_ns = 500000000;
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "250.0"));
    p.valid = 0;
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "-"));
    field.key = "args";
    p.valid = TU_PROCESS_ARGS_VALID | TU_PROCESS_ARGS_TRUNCATED;
    strcpy(row.args, "hello\033[2J\nworld");
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "hello?[2J?world..."));
    p.valid = TU_PROCESS_NAME_VALID;
    strcpy(p.name, "private");
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "[private]"));
    field.key = "nice";
    p.valid = TU_PROCESS_NICE_VALID;
    row.nice = 0;
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "0"));
    field.key = "stat";
    p.state = TU_PROCESS_STOPPED;
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "T"));
    p.state = TU_PROCESS_LIVE;
    p.valid = 0;
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "?"));
    field.key = "time";
    p.valid = TU_PROCESS_CPU_VALID;
    row.base.user_ns = UINT64_MAX;
    row.base.kernel_ns = 1;
    value(field, row, text, sizeof(text));
    assert(!strcmp(text, "-"));
    Options bounded;
    for (unsigned i = 0; i < max_selectors; ++i)
        assert(selectors(bounded, 'p', "1"));
    assert(!selectors(bounded, 'p', "1"));
    puts("ps production selection and formatting tests passed");
}
