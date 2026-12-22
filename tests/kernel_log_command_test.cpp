// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <vector>
#include <string>
#include <tunix/kernel_log.h>
#include <unistd.h>
#include <cstdio>
#include <cstring>
#include "../userspace/tools/kernel_log.cpp"

namespace {
std::vector<tunix_log_record> source;
unsigned opened_flags;

tunix_log_record message(const char* text, uint64_t time, uint32_t flags = TU_LOG_TIMESTAMP) {
    tunix_log_record r{};
    r.version = TU_LOG_VERSION;
    r.bytes = sizeof(r);
    r.ring = 1;
    r.cpu = 0;
    r.sequence = source.size() + 1;
    r.timestamp_ns = time;
    r.flags = flags;
    r.level = 2;
    memcpy(r.component, "test", 4);
    r.component_bytes = 4;
    r.text_bytes = strlen(text);
    memcpy(r.text, text, r.text_bytes);
    return r;
}

std::string run(bool follow, int expected = 0, const char* color = nullptr, bool terminal = false) {
    fflush(stdout);
    const int saved = dup(STDOUT_FILENO);
    int master = -1;
    FILE* output;
    if (terminal) {
        master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK);
        assert(master >= 0 && !grantpt(master) && !unlockpt(master));
        const int slave = open(ptsname(master), O_RDWR | O_NOCTTY);
        assert(slave >= 0);
        output = fdopen(slave, "w");
    } else
        output = tmpfile();
    assert(saved >= 0 && output);
    assert(dup2(fileno(output), STDOUT_FILENO) == STDOUT_FILENO);
    char name[] = "dmesg", option[] = "-w";
    std::vector<char*> args{name};
    if (follow)
        args.push_back(option);
    if (color)
        args.push_back(const_cast<char*>(color));
    args.push_back(nullptr);
    assert(kernel_log_main(int(args.size()) - 1, args.data()) == expected);
    fflush(stdout);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    std::string text;
    if (terminal) {
        fclose(output);
        char buffer[1024];
        for (ssize_t count; (count = read(master, buffer, sizeof(buffer))) > 0;)
            for (ssize_t i = 0; i < count; ++i)
                if (buffer[i] != '\r') // PTY output processing expands newlines.
                    text += buffer[i];
        close(master);
        return text;
    }
    rewind(output);
    char buffer[1024];
    while (size_t n = fread(buffer, 1, sizeof(buffer), output))
        text.append(buffer, n);
    fclose(output);
    return text;
}
}

extern "C" int tunix_log_open(unsigned flags) {
    opened_flags = flags;
    FILE* stream = tmpfile();
    assert(stream);
    assert(fwrite(source.data(), sizeof(tunix_log_record), source.size(), stream) == source.size());
    rewind(stream);
    int fd = dup(fileno(stream));
    assert(fd >= 0);
    fclose(stream);
    return fd;
}

