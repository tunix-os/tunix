// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <cassert>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>
#include <cfenv>
#include <cwchar>
#include <climits>
#include "../userspace/libc/format_internal.h"

namespace {
unsigned comparisons;
unsigned wide_comparisons;

int emit(void* context, const char* text, size_t size) {
    static_cast<std::string*>(context)->append(text, size);
    return 0;
}

std::string native(const char* format, ...) {
    std::string output;
    tunix_format_sink sink{&output, emit, 0, 0};
    va_list args;
    va_start(args, format);
    const int result = __tunix_format(&sink, format, args);
    va_end(args);
    assert(result >= 0 && size_t(result) == output.size());
    return output;
}

int native_wide(std::wstring& output, const wchar_t* format, ...) {
    tunix_wformat_sink sink{&output,
                            [](void* context, const wchar_t* text, size_t size) {
                                static_cast<std::wstring*>(context)->append(text, size);
                                return 0;
                            },
                            [](void*, wchar_t* value, const char* text) {
                                std::mbstate_t state{};
                                const auto bytes = std::mbrtowc(value, text, MB_LEN_MAX, &state);
                                return bytes <= MB_LEN_MAX ? int(bytes) : -1;
                            },
                            nullptr};
    va_list args;
    va_start(args, format);
    const int result = __tunix_wformat(&sink, format, args);
    va_end(args);
    return result;
}

template <class... Args> void wide_compare(const wchar_t* format, Args... args) {
    wchar_t host[1024];
    const int size = std::swprintf(host, sizeof host / sizeof *host, format, args...);
    assert(size >= 0);
    std::wstring output;
    assert(native_wide(output, format, args...) == size);
    assert(output == std::wstring_view(host, size));
    ++wide_comparisons;
}

template <class... Args> void compare(const char* format, Args... args) {
    const int size = std::snprintf(nullptr, 0, format, args...);
    assert(size >= 0);
    std::string host(size_t(size) + 1, '\0');
    std::snprintf(host.data(), host.size(), format, args...);
    host.resize(size_t(size));
    const auto guest = native(format, args...);
    if (host != guest) {
        std::fprintf(stderr, "Mismatch for %s\nhost: %s\nnative: %s\n", format, host.c_str(),
                     guest.c_str());
        std::abort();
    }
    ++comparisons;
}
}

int main() {
    uint64_t state = 0x123456789abcdef;
    for (unsigned i = 0; i < 4000; ++i) {
        state = state * 6364136223846793005ull + 1;
        compare("%+024lld", static_cast<long long>(state));
        compare("%#022llx", static_cast<unsigned long long>(state));
        compare("%.25llu", static_cast<unsigned long long>(state));
        double value;
        std::memcpy(&value, &state, sizeof(value));
        if (((state >> 52) & 2047) == 2047) {
            continue;
        }
        compare("%.17g", value);
        compare("%.9e", value);
        compare("%.6f", value);
        compare("%#.13a", value);
        compare("%.21Lg", static_cast<long double>(value));
        wide_compare(L"\u00e9:%+024lld:%-9.3ls:%#.13a", static_cast<long long>(state),
                     L"\u03bb\u03bc\U0001f642\u03bd", value);
    }
    for (int mode : {FE_TONEAREST, FE_DOWNWARD, FE_UPWARD, FE_TOWARDZERO}) {
        assert(!std::fesetround(mode));
        for (double value : {-2.5, -0.0, 0.125, 1.25, 2.5, 3.5}) {
            compare("%.0f", value);
            compare("%.2f", value);
            compare("%.1e", value);
        }
    }
    assert(!std::fesetround(FE_TONEAREST));
    compare("%2$d:%1$08x", 42, -7);
    compare("%*.*s", -8, 3, "abcdef");
    compare("[%5.2ls][%-3lc][%lc]", L"abc", wint_t(L'X'), wint_t(0));
    wide_compare(L"%%:%2$*1$.*3$ls:%4$-3c:%5$lc", 6, L"\u00e9XY", 2, int('Y'), wint_t(0));
    wide_compare(L"[%3.2s][%-3s]", "abc", "Z");
    std::wstring ignored;
    assert(native_wide(ignored, L"%*s", INT_MIN, "") == -1 && errno == EOVERFLOW);
    assert(native_wide(ignored, L"%0$d", 1) == -1 && errno == EINVAL);
    assert(native_wide(ignored, L"%d %1$d", 1) == -1 && errno == EINVAL);
    std::printf("PASS: %u native formatter/host differential cases\n", comparisons);
    std::printf("PASS: %u wide formatter/host differential cases\n", wide_comparisons);
}
