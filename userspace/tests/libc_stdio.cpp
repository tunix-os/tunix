// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <stdio_ext.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <poll.h>
#include <unistd.h>
#include <wchar.h>
#include <locale.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool condition, const char* label) {
    if (!condition) {
        const char prefix[] = "libc stdio: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(97);
    }
}

void reap(pid_t child) {
    int status;
    check(waitpid(child, &status, 0) == child && !status, "child status");
}

void wide_streams() {
    const auto utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    const auto plain = newlocale(LC_CTYPE_MASK, "C", nullptr);
    check(utf8 && plain, "wide stream locales");
    const auto previous = uselocale(utf8);
    char formatted[32];
    int count = -1;
    check(snprintf(formatted, sizeof(formatted), "[%5.3ls]%lc%n", L"\u00e9\U0001f642",
                   wint_t(0x1f642), &count) == 11 &&
              count == 11 && !strcmp(formatted, "[   \xc3\xa9]\xf0\x9f\x99\x82"),
          "printf wide arguments count bytes and preserve UTF-8 scalar boundaries");
    check(snprintf(formatted, sizeof(formatted), "%.1ls", L"\u00e9") == 0 && !formatted[0],
          "printf precision excludes an incomplete encoded character");
    wchar_t wide_output[32];
    count = -1;
    check(swprintf(wide_output, 32, L"[%5.2s]%lc:%+d%n", "\xc3\xa9\xf0\x9f\x99\x82X",
                   wint_t(L'\u03bb'), 7, &count) == 11 &&
              count == 11 && !wcscmp(wide_output, L"[   \u00e9\U0001f642]\u03bb:+7"),
          "swprintf counts wide elements for precision, width and %n");
    errno = 0;
    wide_output[3] = L'!';
    check(swprintf(wide_output, 3, L"%ls", L"long") == -1 && errno == EOVERFLOW &&
              wide_output[3] == L'!',
          "swprintf overflow respects buffer boundaries");
    errno = 0;
    check(swprintf(wide_output, 3, L"%1000000000d", 1) == -1 && errno == EOVERFLOW,
          "wide formatting stops when the sink rejects padding");
    errno = 0;
    check(swprintf(wide_output, 32, L"%s", "\xf0\x9f") == -1 && errno == EILSEQ,
          "wide printf rejects incomplete multibyte input");
    errno = 0;
    check(snprintf(formatted, sizeof(formatted), "%lc", wint_t(0xd800)) == -1 && errno == EILSEQ,
          "printf rejects Unicode surrogates");
    char backing[64]{};
    FILE* file = fmemopen(backing, sizeof(backing), "w+");
    check(file && !fwide(file, 0) && fwide(file, 1) > 0 && fwide(file, -1) > 0,
          "wide stream orientation cannot flip");
    uselocale(plain);
    errno = 0;
    check(snprintf(formatted, sizeof(formatted), "%ls", L"\u00e9") == -1 && errno == EILSEQ,
          "printf respects the calling thread's C locale");
    char printed_bytes[32]{};
    FILE* printed = fmemopen(printed_bytes, sizeof(printed_bytes), "w+");
    check(printed != nullptr, "wide printf temporary stream");
    uselocale(utf8);
    check(fwide(printed, 1) > 0, "wide printf freezes the stream locale");
    uselocale(plain);
    check(fwprintf(printed, L"%ls:%02d\n", L"\u03bb", 3) == 5 && !fflush(printed) &&
              !fseek(printed, 0, SEEK_SET) && fgetws(wide_output, 32, printed) &&
              !wcscmp(wide_output, L"\u03bb:03\n") && !fclose(printed),
          "fwprintf batches output in the stream encoding and returns wide counts");
    printed = fmemopen(printed_bytes, sizeof(printed_bytes), "w+");
    check(printed && fwide(printed, -1) < 0 && fwprintf(printed, L"wrong orientation") < 0 &&
              ferror(printed) && !fclose(printed),
          "fwprintf preserves byte orientation");
    check(fputwc(L'\0', file) == 0 && !fputws(L"A\u20ac\U0001f642\n", file) && !fflush(file) &&
              ftello(file) == 10 && !fseeko(file, 0, SEEK_SET),
          "wide output uses the original stream encoding after locale changes");
    check(fgetwc(file) == 0 && getwc(file) == L'A' &&
              ungetwc(L'\U0001f642', file) == L'\U0001f642' && fgetwc(file) == L'\U0001f642',
          "wide stream NUL and full-scalar pushback");
    wchar_t line[8];
    check(fgetws(line, 8, file) == line && !wcscmp(line, L"\u20ac\U0001f642\n") &&
              fgetwc(file) == WEOF && feof(file),
          "UTF-8 line and EOF");
    check(freopen("/bin/init", "r", file) == file && !fwide(file, 0) && fgetc(file) != EOF &&
              fwide(file, 0) < 0 && !fclose(file),
          "freopen resets orientation");

    file = fmemopen(backing, sizeof(backing), "w+");
    check(file && fputwc(L'\u20ac', file) == WEOF && errno == EILSEQ && ferror(file) &&
              !fclose(file),
          "C-locale encoding rejects non-ASCII");

    uselocale(utf8);
    int pipefd[2];
    check(!pipe2(pipefd, O_NONBLOCK), "nonblocking wide stream");
    file = fdopen(pipefd[0], "r");
    check(file && write(pipefd[1], "\xe2\x82", 2) == 2 && fgetwc(file) == WEOF && errno == EAGAIN &&
              ferror(file),
          "wide read observes partial scalar and would block");
    clearerr(file);
    check(write(pipefd[1], "\xac\xef", 2) == 2 && !close(pipefd[1]) && fgetwc(file) == L'\u20ac' &&
              fgetwc(file) == WEOF && errno == EILSEQ && ferror(file) && !fclose(file),
          "wide read resends prefix on retry and rejects a truncated scalar");
    uselocale(previous);
    freelocale(utf8);
    freelocale(plain);
    puts("userspace: wide stdio orientation, UTF-8 and partial input passed");
}

