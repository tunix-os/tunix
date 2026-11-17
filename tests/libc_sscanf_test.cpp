#include <cassert>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <initializer_list>
#include <sys/mman.h>

// Host glibc's header redirects sscanf to __isoc99_sscanf. Call the actual
// native symbol explicitly so differential tests exercise both implementations.
extern "C" int native_scan(const char*, const char*, ...) asm("sscanf");

extern "C" int __tunix_scan_stream(void*, int (*)(void*), void (*)(void*, int),
                                    const char*, va_list);
static int stream_scan(FILE* stream, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = __tunix_scan_stream(stream,
        [](void* value) { return fgetc(static_cast<FILE*>(value)); },
        [](void* value, int byte) { assert(ungetc(byte, static_cast<FILE*>(value)) == byte); },
        format, args);
    va_end(args);
    return result;
}

int main() {
    FILE* file = tmpfile();
    assert(file);
    const char data[] = "17 fe 1.25,\0tail";
    assert(fwrite(data, 1, sizeof(data), file) == sizeof(data));
    rewind(file);
    int decimal, scanned_bytes;
    unsigned hexadecimal;
    double fraction;
    assert(stream_scan(file, "%d %x %lf%n", &decimal, &hexadecimal, &fraction, &scanned_bytes) == 3);
    assert(decimal == 17 && hexadecimal == 254 && fraction == 1.25 && scanned_bytes == 10);
    assert(fgetc(file) == ',' && fgetc(file) == 0);
    char remaining[8];
    assert(stream_scan(file, "%4s", remaining) == 1 && !strcmp(remaining, "tail"));
    assert(fgetc(file) == 0 && stream_scan(file, "%d", &decimal) == EOF);
    assert(!fclose(file));
    int integer = 0, consumed = -1;
    unsigned hex = 0;
    char word[8]{};
    assert(native_scan(" -42 / fe / abc!", "%d / %x / %3[a-z]%n", &integer, &hex, word,
                       &consumed) == 3);
    assert(integer == -42 && hex == 254 && !strcmp(word, "abc") && consumed == 15);
    assert(native_scan("", "%d", &integer) == EOF);
    assert(native_scan("x", "%d", &integer) == 0);
    assert(native_scan("x", "x%n", &consumed) == 0 && consumed == 1);
    assert(native_scan("1234", "%2d%n", &integer, &consumed) == 1 && integer == 12 && consumed == 2);
    char* allocated = nullptr;
    assert(native_scan("owned tail", "%ms", &allocated) == 1 && !strcmp(allocated, "owned"));
    free(allocated);
    assert(native_scan("17 23", "%*d%d", &integer) == 1 && integer == 23);
    char bytes[3]{};
    assert(native_scan("abc", "%3c", bytes) == 1 && !memcmp(bytes, "abc", 3));
    assert(native_scan("ab", "%3c", bytes) == 0);

    const char* cases[] = {"", "-", "0", "+12.5x", "1e+", "0x1.8p2!", "nan", "inf", ".3"};
    auto* guard = static_cast<char*>(mmap(nullptr, 8192, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(guard != MAP_FAILED && !mprotect(guard, 4096, PROT_READ | PROT_WRITE));
    for (auto* text : cases) {
        const auto length = strlen(text) + 1;
        char* input = guard + 4096 - length;
        memcpy(input, text, length);
        for (const char* format : {"%lf%n", "%3lf%n", "%1lf%n"}) {
            double a = 0, b = 0;
            int end_a = -1, end_b = -1;
            const int na = native_scan(input, format, &a, &end_a);
            const int nb = std::sscanf(input, format, &b, &end_b);
            assert(na == nb && end_a == end_b);
            assert((a != a && b != b) || !memcmp(&a, &b, sizeof(a)));
        }
    }
    assert(!munmap(guard, 8192));
    puts("PASS: native string scanning widths/scansets/allocation/EOF/guard pages");
}