int main() {
    source.push_back(message("later", 2000000000));
    source.push_back(message("early", 0, TU_LOG_EARLY));
    source.push_back(message("escape\033[2J\n\\", 1000000000, TU_LOG_TIMESTAMP | TU_LOG_TRUNCATED));
    auto loss = message("", 0, TU_LOG_LOSS);
    loss.lost = 7;
    source.push_back(loss);
    const auto human = run(false, 0, "-HP");
    assert(human.find("[0.000000] cpu=0 [info] test: early") != std::string::npos);
    assert(human.find("later") != std::string::npos);
    const auto text = run(false);
    assert(opened_flags == 0);
    assert(text.find("[0.000000] cpu=0 [info] test: early") != std::string::npos);
    assert(text.find("[time unknown]") == std::string::npos);
    assert(text.find("early") < text.find("escape"));
    assert(text.find("escape") < text.find("later"));
    assert(text.find("\\x1b[2J\\n\\\\ [truncated]") != std::string::npos);
    assert(text.find("[lost 7 records") != std::string::npos);
    assert(text.find('\033') == std::string::npos);
    assert(run(true) == text);
    assert(opened_flags == (TU_LOG_FOLLOW | TU_LOG_NONBLOCK));
    const auto colored = run(false, 0, "--color=always");
    assert(colored.find("\033[96m[info]\033[0m") != std::string::npos);
    assert(colored.find("\033[2J") == std::string::npos); // Message escapes stay inert.
    assert(run(false, 0, "--color=never") == text);
    assert(run(false, 0, nullptr, true) == colored); // Real terminal defaults to color.
    assert(run(false, 0, "--color=never", true) == text);
    assert(run(false, 0, "--color=auto") == text); // Redirected output stays plain.
    assert(run(true, 0, "--color=always") == colored);
    const auto saved_source = source;
    source = {message("unqualified runtime clock", 0, 0)};
    assert(run(false).find("[time unknown]") != std::string::npos);
    source.clear();
    for (unsigned level = 0; level < 5; ++level) {
        auto record = message("severity", 0, TU_LOG_EARLY);
        record.level = level;
        source.push_back(record);
    }
    const auto palette = run(false, 0, "--color=always");
    for (const char* tag :
         {"\033[91m[error]\033[0m", "\033[93m[warn]\033[0m", "\033[96m[info]\033[0m",
          "\033[92m[debug]\033[0m", "\033[90m[trace]\033[0m"})
        assert(palette.find(tag) != std::string::npos);
    source = saved_source;

    // The real record command writes and syncs a regular file, refuses existing
    // files (including symlinks), and never overwrites an earlier boot's evidence.
    char path[] = "/tmp/tunix-log-test-XXXXXX";
    const int temporary = mkstemp(path);
    assert(temporary >= 0);
    close(temporary);
    unlink(path);
    char name[] = "dmesg", option[] = "--record";
    char* args[]{name, option, path, nullptr};
    assert(kernel_log_main(3, args) == 0);
    FILE* recorded = fopen(path, "r");
    assert(recorded);
    std::string disk_text;
    char bytes[1024];
    while (size_t size = fread(bytes, 1, sizeof(bytes), recorded))
        disk_text.append(bytes, size);
    fclose(recorded);
    assert(disk_text == text);
    unlink(path);
    char force[] = "--color=always";
    char* colored_record[]{name, option, path, force, nullptr};
    assert(kernel_log_main(4, colored_record) == 0);
    recorded = fopen(path, "r");
    assert(recorded);
    disk_text.clear();
    while (size_t size = fread(bytes, 1, sizeof(bytes), recorded))
        disk_text.append(bytes, size);
    fclose(recorded);
    assert(disk_text == text); // Even forced console color never contaminates recordings.
    assert(kernel_log_main(3, args) == 1);
    unlink(path);
    assert(symlink("/dev/null", path) == 0);
    assert(kernel_log_main(3, args) == 1);
    unlink(path);

    FILE* bounded = tmpfile();
    assert(bounded);
    Entry entry{message("", 1), 0};
    memset(entry.record.text, 0xff, sizeof(entry.record.text));
    entry.record.text_bytes = sizeof(entry.record.text);
    uint64_t watermark = 0;
    unsigned batches = 0;
    while (emit(&entry, 1, watermark, bounded, true, false, nullptr))
        assert(++batches < 4096);
    assert(ftello(bounded) <= 4 * 1024 * 1024);
    fclose(bounded);
    source.clear();
    for (unsigned i = 0; i < 8193; ++i)
        source.push_back(message("sample", 8194 - i));
    auto extra = message("high CPU", 1);
    extra.cpu = 63;
    extra.ring = extra.cpu + 1;
    source.push_back(extra);
    const auto large = run(false);
    assert(large.find("cpu=63 [info] test: high CPU") < large.find("test: sample"));
    source[0].version++;
    run(false, 1);
    puts(
        "kernel log command: timestamps, severity colors, plain recordings, ordering and escaping passed");
}
