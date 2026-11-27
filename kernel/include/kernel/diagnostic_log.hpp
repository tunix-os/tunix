#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::diagnostic {

// A bounded plain-text transcript, independent of clocks, allocation and GS.
// Never wait for a writer interrupted by a fatal exception/NMI. Readers also
// try once, and copy small spans so report rendering cannot monopolize capture.
class BootLog {
public:
#if TUNIX_HARDWARE_SURVEY
    // The live survey retains verbose discovery across an entire platform.
    static constexpr size_t capacity = 512 * 1024;
#else
    static constexpr size_t capacity = 64 * 1024;
#endif
    static constexpr size_t max_append = 4096;
    static constexpr size_t max_read = 512;

    struct Window {
        uint64_t begin, end, dropped_spans, limited_spans;
    };
    enum class Result { ok, busy, overwritten };

    void append(const char* text) {
        if (__atomic_exchange_n(&busy_, true, __ATOMIC_ACQUIRE)) {
            __atomic_fetch_add(&dropped_, uint64_t(1), __ATOMIC_RELAXED);
            return;
        }
        if (__atomic_load_n(&sealed_, __ATOMIC_ACQUIRE)) {
            __atomic_store_n(&busy_, false, __ATOMIC_RELEASE);
            return;
        }
        size_t length = 0;
        while (length < max_append && text[length]) {
            data_[end_++ % capacity] = text[length++];
        }
        // Reaching the bound is reported even if the string ends exactly here.
        // Do not read a further byte just to distinguish that special case.
        if (length == max_append)
            ++limited_;
        __atomic_store_n(&busy_, false, __ATOMIC_RELEASE);
    }

    // An existing writer may finish. Later writers cannot change the window.
    // A reader that observes that writer still receives the ordinary busy result.
    void seal() { __atomic_store_n(&sealed_, true, __ATOMIC_RELEASE); }

    bool window(Window& output) {
        if (__atomic_exchange_n(&busy_, true, __ATOMIC_ACQUIRE))
            return false;
        output = {begin(), end_, __atomic_load_n(&dropped_, __ATOMIC_RELAXED), limited_};
        __atomic_store_n(&busy_, false, __ATOMIC_RELEASE);
        return true;
    }

    Result read(uint64_t offset, char* output, size_t limit, size_t& copied) {
        copied = 0;
        if (__atomic_exchange_n(&busy_, true, __ATOMIC_ACQUIRE))
            return Result::busy;
        if (offset < begin() || offset > end_) {
            __atomic_store_n(&busy_, false, __ATOMIC_RELEASE);
            return Result::overwritten;
        }
        if (limit > max_read)
            limit = max_read;
        while (copied < limit && offset < end_)
            output[copied++] = data_[offset++ % capacity];
        __atomic_store_n(&busy_, false, __ATOMIC_RELEASE);
        return Result::ok;
    }

private:
    uint64_t begin() const { return end_ > capacity ? end_ - capacity : 0; }
    char data_[capacity]{};
    uint64_t end_ = 0, dropped_ = 0, limited_ = 0;
    bool busy_ = false, sealed_ = false;
};

} // namespace kernel::diagnostic
