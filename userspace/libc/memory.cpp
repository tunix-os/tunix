// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stddef.h>
#include <stdint.h>
#include <immintrin.h>
#include <tunix/cpu_features.h>

namespace {
using Byte = unsigned char;
#define AVX2 __attribute__((target("avx2,bmi")))

void* copy_scalar(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    for (size_t i = 0; i < n; ++i)
        d[i] = s[i];
    return out;
}

void* move_scalar(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    if (uintptr_t(d) <= uintptr_t(s) || uintptr_t(d) - uintptr_t(s) >= n)
        return copy_scalar(out, in, n);
    while (n) {
        --n;
        d[n] = s[n];
    }
    return out;
}

void* fill_scalar(void* out, int c, size_t n) {
    auto* d = static_cast<Byte*>(out);
    for (size_t i = 0; i < n; ++i)
        d[i] = c;
    return out;
}

AVX2 void* copy_avx2(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    while (n >= 32) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s)));
        d += 32;
        s += 32;
        n -= 32;
    }
    copy_scalar(d, s, n);
    return out;
}

AVX2 void* move_avx2(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    if (uintptr_t(d) <= uintptr_t(s) || uintptr_t(d) - uintptr_t(s) >= n)
        return copy_avx2(out, in, n);
    while (n >= 32) {
        n -= 32;
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d + n),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + n)));
    }
    while (n) {
        --n;
        d[n] = s[n];
    }
    return out;
}

AVX2 void* fill_avx2(void* out, int c, size_t n) {
    auto* d = static_cast<Byte*>(out);
    const auto value = _mm256_set1_epi8(c);
    while (n >= 32) {
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(d), value);
        d += 32;
        n -= 32;
    }
    fill_scalar(d, c, n);
    return out;
}

// Candidate paths are kept separate so qualification can compare the exact
// production code. REP is useful only where measurements justify its setup cost.
[[maybe_unused]] void* copy_rep(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    asm volatile("rep movsb" : "+D"(d), "+S"(s), "+c"(n) : : "memory");
    return out;
}

#define AVX512 __attribute__((target("avx512f,avx512bw,avx512vl,bmi")))

[[maybe_unused]] AVX512 void* copy_avx512(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    if (n < 256)
        return copy_avx2(out, in, n);
    while (n >= 64) {
        _mm512_storeu_si512(d, _mm512_loadu_si512(s));
        d += 64;
        s += 64;
        n -= 64;
    }
    copy_avx2(d, s, n);
    return out;
}

[[maybe_unused]] AVX512 void* move_avx512(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    if (uintptr_t(d) <= uintptr_t(s) || uintptr_t(d) - uintptr_t(s) >= n)
        return copy_avx512(out, in, n);
    if (n < 256)
        return move_avx2(out, in, n);
    while (n >= 64) {
        n -= 64;
        _mm512_storeu_si512(d + n, _mm512_loadu_si512(s + n));
    }
    move_avx2(d, s, n);
    return out;
}

[[maybe_unused]] AVX512 void* fill_avx512(void* out, int c, size_t n) {
    auto* d = static_cast<Byte*>(out);
    if (n < 256)
        return fill_avx2(out, c, n);
    const auto value = _mm512_set1_epi8(c);
    while (n >= 64) {
        _mm512_storeu_si512(d, value);
        d += 64;
        n -= 64;
    }
    fill_avx2(d, c, n);
    return out;
}

#ifdef TUNIX_MEMORY_TEST
// Benchmark-only candidate: streaming stores evict less destination data but
// their completion fence and write-combining cost can hurt reused small buffers.
AVX2 void* copy_streaming(void* out, const void* in, size_t n) {
    auto* d = static_cast<Byte*>(out);
    auto* s = static_cast<const Byte*>(in);
    while (n && (uintptr_t(d) & 31)) {
        *d++ = *s++;
        --n;
    }
    while (n >= 32) {
        _mm256_stream_si256(reinterpret_cast<__m256i*>(d),
                            _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s)));
        d += 32;
        s += 32;
        n -= 32;
    }
    _mm_sfence();
    copy_scalar(d, s, n);
    return out;
}
#endif

void* copy_fast_short(void* out, const void* in, size_t n) {
    return n < 32 ? copy_rep(out, in, n) : copy_avx2(out, in, n);
}

void* copy_wide_fast_short(void* out, const void* in, size_t n) {
    return n < 32 ? copy_rep(out, in, n) : copy_avx512(out, in, n);
}