void wide_scanning() {
    const auto utf8 = newlocale(LC_CTYPE_MASK, "C.UTF-8", nullptr);
    const auto plain = newlocale(LC_CTYPE_MASK, "C", nullptr);
    check(utf8 && plain, "wide scanf locales");
    const auto previous = uselocale(utf8);
    wchar_t word[8]{};
    char multibyte[12]{};
    unsigned value = 0;
    int count = -1;
    check(swscanf(L"\u3000fe\u03bb\u03bc!", L"%x%2l[\u03bb-\u03bd]%n", &value, word, &count) == 2 &&
              value == 254 && !wcscmp(word, L"\u03bb\u03bc") && count == 5,
          "swscanf uses wide spaces, ranges and scalar widths");
    check(swscanf(L"\u00e9\U0001f642X", L"%2s%n", multibyte, &count) == 1 &&
              !strcmp(multibyte, "\xc3\xa9\xf0\x9f\x99\x82") && count == 2,
          "swscanf encodes narrow destinations in LC_CTYPE");
    wchar_t* allocated = nullptr;
    check(swscanf(L"\u03bb\u03bc Z", L"%mls", &allocated) == 1 &&
              !wcscmp(allocated, L"\u03bb\u03bc"),
          "wide scanf allocates matching text");
    free(allocated);

    char input[] = "1.25\xf0\x9f\x99\x82 Q";
    FILE* file = fmemopen(input, sizeof(input) - 1, "r");
    check(file && fwide(file, 1) > 0, "wide scanf freezes stream encoding");
    uselocale(plain);
    double fraction = 0;
    check(fwscanf(file, L"%lf%n", &fraction, &count) == 1 && fraction == 1.25 && count == 4 &&
              fgetwc(file) == L'\U0001f642',
          "numeric lookahead restores a complete UTF-8 scalar");
    check(fwscanf(file, L" %lc", word) == 1 && word[0] == L'Q' && !fclose(file),
          "wide scanning reads buffered text under one stream orientation");
    errno = 0;
    check(swscanf(L"\u00e9", L"%s", multibyte) == EOF && errno == EILSEQ,
          "wide scanner reports unrepresentable output in C locale");
    uselocale(utf8);
    char broken[] = "\xf0\x9f";
    file = fmemopen(broken, sizeof(broken) - 1, "r");
    errno = 0;
    check(file && fwscanf(file, L"%ls", word) == EOF && errno == EILSEQ && ferror(file) &&
              !fclose(file),
          "wide scanning reports a malformed byte stream");
    file = fmemopen(input, sizeof(input) - 1, "r");
    check(file && fwide(file, -1) < 0 && fwscanf(file, L"%ls", word) == EOF && ferror(file) &&
              !fclose(file),
          "wide scanning preserves byte orientation");
    uselocale(previous);
    freelocale(utf8);
    freelocale(plain);
    puts("userspace: wide scanf locale, scalar lookahead and allocation passed");
}

