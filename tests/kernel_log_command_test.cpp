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

std::string run(bool follow, int expected = 0) {
    fflush(stdout);
    const int saved = dup(STDOUT_FILENO);
    FILE* output = tmpfile();
    assert(saved >= 0 && output);
    assert(dup2(fileno(output), STDOUT_FILENO) == STDOUT_FILENO);
    char name[] = "dmesg", option[] = "-w";
    char* args[]{name, option, nullptr};
    assert(kernel_log_main(follow ? 2 : 1, args) == expected);
    fflush(stdout);
    assert(dup2(saved, STDOUT_FILENO) == STDOUT_FILENO);
    close(saved);
    rewind(output);
    std::string text;
    char buffer[1024];
    while (size_t n = fread(buffer, 1, sizeof(buffer), output))
        text.append(buffer, n);
    fclose(output);
    return text;
}
}

extern "C" int tunix_log_open(unsigned flags) {
    opened_flags = flags;
    int ends[2];
    assert(pipe(ends) == 0);
    // Keep fixtures below pipe capacity: the actual command reads native records
    // through real descriptors, without interposing libc or sanitizer I/O.
    for (const auto& r : source)
        assert(write(ends[1], &r, sizeof(r)) == sizeof(r));
    close(ends[1]);
    return ends[0];
}

int main() {
    source.push_back(message("later", 2000000000));
    source.push_back(message("early", 0, TU_LOG_EARLY));
    source.push_back(message("escape\033[2J\n\\", 1000000000, TU_LOG_TIMESTAMP | TU_LOG_TRUNCATED));
    auto loss = message("", 0, TU_LOG_LOSS);
    loss.lost = 7;
    source.push_back(loss);
    const auto text = run(false);
    assert(opened_flags == 0);
    assert(text.find("early") < text.find("escape"));
    assert(text.find("escape") < text.find("later"));
    assert(text.find("\\x1b[2J\\n\\\\ [truncated]") != std::string::npos);
    assert(text.find("[lost 7 records") != std::string::npos);
    assert(text.find('\033') == std::string::npos);
    assert(run(true) == text);
    assert(opened_flags == (TU_LOG_FOLLOW | TU_LOG_NONBLOCK));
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
    while (emit(&entry, 1, watermark, bounded, true))
        assert(++batches < 4096);
    assert(ftello(bounded) <= 4 * 1024 * 1024);
    fclose(bounded);
    source[0].version++;
    run(false, 1);
    puts("kernel log command: ordering, escaping, loss and invalid records passed");
}