int compare_scalar(const void* left, const void* right, size_t n) {
    auto* a = static_cast<const Byte*>(left);
    auto* b = static_cast<const Byte*>(right);
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i])
            return int(a[i]) - int(b[i]);
    return 0;
}

AVX2 int compare_avx2(const void* left, const void* right, size_t n) {
    auto* a = static_cast<const Byte*>(left);
    auto* b = static_cast<const Byte*>(right);
    while (n >= 32) {
        const unsigned different = ~unsigned(_mm256_movemask_epi8(
            _mm256_cmpeq_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i*>(a)),
                              _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b)))));
        if (different) {
            const auto i = __builtin_ctz(different);
            return int(a[i]) - int(b[i]);
        }
        a += 32;
        b += 32;
        n -= 32;
    }
    return compare_scalar(a, b, n);
}

void* find_scalar(const void* input, int c, size_t n) {
    auto* s = static_cast<const Byte*>(input);
    for (size_t i = 0; i < n; ++i)
        if (s[i] == Byte(c))
            return const_cast<Byte*>(s + i);
    return nullptr;
}

AVX2 void* find_avx2(const void* input, int c, size_t n) {
    auto* s = static_cast<const Byte*>(input);
    const auto value = _mm256_set1_epi8(c);
    while (n >= 32) {
        // memchr may stop before n bytes; libc callers also use it for NUL
        // search. Do not fetch a later page before checking earlier bytes.
        if ((uintptr_t(s) & 4095) > 4064) {
            if (*s == Byte(c))
                return const_cast<Byte*>(s);
            ++s;
            --n;
            continue;
        }
        const unsigned match = _mm256_movemask_epi8(
            _mm256_cmpeq_epi8(value, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s))));
        if (match)
            return const_cast<Byte*>(s + __builtin_ctz(match));
        s += 32;
        n -= 32;
    }
    return find_scalar(s, c, n);
}

size_t length_scalar(const char* s, size_t n) {
    size_t i = 0;
    while (i < n && s[i])
        ++i;
    return i;
}

AVX2 size_t length_avx2(const char* s, size_t n) {
    size_t i = 0;
    while (i < n) {
        // Unknown string extent: never let a vector access cross a page.
        if (n - i >= 32 && (uintptr_t(s + i) & 4095) <= 4096 - 32) {
            const unsigned zero = _mm256_movemask_epi8(
                _mm256_cmpeq_epi8(_mm256_setzero_si256(),
                                  _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + i))));
            if (zero)
                return i + __builtin_ctz(zero);
            i += 32;
        } else if (!s[i])
            return i;
        else
            ++i;
    }
    return i;
}

size_t strlen_scalar(const char* s) {
    return length_scalar(s, SIZE_MAX);
}

AVX2 size_t strlen_avx2(const char* s) {
    return length_avx2(s, SIZE_MAX);
}

int string_scalar(const char* a, const char* b, size_t n) {
    for (size_t i = 0; i < n; ++i)
        if (a[i] != b[i] || !a[i])
            return int(Byte(a[i])) - int(Byte(b[i]));
    return 0;
}

AVX2 int string_avx2(const char* a, const char* b, size_t n) {
    while (n) {
        if (n >= 32 && (uintptr_t(a) & 4095) <= 4064 && (uintptr_t(b) & 4095) <= 4064) {
            const auto av = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(a));
            const auto bv = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(b));
            const unsigned stop =
                ~unsigned(_mm256_movemask_epi8(_mm256_cmpeq_epi8(av, bv))) |
                unsigned(_mm256_movemask_epi8(_mm256_cmpeq_epi8(av, _mm256_setzero_si256())));
            if (stop) {
                const auto i = __builtin_ctz(stop);
                return int(Byte(a[i])) - int(Byte(b[i]));
            }
            a += 32;
            b += 32;
            n -= 32;
        } else {
            if (*a != *b || !*a)
                return int(Byte(*a)) - int(Byte(*b));
            ++a;
            ++b;
            --n;
        }
    }
    return 0;
}

int strcmp_scalar(const char* a, const char* b) {
    return string_scalar(a, b, SIZE_MAX);
}

AVX2 int strcmp_avx2(const char* a, const char* b) {
    return string_avx2(a, b, SIZE_MAX);
}

char* strchr_scalar(const char* s, int c) {
    for (;;) {
        if (Byte(*s) == Byte(c))
            return const_cast<char*>(s);
        if (!*s)
            return nullptr;
        ++s;
    }
}