void wide_memory_streams() {
    const auto plain = newlocale(LC_CTYPE_MASK, "C", nullptr);
    check(plain != nullptr, "wide memory stream locale");
    const auto previous = uselocale(plain);
    wchar_t* data = nullptr;
    size_t size = 0;
    FILE* file = open_wmemstream(&data, &size);
    check(file && fwide(file, -1) > 0 && fileno(file) == -1 && errno == EBADF,
          "wide memory stream starts wide and has no descriptor");
    check(fputwc(L'\u03bb', file) == L'\u03bb' && fputwc(L'\0', file) == 0 &&
              !fputws(L"\U0001f642", file) && fwprintf(file, L":%02d%ls", 7, L"\u00e9") == 4 &&
              !fflush(file) && size == 7 && ftello(file) == 7 && data[0] == L'\u03bb' &&
              data[1] == 0 && data[2] == L'\U0001f642' && !wcscmp(data + 3, L":07\u00e9"),
          "wide memory output keeps wchar values independent of LC_CTYPE");
    fpos_t checkpoint{};
    check(!fgetpos(file, &checkpoint) && !fseeko(file, 3, SEEK_SET) && fputwc(L'/', file) == L'/' &&
              !fflush(file) && size == 4 && !wcscmp(data + 3, L"/07\u00e9") &&
              !fsetpos(file, &checkpoint) && ftello(file) == 7,
          "wide stream overwrite publishes position and preserves the suffix");
    constexpr off_t gap = 70000;
    check(!fseeko(file, gap, SEEK_END) && ftello(file) == 7 + gap && !fputws(L"", file) &&
              !fflush(file) && size == 7 && data[7] == 0,
          "wide seek and empty write leave the extent unchanged");
    check(fputwc(L'Z', file) == L'Z' && !fflush(nullptr) && size == 8 + gap && data[7] == 0 &&
              data[6 + gap] == 0 && data[7 + gap] == L'Z' && data[size] == 0,
          "wide stream grows on demand with zero-filled gaps and a terminator");
    check(fgetwc(file) == WEOF && ferror(file) && errno == EBADF,
          "wide memory output is write-only");
    clearerr(file);
    check(!fseeko(file, INT64_MAX, SEEK_SET) && fputwc(L'X', file) == WEOF && errno == EOVERFLOW &&
              ftello(file) == INT64_MAX,
          "wide stream rejects allocation-size overflow before touching the buffer");
    clearerr(file);
    check(!fseeko(file, 0, SEEK_END) && ftello(file) == 8 + gap && !fclose(file) &&
              size == 8 + gap && data[7 + gap] == L'Z' && data[size] == 0,
          "closed wide stream transfers its allocation to the caller");
    free(data);
    uselocale(previous);
    freelocale(plain);
    puts("userspace: wide memory stream seek, publication and growth passed");
}

FILE* shared;
uint32_t stop, ready;
int explicit_lock_busy;
uint32_t closing_fork_ready;

void* flush_all(void*) {
    check(!fflush(nullptr), "blocked global flush completed");
    return nullptr;
}

void* try_stream(void* pointer) {
    auto* file = static_cast<FILE*>(pointer);
    explicit_lock_busy = ftrylockfile(file);
    if (!explicit_lock_busy)
        funlockfile(file);
    return nullptr;
}

void* fork_during_close(void*) {
    __atomic_store_n(&closing_fork_ready, 1u, __ATOMIC_RELEASE);
    const auto child = fork();
    check(child >= 0, "concurrent close fork");
    if (!child)
        _exit(0);
    reap(child);
    return nullptr;
}

void* writer(void*) {
    __atomic_add_fetch(&ready, 1u, __ATOMIC_RELEASE);
    do {
        check(fputs("shared stream\n", shared) >= 0, "concurrent output");
    } while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE));
    return nullptr;
}
}