AVX2 char* strchr_avx2(const char* s, int c) {
    for (;;) {
        if ((uintptr_t(s) & 4095) <= 4064) {
            const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s));
            const unsigned stops =
                _mm256_movemask_epi8(_mm256_or_si256(_mm256_cmpeq_epi8(v, _mm256_set1_epi8(c)),
                                                     _mm256_cmpeq_epi8(v, _mm256_setzero_si256())));
            if (stops) {
                const auto i = __builtin_ctz(stops);
                return Byte(s[i]) == Byte(c) ? const_cast<char*>(s + i) : nullptr;
            }
            s += 32;
        } else {
            if (Byte(*s) == Byte(c))
                return const_cast<char*>(s);
            if (!*s)
                return nullptr;
            ++s;
        }
    }
}

char* strrchr_scalar(const char* s, int c) {
    const char* last = nullptr;
    do {
        if (Byte(*s) == Byte(c))
            last = s;
    } while (*s++);
    return const_cast<char*>(last);
}

AVX2 char* strrchr_avx2(const char* s, int c) {
    size_t n = strlen_avx2(s) + 1;
    const auto v = _mm256_set1_epi8(c);
    while (n >= 32) {
        n -= 32;
        const unsigned matches = _mm256_movemask_epi8(
            _mm256_cmpeq_epi8(v, _mm256_loadu_si256(reinterpret_cast<const __m256i*>(s + n))));
        if (matches)
            return const_cast<char*>(s + n + 31 - __builtin_clz(matches));
    }
    while (n) {
        --n;
        if (Byte(s[n]) == Byte(c))
            return const_cast<char*>(s + n);
    }
    return nullptr;
}
}

#ifndef TUNIX_MEMORY_TEST
#define DISPATCH(name, scalar, vector, result, arguments)                                          \
    extern "C" auto resolve_##name() -> decltype(&scalar) {                                        \
        return (__tunix_cpu_features & TU_CPU_AVX2) ? vector : scalar;                             \
    }                                                                                              \
    extern "C" result name arguments __attribute__((ifunc("resolve_" #name)));

extern "C" auto resolve_memcpy() -> decltype(&copy_scalar) {
    if (!(__tunix_cpu_features & TU_CPU_AVX2))
        return copy_scalar;
    if (__tunix_cpu_features & TU_CPU_AVX512)
        return (__tunix_cpu_features & TU_CPU_FSRM) ? copy_wide_fast_short : copy_avx512;
    return (__tunix_cpu_features & TU_CPU_FSRM) ? copy_fast_short : copy_avx2;
}

extern "C" void* memcpy(void*, const void*, size_t) __attribute__((ifunc("resolve_memcpy")));

// Keep this wrapper in the native primitive object: a hosted LTO caller may
// lower memcpy + end-pointer arithmetic to mempcpy, including inside libc IR.
// Reuse memcpy's optional-ISA policy without risking self-recursive lowering.
extern "C" void* mempcpy(void* destination, const void* source, size_t count) {
    if (!count)
        return destination;
    memcpy(destination, source, count);
    return static_cast<Byte*>(destination) + count;
}

extern "C" auto resolve_memmove() -> decltype(&move_scalar) {
    return (__tunix_cpu_features & TU_CPU_AVX512) ? move_avx512
           : (__tunix_cpu_features & TU_CPU_AVX2) ? move_avx2
                                                  : move_scalar;
}

extern "C" void* memmove(void*, const void*, size_t) __attribute__((ifunc("resolve_memmove")));

extern "C" auto resolve_memset() -> decltype(&fill_scalar) {
    return (__tunix_cpu_features & TU_CPU_AVX512) ? fill_avx512
           : (__tunix_cpu_features & TU_CPU_AVX2) ? fill_avx2
                                                  : fill_scalar;
}

extern "C" void* memset(void*, int, size_t) __attribute__((ifunc("resolve_memset")));
DISPATCH(memcmp, compare_scalar, compare_avx2, int, (const void*, const void*, size_t))
DISPATCH(memchr, find_scalar, find_avx2, void*, (const void*, int, size_t))
DISPATCH(strlen, strlen_scalar, strlen_avx2, size_t, (const char*))
DISPATCH(strnlen, length_scalar, length_avx2, size_t, (const char*, size_t))
DISPATCH(strcmp, strcmp_scalar, strcmp_avx2, int, (const char*, const char*))
DISPATCH(strncmp, string_scalar, string_avx2, int, (const char*, const char*, size_t))
DISPATCH(strchr, strchr_scalar, strchr_avx2, char*, (const char*, int))
DISPATCH(strrchr, strrchr_scalar, strrchr_avx2, char*, (const char*, int))

#endif