extern "C" void libc_stdio_tests() {
    wide_streams();
    wide_scanning();
    wide_memory_streams();
    char* memory = nullptr;
    size_t memory_size = 0;
    FILE* growing = open_memstream(&memory, &memory_size);
    check(growing && fileno(growing) == -1 && errno == EBADF, "memory stream has no fd");
    check(fputs("abcdef", growing) >= 0 && !fflush(growing) && memory_size == 6 &&
              !strcmp(memory, "abcdef"),
          "publish memory output");
    check(!fseek(growing, 2, SEEK_SET) && fputc('X', growing) == 'X' &&
              !fseek(growing, 0, SEEK_END) && ftell(growing) == 6,
          "memory overwrite retains suffix and length");
    check(!fseek(growing, 8192, SEEK_SET) && fputc('Z', growing) == 'Z' && !fflush(nullptr) &&
              memory_size == 8193 && memory[2] == 'X' && memory[3] == 'd' && memory[8191] == 0 &&
              memory[8192] == 'Z' && memory[8193] == 0,
          "grow memory with zero-filled hole and terminator");
    check(fread(&memory_size, 1, 1, growing) == 0 && ferror(growing) && errno == EBADF,
          "memory output stream rejects reads");
    clearerr(growing);
    check(fseek(growing, -1, SEEK_SET) == -1 && errno == EINVAL && ftell(growing) == 8193 &&
              !fclose(growing),
          "invalid memory seek is unchanged");
    check(memory_size == 8193 && memory[8192] == 'Z', "caller owns closed memory stream");
    free(memory);
    char fixed[] = {'A', 0, 'B', 'C'};
    FILE* bounded = fmemopen(fixed, sizeof(fixed), "r+");
    check(bounded && fgetc(bounded) == 'A' && fgetc(bounded) == 0 && ungetc('X', bounded) == 'X' &&
              ftell(bounded) == 1 && !fseek(bounded, 0, SEEK_CUR) && fgetc(bounded) == 0,
          "fixed memory reads embedded NUL and reconciles pushback");
    check(!fseek(bounded, 1, SEEK_SET) && fputs("xy", bounded) >= 0 && !fflush(bounded) &&
              fixed[0] == 'A' && fixed[1] == 'x' && fixed[2] == 'y' && !fixed[3] &&
              fseek(bounded, 5, SEEK_SET) == -1 && errno == EINVAL && !fclose(bounded),
          "fixed memory borrows caller storage and enforces bounds");
    char small[4]{};
    bounded = fmemopen(small, sizeof(small), "w");
    check(bounded && fwrite("longer", 1, 6, bounded) == 4 && ferror(bounded) && errno == ENOSPC &&
              !fclose(bounded) && !strcmp(small, "lon"),
          "fixed memory overflow and final NUL");
    bounded = fmemopen(nullptr, 16, "w+");
    check(bounded && fputs("owned", bounded) >= 0 && !fseek(bounded, 0, SEEK_SET) &&
              fgetc(bounded) == 'o' && !fclose(bounded),
          "internally allocated memory stream");
    int scan_pipe[2];
    check(!pipe(scan_pipe), "scan pipe");
    check(write(scan_pipe[1], "17 fe 1.25!", 11) == 11 && !close(scan_pipe[1]), "scan input");
    FILE* scanner = fdopen(scan_pipe[0], "r");
    int decimal = 0, count = 0;
    unsigned hexadecimal = 0;
    double fraction = 0;
    check(scanner &&
              fscanf(scanner, "%d %x %lf%n", &decimal, &hexadecimal, &fraction, &count) == 3 &&
              decimal == 17 && hexadecimal == 254 && fraction == 1.25 && count == 10 &&
              fgetc(scanner) == '!' && fscanf(scanner, "%d", &decimal) == EOF && feof(scanner) &&
              !fclose(scanner),
          "shared parser scans a pipe without losing lookahead");
    check(!popen("true", "r+") && errno == EINVAL && !popen("true", "xe") && errno == EINVAL,
          "popen rejects unsupported modes before creating a child");
    FILE* ordinary = fopen("/dev/null", "r");
    check(ordinary && pclose(ordinary) == -1 && errno == EINVAL && !fclose(ordinary),
          "pclose rejects an ordinary stream without consuming it");
    FILE* file = fopen("/bin/init", "rb");
    check(file && fileno(file) >= 0, "embedded file");
    unsigned char magic[4];
    check(fread(magic, 2, 2, file) == 2 && !memcmp(magic, "\177ELF", 4), "binary elements");
    check(ftell(file) == 4, "logical read position");
    check(ungetc('X', file) == 'X' && ftell(file) == 3, "pushback position");
    check(ungetc('Y', file) == 'Y' && ftell(file) == 2 && fgetc(file) == 'Y',
          "nested lookahead preserves the earlier byte and stream offset");
    check(fgetc(file) == 'X' && ftell(file) == 4, "pushback byte");
    check(!fseek(file, -4, SEEK_CUR) && fgetc(file) == 0x7f, "relative buffered seek");
    check(!fflush(file) && lseek(fileno(file), 0, SEEK_CUR) == 1, "synchronize input offset");
    check(!fseek(file, 0, SEEK_END) && fgetc(file) == EOF && feof(file), "EOF state");
    check(ungetc('Z', file) == 'Z' && !feof(file) && fgetc(file) == 'Z', "pushback clears EOF");
    rewind(file);
    check(!feof(file) && !ferror(file) && ftello(file) == 0, "rewind");
    check(!fclose(file), "close embedded file");

    file = fopen("/bin/init", "rb");
    check(file && getc(file) == 0x7f && __freadahead(file), "opaque input observation");
    check(__freading(file) && __freadable(file) && !__fwritable(file), "stream access modes");
    check(freopen("/dev/null", "rb", file) == file && getc(file) == EOF,
          "freopen preserves FILE identity and discards old input");
    __fseterr(file);
    check(ferror(file), "opaque error publication");
    clearerr(file);
    check(!ferror(file) && !feof(file) && !fclose(file), "clear reopened stream");

    int descriptors[2];
    check(!pipe(descriptors), "explicit stream pipe");
    file = fdopen(descriptors[1], "w");
    check(file, "explicit stream");
    flockfile(file);
    flockfile(file);
    check(!ftrylockfile(file), "recursive trylock");
    funlockfile(file);
    pthread_t contender;
    check(!pthread_create(&contender, nullptr, try_stream, file) &&
              !pthread_join(contender, nullptr) && explicit_lock_busy,
          "stream exclusion across threads");
    check(fputs("abc", file) >= 0 && __fpending(file) == 3, "recursive ordinary I/O");
    const auto locked_child = fork();
    check(locked_child >= 0, "explicit stream fork");
    if (!locked_child) {
        funlockfile(file);
        funlockfile(file);
        check(!fclose(file), "child explicit stream depth repair");
        _exit(0);
    }
    reap(locked_child);
    funlockfile(file);
    funlockfile(file);
    __fpurge(file);
    check(!__fpending(file) && !fclose(file), "purge discards unflushed parent data");
    char explicit_bytes[8];
    check(read(descriptors[0], explicit_bytes, sizeof(explicit_bytes)) == 3 &&
              !memcmp(explicit_bytes, "abc", 3),
          "child buffer flushed exactly once");
    close(descriptors[0]);

    check(!pipe(descriptors), "retiring locked stream pipe");
    file = fdopen(descriptors[1], "w");
    check(file, "retiring locked stream");
    flockfile(file);
    flockfile(file);
    check(fputs("close", file) >= 0, "retiring stream buffer");
    check(!pthread_create(&contender, nullptr, fork_during_close, nullptr),
          "fork waiting on explicit ownership");
    while (!__atomic_load_n(&closing_fork_ready, __ATOMIC_ACQUIRE))
        sched_yield();
    usleep(10000);
    auto* unrelated = fopen("/dev/null", "w");
    check(unrelated && !fclose(unrelated), "unrelated open while fork waits for stream");
    check(!fclose(file), "close retires explicit nesting before registry withdrawal");
    check(!pthread_join(contender, nullptr), "fork completes after close");
    check(read(descriptors[0], explicit_bytes, sizeof(explicit_bytes)) == 5 &&
              !memcmp(explicit_bytes, "close", 5),
          "retiring output flushed once");
    close(descriptors[0]);

    check(!pipe(descriptors), "line pipe");
    check(fdopen(descriptors[0], "w") == nullptr && errno == EINVAL, "fdopen mode mismatch");
    check(fcntl(descriptors[0], F_GETFD) >= 0, "failed fdopen retains descriptor");
    FILE* input = fdopen(descriptors[0], "r");
    FILE* output = fdopen(descriptors[1], "we");
    check(input && output && fcntl(fileno(output), F_GETFD) == FD_CLOEXEC, "fdopen ownership");
    char buffer[32];
    check(!setvbuf(output, buffer, _IOLBF, sizeof(buffer)), "line buffering");
    check(fputs("first", output) >= 0, "partial line output");
    pollfd pending{descriptors[0], POLLIN, 0};
    check(poll(&pending, 1, 0) == 0, "partial line stays buffered");
    check(fputs("\nsecond\nlast", output) >= 0, "line output");
    check(poll(&pending, 1, 0) == 1 && (pending.revents & POLLIN), "newline flushes");
    check(!fclose(output), "flush on close");
    char line[16];
    check(fgets(line, sizeof(line), input) && !strcmp(line, "first\n"), "fgets newline");
    char* dynamic = nullptr;
    size_t capacity = 0;
    check(getline(&dynamic, &capacity, input) == 7 && !strcmp(dynamic, "second\n"), "getline");
    check(getdelim(&dynamic, &capacity, 't', input) == 4 && !strcmp(dynamic, "last"), "getdelim");
    check(getline(&dynamic, &capacity, input) == -1 && feof(input) && !ferror(input), "line EOF");
    check(!fread(line, 0, 100, input) && feof(input), "zero-size input");
    clearerr(input);
    check(!feof(input) && !ferror(input), "clearerr");
    free(dynamic);
    check(!fclose(input), "close pipe input");

    char binary[]{'a', 0, 'b', char(0xff), 'c'};
    input = fmemopen(binary, sizeof(binary), "r");
    dynamic = nullptr;
    capacity = 0;
    check(input && ungetc('z', input) == 'z' && getdelim(&dynamic, &capacity, 255, input) == 5 &&
              !memcmp(dynamic, "za\0b\xff", 5) && dynamic[5] == 0,
          "span read preserves pushback, NUL and high-byte delimiter");
    check(getline(&dynamic, &capacity, input) == 1 && !strcmp(dynamic, "c"),
          "unterminated final memory stream line");
    free(dynamic);
    check(!fclose(input), "close binary input");

    check(!pipe(descriptors), "prompt pipe");
    output = fdopen(descriptors[1], "w");
    check(output && !setvbuf(output, nullptr, _IOLBF, 0), "prompt line buffering");
    check(fputs("prompt", output) >= 0, "buffer prompt");
    FILE* terminal = fopen("/dev/tty0", "r");
    check(terminal && fgets(line, 1, terminal) == line && line[0] == 0, "terminal read path");
    pending = {descriptors[0], POLLIN, 0};
    check(poll(&pending, 1, 0) == 1 && read(descriptors[0], line, sizeof(line)) == 6 &&
              !memcmp(line, "prompt", 6),
          "terminal access flushes line output");
    check(!fclose(terminal) && !fclose(output), "close prompt streams");
    close(descriptors[0]);

    check(!pipe(descriptors), "fork buffer pipe");
    output = fdopen(descriptors[1], "w");
    check(output && fputs("copy", output) >= 0, "pending fork output");
    const auto buffered_child = fork();
    check(buffered_child >= 0, "buffer fork");
    if (!buffered_child) {
        close(descriptors[0]);
        check(!fclose(output), "child inherited buffer");
        _exit(0);
    }
    reap(buffered_child);
    check(!fclose(output), "parent inherited buffer");
    check(read(descriptors[0], line, sizeof(line)) == 8 && !memcmp(line, "copycopy", 8),
          "fork preserves independent pending buffers");
    close(descriptors[0]);

    check(!pipe(descriptors), "exit pipe");
    const auto child = fork();
    check(child >= 0, "exit fork");
    if (!child) {
        close(descriptors[0]);
        FILE* stream = fdopen(descriptors[1], "w");
        check(stream && fputs("exit flush", stream) >= 0, "buffer before exit");
        exit(0);
    }
    close(descriptors[1]);
    check(read(descriptors[0], line, sizeof(line)) == 10 && !memcmp(line, "exit flush", 10),
          "exit flushes registered stream");
    close(descriptors[0]);
    reap(child);

    check(!pipe(descriptors), "nonblocking pipe");
    check(!fcntl(descriptors[1], F_SETFL, O_NONBLOCK), "nonblocking writer");
    unsigned char bytes[4096];
    memset(bytes, 'q', sizeof(bytes));
    size_t queued = 0;
    for (;;) {
        const auto count = write(descriptors[1], bytes, sizeof(bytes));
        if (count < 0) {
            check(errno == EAGAIN, "fill nonblocking pipe");
            break;
        }
        check(count > 0, "pipe progress");
        queued += size_t(count);
    }
    output = fdopen(descriptors[1], "w");
    check(output && fwrite("retry", 1, 5, output) == 5, "buffer pending suffix");
    check(fflush(output) == EOF && ferror(output) && errno == EAGAIN, "flush error");
    clearerr(output);
    check(!fcntl(descriptors[1], F_SETFL, 0), "restore blocking output");
    check(!pthread_create(&contender, nullptr, flush_all, nullptr), "start global pipe flush");
    // Observe the walker holding this full pipe before trying the registry.
    // Only this thread can drain the pipe and let the walk advance.
    while (!ftrylockfile(output)) {
        funlockfile(output);
        sched_yield();
    }
    unrelated = fopen("/dev/null", "w");
    check(unrelated && !fclose(unrelated), "unrelated stream open during blocked global flush");
    while (queued) {
        const auto count =
            read(descriptors[0], bytes, queued < sizeof(bytes) ? queued : sizeof(bytes));
        check(count > 0, "drain full pipe");
        queued -= size_t(count);
    }
    check(!pthread_join(contender, nullptr) && !ferror(output), "retry buffered suffix");
    check(read(descriptors[0], line, sizeof(line)) == 5 && !memcmp(line, "retry", 5),
          "retry bytes preserved");
    check(!fclose(output), "close retry stream");
    close(descriptors[0]);

    // A large fully buffered call writes from caller storage, including its
    // unaligned tail. On EAGAIN retain only the failed buffer for retry.
    check(!pipe(descriptors) && !fcntl(descriptors[1], F_SETFL, O_NONBLOCK), "bulk stream pipe");
    output = fdopen(descriptors[1], "w");
    char tiny[7];
    check(output && !setvbuf(output, tiny, _IOFBF, sizeof(tiny)) &&
              fwrite("bulk-tail", 1, 9, output) == 9 && read(descriptors[0], line, 9) == 9 &&
              !memcmp(line, "bulk-tail", 9),
          "bulk output writes the trailing bytes once");
    queued = 0;
    for (;;) {
        const auto n = write(descriptors[1], bytes, sizeof(bytes));
        if (n < 0)
            break;
        check(n > 0, "bulk pipe fill progress");
        queued += size_t(n);
    }
    check(errno == EAGAIN && fwrite("retry-bulk", 1, 10, output) == 0 && ferror(output) &&
              errno == EAGAIN,
          "bulk output handles failed flush");
    while (queued) {
        const auto n = read(descriptors[0], bytes, queued < sizeof(bytes) ? queued : sizeof(bytes));
        check(n > 0, "bulk pipe drain progress");
        queued -= size_t(n);
    }
    clearerr(output);
    check(!fflush(output) && read(descriptors[0], line, 7) == 7 && !memcmp(line, "retry-b", 7),
          "bulk output retry retains exactly the failed buffer");
    check(!fclose(output) && !close(descriptors[0]), "close bulk stream");
    check(fopen("/bin/init", "w") == nullptr && errno == EROFS, "immutable truncation");
    check(fopen("/dev/null", "wx") == nullptr && errno == EEXIST, "exclusive existing node");
    check(fopen("/no-such-file", "w") == nullptr && errno == EROFS, "immutable creation");
    shared = fopen("/dev/null", "w");
    check(shared, "shared stream");
    pthread_t threads[4];
    for (auto& thread : threads) {
        check(!pthread_create(&thread, nullptr, writer, nullptr), "writer thread");
    }
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != 4) {
        sched_yield();
    }
    for (unsigned i = 0; i < 4; ++i) {
        const auto forked = fork();
        check(forked >= 0, "fork under stdio contention");
        if (!forked) {
            check(fputs("child", shared) >= 0 && !fclose(shared), "child stream recovery");
            _exit(0);
        }
        reap(forked);
    }
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    for (auto thread : threads) {
        check(!pthread_join(thread, nullptr), "writer join");
    }
    check(!fclose(shared), "close shared stream");
    const char marker[] = "userspace: libc stdio/fork passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
