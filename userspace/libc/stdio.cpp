// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <stdio_ext.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "wait_internal.hpp"
#include "format_internal.h"
#include "scan_internal.h"
#include "thread_internal.hpp"
#include "service_dispatch.hpp"
#include "wide_internal.hpp"
#include "wide_encode.h"

namespace {
// A TLS address identifies the logical caller without a clock/TID syscall and
// stays stable through migration. Fork retains the caller's TLS address.
thread_local char stream_owner;

/** Recursive FILE ownership over the existing qualified native wait helper.
 * Only the owner accesses depth. Foreign callers observe owner atomically, then
 * acquire gate before accessing stream state; no TID/clock syscall is needed. */
struct StreamLock {
    tunix::sync::Lock gate{}; ///< Outer exclusion and contended wait predicate.
    uintptr_t owner = 0;      ///< TLS token, not CPU placement or a kernel authority handle.
    unsigned depth = 0;       ///< Owner-only nesting, including internal stdio calls.

    bool owned() const {
        return __atomic_load_n(&owner, __ATOMIC_RELAXED) == uintptr_t(&stream_owner);
    }

    void lock() {
        if (!owned()) {
            gate.lock();
            __atomic_store_n(&owner, uintptr_t(&stream_owner), __ATOMIC_RELAXED);
        }
        if (depth == ~0u)
            __builtin_trap();
        ++depth;
    }

    bool try_lock() {
        if (!owned()) {
            uint32_t expected = 0;
            if (!__atomic_compare_exchange_n(&gate.state, &expected, 1u, false, __ATOMIC_ACQUIRE,
                                             __ATOMIC_RELAXED))
                return false;
            __atomic_store_n(&owner, uintptr_t(&stream_owner), __ATOMIC_RELAXED);
        }
        if (depth == ~0u)
            __builtin_trap();
        ++depth;
        return true;
    }

    void unlock() {
        if (!owned() || !depth)
            __builtin_trap();
        if (!--depth) {
            __atomic_store_n(&owner, uintptr_t(0), __ATOMIC_RELAXED);
            gate.unlock();
        }
    }

    void retire() {
        // fclose consumes the FILE, including explicit caller nesting. Drop
        // all nesting at withdrawal so a pinned walker can observe retirement.
        if (!owned() || !depth)
            __builtin_trap();
        depth = 1;
        unlock();
    }

    void fork_child() {
        // Discard only prefork's acquisition. Explicit caller nesting survives;
        // inherited waiter counts belong to threads absent from the child.
        if (!owned() || !depth)
            __builtin_trap();
        if (!--depth)
            __atomic_store_n(&owner, uintptr_t(0), __ATOMIC_RELAXED);
        __atomic_store_n(&gate.state, depth ? 1u : 0u, __ATOMIC_RELEASE);
    }
};
}

/** Private growable stream state; the published allocation belongs to the
 * caller after fclose. Ordinary descriptors pay only one null pointer. */
struct MemoryStream {
    char** output;
    size_t* size;
    char* data;
    size_t allocated, length, offset;
    bool owns_data = false, append = false;
    wchar_t** wide_output = nullptr;

    bool grows() const {
        return output || wide_output;
    }

    size_t unit() const {
        return wide_output ? sizeof(wchar_t) : 1;
    }
};

struct tunix_file {
    StreamLock lock;
    FILE* next;
    unsigned pins; // Registry walkers keep a closed node linked until they advance.
    bool retired;
    int fd;
    pid_t pipe_child; ///< 0: ordinary stream; -1: preparing popen; positive: child PID.
    bool readable, writable, permanent;
    bool eof, error, used;
    int8_t orientation;       ///< Negative is byte, positive is wide.
    bool wide_utf8;           ///< LC_CTYPE fixed when wide I/O starts.
    int buffering, direction; // 0: neutral, 1: reading, 2: writing.
    unsigned char pushed[8];  ///< LIFO lookahead, including unbuffered and memory streams.
    unsigned pushed_count;
    unsigned char* buffer;
    size_t capacity, position, end;
    bool terminal;
    MemoryStream* memory; ///< Non-null for memory-backed streams; no kernel FD.
};

namespace {
unsigned char input_buffer[BUFSIZ], output_buffer[BUFSIZ], error_buffer[1];

constexpr FILE permanent_stream(FILE* next, int fd, bool readable, bool writable, int buffering,
                                unsigned char* buffer, size_t capacity) {
    FILE result{};
    result.next = next;
    result.fd = fd;
    result.readable = readable;
    result.writable = writable;
    result.permanent = true;
    result.buffering = buffering;
    result.buffer = buffer;
    result.capacity = capacity;
    return result;
}

constinit FILE error_stream = permanent_stream(nullptr, 2, false, true, _IONBF, error_buffer, 1);
constinit FILE output_stream =
    permanent_stream(&error_stream, 1, false, true, _IOLBF, output_buffer, BUFSIZ);
constinit FILE input_stream =
    permanent_stream(&output_stream, 0, true, false, _IOFBF, input_buffer, BUFSIZ);
FILE* streams = &input_stream;
tunix::sync::Lock stream_list;

struct Guard {
    FILE* file;

    explicit Guard(FILE* value) : file(value) {
        file->lock.lock();
    }

    ~Guard() {
        file->lock.unlock();
    }
};

ssize_t stream_read(int fd, void* bytes, size_t count) {
    // A direct stream can park inside libc. Keep the same cancellation
    // policy as the raw read until this refill leaves the FILE transaction.
    tunix::thread::DeferCancellation defer;
    const auto result = __tunix_service_read(fd, bytes, count, TU_READ);
    if (result >= 0)
        return result;
    errno = int(-result);
    return -1;
}

ssize_t stream_write(int fd, const void* bytes, size_t count) {
    const auto result = __tunix_service_write(fd, bytes, count, TU_WRITE);
    if (result >= 0)
        return result;
    errno = int(-result);
    return -1;
}

int fail(FILE* file, int error) {
    file->error = true;
    errno = error;
    return EOF;
}

// Retain an unwritten suffix after short writes or EAGAIN/EINTR. Clearerr and
// fflush can retry it without duplicating bytes already accepted by the kernel.
int flush_output(FILE* file) {
    if (auto* memory = file->memory) {
        if (memory->grows()) {
            if (memory->wide_output)
                *memory->wide_output = reinterpret_cast<wchar_t*>(memory->data);
            else
                *memory->output = memory->data;
            *memory->size = memory->offset < memory->length ? memory->offset : memory->length;
        } else if (file->direction == 2 && memory->allocated) {
            const size_t at =
                memory->offset < memory->allocated ? memory->offset : memory->allocated - 1;
            memory->data[at] = 0;
        }
        return 0;
    }
    if (file->direction != 2) {
        return 0;
    }
    size_t done = 0;
    while (done < file->end) {
        const auto count = stream_write(file->fd, file->buffer + done, file->end - done);
        if (count <= 0) {
            if (!count) {
                errno = EIO;
            }
            file->error = true;
            file->end -= done;
            memmove(file->buffer, file->buffer + done, file->end);
            return EOF;
        }
        done += size_t(count);
    }
    file->end = 0;
    return 0;
}

// The list is newest first. A pinned cursor stays linked even after fclose,
// so advancing under the registry lock skips concurrent opens and tolerates
// removal of any later stream. No allocation is needed for a flush.
struct Cursor {
    FILE* file;
    Cursor* previous;
};

thread_local Cursor* local_cursors;

void reclaim_stream(FILE* file) {
    FILE** link = &streams;
    while (*link != file)
        link = &(*link)->next;
    *link = file->next;
    if (file->memory && file->memory->owns_data)
        free(file->memory->data);
    free(file->memory);
    free(file);
}

// Caller holds stream_list. The cursor itself lives on its owner's stack.
void move_cursor(Cursor& cursor, FILE* next) {
    if (next)
        ++next->pins;
    auto* old = cursor.file;
    cursor.file = next;
    if (old && !--old->pins && !old->permanent && old->retired)
        reclaim_stream(old);
}

int flush_streams(FILE* input) {
    int result = 0;
    stream_list.lock();
    Cursor cursor{nullptr, local_cursors};
    local_cursors = &cursor;
    move_cursor(cursor, streams);
    while (auto* file = cursor.file) {
        stream_list.unlock();
        if (file != input && __atomic_load_n(&file->writable, __ATOMIC_RELAXED)) {
            Guard guard(file);
            if (!file->retired && file->writable &&
                (input ? file->fd >= 0 && file->buffering == _IOLBF
                       : file->fd >= 0 || file->memory) &&
                flush_output(file))
                result = EOF;
        }
        stream_list.lock();
        move_cursor(cursor, file->next);
    }
    local_cursors = cursor.previous;
    stream_list.unlock();
    return result;
}

void flush_prompts(FILE* input) {
    if (!input->terminal || input->lock.owned())
        return;
    const int saved = errno;
    flush_streams(input);
    errno = saved;
}

size_t unread(FILE* file) {
    return file->end - file->position + file->pushed_count;
}

int synchronize(FILE* file) {
    if (auto* memory = file->memory) {
        if (file->pushed_count) {
            memory->offset -=
                memory->offset < file->pushed_count ? memory->offset : file->pushed_count;
            file->pushed_count = 0;
        }
        return flush_output(file);
    }
    if (flush_output(file)) {
        return EOF;
    }
    if (file->direction == 1 && unread(file)) {
        if (lseek(file->fd, -off_t(unread(file)), SEEK_CUR) < 0) {
            file->error = true;
            return EOF;
        }
    }
    file->direction = 0;
    file->position = file->end = 0;
    file->pushed_count = 0;
    return 0;
}

bool orient(FILE* file, int8_t mode) {
    if (!file->orientation && mode) {
        file->orientation = mode;
        if (mode > 0)
            file->wide_utf8 = MB_CUR_MAX == 4;
    }
    return file->orientation == mode;
}

int prepare_read(FILE* file, int8_t mode = -1) {
    if (!orient(file, mode))
        return fail(file, EINVAL);
    file->used = true;
    if (!file->readable || (file->fd < 0 && !file->memory)) {
        return fail(file, EBADF);
    }
    if (file->direction == 2) {
        if (flush_output(file)) {
            return EOF;
        }
        file->position = file->end = 0;
    }
    file->direction = 1;
    return 0;
}

int read_character(FILE* file, int8_t mode = -1) {
    if (prepare_read(file, mode)) {
        return EOF;
    }
    if (file->pushed_count)
        return file->pushed[--file->pushed_count];
    if (auto* memory = file->memory) {
        if (memory->offset >= memory->length) {
            file->eof = true;
            return EOF;
        }
        return static_cast<unsigned char>(memory->data[memory->offset++]);
    }
    if (file->position != file->end) {
        return file->buffer[file->position++];
    }
    if (file->eof) {
        return EOF;
    }
    const auto count =
        stream_read(file->fd, file->buffer, file->buffering == _IONBF ? 1 : file->capacity);
    if (count <= 0) {
        file->error |= count < 0;
        file->eof |= !count;
        return EOF;
    }
    file->position = 1;
    file->end = size_t(count);
    return file->buffer[0];
}

wint_t read_wide_character(FILE* file, bool* failed = nullptr) {
    mbstate_t conversion{};
    unsigned char partial[4];
    unsigned buffered = 0;
    for (;;) {
        const auto byte = read_character(file, 1);
        if (byte == EOF) {
            const bool incomplete = buffered && file->eof;
            if (failed)
                *failed = incomplete || !file->eof;
            if (incomplete) {
                fail(file, EILSEQ);
            } else {
                // A retry after an I/O error must decode the same prefix.
                while (buffered)
                    file->pushed[file->pushed_count++] = partial[--buffered];
            }
            return WEOF;
        }
        if (!buffered && byte < 0x80)
            return wint_t(byte);
        partial[buffered++] = static_cast<unsigned char>(byte);
        const auto character = static_cast<char>(byte);
        wchar_t result;
        const auto consumed =
            tunix::wide::decode(&result, &character, 1, conversion, file->wide_utf8);
        if (consumed == size_t(-2))
            continue;
        if (consumed == size_t(-1)) {
            file->error = true;
            if (failed)
                *failed = true;
            return WEOF;
        }
        return result;
    }
}

wint_t push_wide_character(FILE* file, wint_t value) {
    char encoded[4];
    auto bytes = tunix::wide::encode(encoded, value, file->wide_utf8);
    if (bytes == size_t(-1) || bytes > sizeof(file->pushed) - file->pushed_count)
        return WEOF;
    while (bytes)
        file->pushed[file->pushed_count++] = static_cast<unsigned char>(encoded[--bytes]);
    file->eof = false;
    return value;
}

// Copy from the current read buffer, stopping immediately after delimiter.
// Refill, pushback and direction changes retain read_character's semantics.
size_t read_span(FILE* file, char* out, size_t limit, unsigned char delimiter) {
    if (!orient(file, -1)) {
        fail(file, EINVAL);
        return 0;
    }
    if (file->direction != 1 || file->pushed_count ||
        (!file->memory && file->position == file->end)) {
        const int c = read_character(file);
        if (c == EOF)
            return 0;
        *out = char(c);
        return 1;
    }
    auto* memory = file->memory;
    if (memory && memory->offset >= memory->length) {
        file->eof = true;
        return 0;
    }
    const void* data = memory ? static_cast<void*>(memory->data + memory->offset)
                              : static_cast<void*>(file->buffer + file->position);
    size_t size = memory ? memory->length - memory->offset : file->end - file->position;
    if (size > limit)
        size = limit;
    if (auto* hit = static_cast<const char*>(memchr(data, delimiter, size)))
        size = size_t(hit - static_cast<const char*>(data)) + 1;
    memcpy(out, data, size);
    if (memory)
        memory->offset += size;
    else
        file->position += size;
    return size;
}

// Capacity, length and position count elements. Convert to bytes only after
// checking that the full allocation and its trailing element are representable.
size_t write_memory(FILE* file, const void* source, size_t size) {
    auto& memory = *file->memory;
    if (!size || (file->direction == 1 && synchronize(file)))
        return 0;
    if (memory.append)
        memory.offset = memory.length;
    if (!memory.grows() &&
        (memory.offset > memory.allocated || size > memory.allocated - memory.offset)) {
        size = memory.offset < memory.allocated ? memory.allocated - memory.offset : 0;
        fail(file, ENOSPC);
        if (!size)
            return 0;
    }

    const size_t unit = memory.unit();
    const size_t limit = SIZE_MAX / unit < size_t(INT64_MAX) ? SIZE_MAX / unit : INT64_MAX;
    size_t end;
    if (__builtin_add_overflow(memory.offset, size, &end) || end >= limit) {
        fail(file, EOVERFLOW);
        return 0;
    }
    if (memory.grows() && end + 1 > memory.allocated) {
        size_t capacity = memory.allocated <= limit / 2 ? 2 * memory.allocated : limit;
        if (capacity < end + 1)
            capacity = end + 1;
        auto* data = static_cast<char*>(realloc(memory.data, capacity * unit));
        if (!data) {
            file->error = true;
            return 0;
        }
        memory.data = data;
        memory.allocated = capacity;
    }
    if (memory.offset > memory.length)
        memset(memory.data + memory.length * unit, 0, (memory.offset - memory.length) * unit);
    memcpy(memory.data + memory.offset * unit, source, size * unit);
    memory.offset = end;
    if (end > memory.length) {
        memory.length = end;
        if (memory.grows())
            memset(memory.data + end * unit, 0, unit);
    }
    file->direction = 2;
    file->used = true;
    return size;
}

bool wide_memory(const FILE* file) {
    return file->memory && file->memory->wide_output;
}

size_t write_bytes(FILE* file, const unsigned char* source, size_t size, int8_t mode = -1) {
    if (!orient(file, mode)) {
        fail(file, EINVAL);
        return 0;
    }
    file->used = true;
    if (!file->writable || (file->fd < 0 && !file->memory)) {
        fail(file, EBADF);
        return 0;
    }
    if (file->memory)
        return write_memory(file, source, size);
    if (file->direction == 1 && synchronize(file)) {
        return 0;
    }
    file->direction = 2;
    size_t done = 0;
    while (done < size) {
        if (file->buffering == _IONBF) {
            const auto count = stream_write(file->fd, source + done, size - done);
            if (count <= 0) {
                file->error = true;
                if (!count) {
                    errno = EIO;
                }
                break;
            }
            done += size_t(count);
            continue;
        }
        // A request large enough to fill an empty buffer can go directly to
        // the descriptor. Submit its tail in the same write; callers flushing
        // each variable-size record would otherwise issue a second syscall.
        if (file->buffering == _IOFBF && !file->end && file->capacity &&
            size - done >= file->capacity) {
            const size_t bulk = size - done;
            size_t emitted = 0;
            while (emitted < bulk) {
                const auto n = stream_write(file->fd, source + done + emitted, bulk - emitted);
                if (n <= 0) {
                    file->error = true;
                    if (!n)
                        errno = EIO;
                    // Preserve at most the partial block a buffered flush
                    // would have retained. Never read beyond caller storage.
                    const auto remaining = bulk - emitted;
                    file->end = file->capacity - emitted % file->capacity;
                    if (file->end > remaining)
                        file->end = remaining;
                    memcpy(file->buffer, source + done + emitted, file->end);
                    return done + emitted;
                }
                emitted += size_t(n);
            }
            done += emitted;
            continue;
        }
        if (file->end == file->capacity && flush_output(file)) {
            break;
        }
        size_t count = file->capacity - file->end;
        if (count > size - done) {
            count = size - done;
        }
        const bool newline = file->buffering == _IOLBF && memchr(source + done, '\n', count);
        const size_t buffered = file->end;
        memcpy(file->buffer + file->end, source + done, count);
        file->end += count;
        done += count;
        if ((newline || file->end == file->capacity) && flush_output(file)) {
            const size_t flushed = buffered + count - file->end;
            // Count only bytes from this call actually emitted before failure.
            return done - count + (flushed > buffered ? flushed - buffered : 0);
        }
    }
    return done;
}

struct StreamFormat {
    FILE* file;
    unsigned char buffer[256];
    size_t used;
    int8_t mode = -1;
    bool input_utf8 = false;
};

int flush_format(StreamFormat& output) {
    const size_t count = output.used;
    output.used = 0;
    return write_bytes(output.file, output.buffer, count, output.mode) == count ? 0 : -1;
}

int format_write(void* context, const char* bytes, size_t count) {
    auto& output = *static_cast<StreamFormat*>(context);
    if (output.file->buffering != _IONBF) {
        return write_bytes(output.file, reinterpret_cast<const unsigned char*>(bytes), count,
                           output.mode) == count
                   ? 0
                   : -1;
    }
    // Keep unbuffered stream semantics across calls while coalescing fragments
    // within this locked operation, especially short diagnostic records.
    if (count > sizeof(output.buffer) - output.used && flush_format(output)) {
        return -1;
    }
    if (count > sizeof(output.buffer)) {
        return write_bytes(output.file, reinterpret_cast<const unsigned char*>(bytes), count,
                           output.mode) == count
                   ? 0
                   : -1;
    }
    memcpy(output.buffer + output.used, bytes, count);
    output.used += count;
    return 0;
}

int wide_format_write(void* context, const wchar_t* text, size_t count) {
    auto& output = *static_cast<StreamFormat*>(context);
    if (wide_memory(output.file))
        return write_memory(output.file, text, count) == count ? 0 : -1;
    char buffer[256];
    size_t used = 0;
    for (size_t i = 0; i < count; ++i) {
        if (used + 4 > sizeof(buffer)) {
            if (format_write(context, buffer, used))
                return -1;
            used = 0;
        }
        const auto bytes =
            tunix_encode_scalar(buffer + used, unsigned(text[i]), output.file->wide_utf8);
        if (bytes < 0) {
            if (used && format_write(context, buffer, used))
                return -1;
            output.file->error = true;
            return -1;
        }
        used += bytes;
    }
    return used ? format_write(context, buffer, used) : 0;
}

struct Mode {
    int flags;
    bool read, write, append, cloexec;
};

bool parse_mode(const char* text, Mode& mode) {
    if (!text || !*text || (*text != 'r' && *text != 'w' && *text != 'a')) {
        errno = EINVAL;
        return false;
    }
    const char first = *text++;
    mode = {first == 'r' ? O_RDONLY : O_WRONLY, first == 'r', first != 'r', first == 'a', false};
    if (first != 'r') {
        mode.flags |= O_CREAT | (first == 'w' ? O_TRUNC : O_APPEND);
    }
    for (; *text; ++text) {
        switch (*text) {
        case '+':
            mode.read = mode.write = true;
            mode.flags = (mode.flags & ~O_ACCMODE) | O_RDWR;
            break;
        case 'b':
            break;
        case 'e':
            mode.cloexec = true;
            mode.flags |= O_CLOEXEC;
            break;
        case 'x':
            mode.flags |= O_EXCL;
            break;
        default:
            errno = EINVAL;
            return false;
        }
    }
    return true;
}
}

extern "C" {
FILE* stdin = &input_stream;
FILE* stdout = &output_stream;
FILE* stderr = &error_stream;

int vfscanf(FILE* file, const char* format, va_list args) {
    flush_prompts(file);
    Guard guard(file);
    if (!orient(file, -1))
        return fail(file, EINVAL);
    return __tunix_scan_stream(
        file, [](void* context) { return read_character(static_cast<FILE*>(context)); },
        [](void* context, int value) {
            auto* input = static_cast<FILE*>(context);
            // The scanner returns a byte it just consumed, leaving a slot free.
            input->pushed[input->pushed_count++] = static_cast<unsigned char>(value);
            input->eof = false;
        },
        format, args);
}

int fscanf(FILE* file, const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vfscanf(file, format, args);
    va_end(args);
    return result;
}

int vscanf(const char* format, va_list args) {
    return vfscanf(stdin, format, args);
}

int scanf(const char* format, ...) {
    va_list args;
    va_start(args, format);
    int result = vfscanf(stdin, format, args);
    va_end(args);
    return result;
}

int vfwscanf(FILE* file, const wchar_t* format, va_list args) {
    flush_prompts(file);
    Guard guard(file);
    if (prepare_read(file, 1))
        return EOF;
    return __tunix_scan_wstream(
        file,
        [](void* context) {
            bool failed = false;
            const auto value = read_wide_character(static_cast<FILE*>(context), &failed);
            return value != WEOF ? int(value) : failed ? -2 : -1;
        },
        [](void* context, int value) {
            // Reading this scalar freed enough space to put its encoding back.
            push_wide_character(static_cast<FILE*>(context), wint_t(value));
        },
        format, MB_CUR_MAX > 1, args);
}

int fwscanf(FILE* file, const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = vfwscanf(file, format, args);
    va_end(args);
    return result;
}

int vwscanf(const wchar_t* format, va_list args) {
    return vfwscanf(stdin, format, args);
}

int wscanf(const wchar_t* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = vfwscanf(stdin, format, args);
    va_end(args);
    return result;
}

int vfprintf(FILE* file, const char* text, va_list args) {
    const int saved = errno;
    Guard guard(file);
    if (!orient(file, -1))
        return fail(file, EINVAL);
    if (!file->writable || (file->fd < 0 && !file->memory)) {
        fail(file, EBADF);
        return -1;
    }
    errno = saved; // Internal lock waits must not change the value used by %m.
    StreamFormat output{file, {}, 0};
    tunix_format_sink sink{&output, format_write, 0, MB_CUR_MAX > 1};
    const int result = __tunix_format(&sink, text, args);
    return output.used && flush_format(output) ? -1 : result;
}

int vfwprintf(FILE* file, const wchar_t* text, va_list args) {
    const int saved = errno;
    Guard guard(file);
    if (!orient(file, 1))
        return fail(file, EINVAL);
    if (!file->writable || (file->fd < 0 && !file->memory))
        return fail(file, EBADF);
    errno = saved;
    StreamFormat output{file, {}, 0, 1, MB_CUR_MAX > 1};
    tunix_wformat_sink sink{&output, wide_format_write,
                            [](void* context, wchar_t* value, const char* input) {
                                return tunix::wide::format_decode(
                                    value, input, static_cast<StreamFormat*>(context)->input_utf8);
                            },
                            wide_memory(file) ? nullptr : format_write};
    const int result = __tunix_wformat(&sink, text, args);
    if (result < 0 && errno == EILSEQ)
        file->error = true;
    return output.used && flush_format(output) ? -1 : result;
}

FILE* fdopen(int fd, const char* text) {
    Mode mode;
    if (!parse_mode(text, mode)) {
        return nullptr;
    }
    const int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return nullptr;
    }
    if ((mode.read && (flags & O_ACCMODE) == O_WRONLY) ||
        (mode.write && (flags & O_ACCMODE) == O_RDONLY)) {
        errno = EINVAL;
        return nullptr;
    }
    auto* file = static_cast<FILE*>(calloc(1, sizeof(FILE) + BUFSIZ));
    if (!file) {
        return nullptr;
    }
    if ((mode.append && !(flags & O_APPEND) && fcntl(fd, F_SETFL, flags | O_APPEND) < 0) ||
        (mode.cloexec && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)) {
        const int error = errno;
        free(file);
        errno = error;
        return nullptr;
    }
    file->fd = fd;
    file->readable = mode.read;
    file->writable = mode.write;
    file->pushed_count = 0;
    file->buffer = reinterpret_cast<unsigned char*>(file + 1);
    file->capacity = BUFSIZ;
    const int saved = errno;
    file->terminal = isatty(fd);
    file->buffering = file->terminal ? _IOLBF : _IOFBF;
    errno = saved;
    stream_list.lock();
    file->next = streams;
    streams = file;
    stream_list.unlock();
    return file;
}

static FILE* open_memory_output(char** output, wchar_t** wide_output, size_t* length) {
    if ((!output && !wide_output) || !length) {
        errno = EINVAL;
        return nullptr;
    }
    auto* file = static_cast<FILE*>(calloc(1, sizeof(FILE)));
    auto* memory = static_cast<MemoryStream*>(calloc(1, sizeof(MemoryStream)));
    char* data = static_cast<char*>(calloc(1, wide_output ? sizeof(wchar_t) : 1));
    if (!file || !memory || !data) {
        free(file);
        free(memory);
        free(data);
        return nullptr;
    }
    *memory = {output, length, data, 1, 0, 0};
    memory->wide_output = wide_output;
    file->memory = memory;
    file->fd = -1;
    file->writable = true;
    file->orientation = wide_output ? 1 : -1;
    file->buffering = _IOFBF;
    flush_output(file);
    stream_list.lock();
    file->next = streams;
    streams = file;
    stream_list.unlock();
    return file;
}

FILE* open_memstream(char** output, size_t* length) {
    return open_memory_output(output, nullptr, length);
}

FILE* open_wmemstream(wchar_t** output, size_t* length) {
    return open_memory_output(nullptr, output, length);
}

FILE* fmemopen(void* buffer, size_t size, const char* text) {
    Mode mode;
    if (!parse_mode(text, mode))
        return nullptr;
    if (mode.cloexec || (mode.flags & O_EXCL)) {
        errno = EINVAL;
        return nullptr;
    }
    auto* file = static_cast<FILE*>(calloc(1, sizeof(FILE) + BUFSIZ));
    auto* memory = static_cast<MemoryStream*>(calloc(1, sizeof(MemoryStream)));
    auto* data =
        buffer ? static_cast<char*>(buffer) : static_cast<char*>(calloc(1, size ? size : 1));
    if (!file || !memory || !data) {
        free(file);
        free(memory);
        if (!buffer)
            free(data);
        return nullptr;
    }
    size_t length = *text == 'r' ? size : *text == 'a' ? strnlen(data, size) : 0;
    *memory = {nullptr, nullptr,    data, size, length, mode.append ? length : 0,
               !buffer, mode.append};
    file->memory = memory;
    file->fd = -1;
    file->readable = mode.read;
    file->writable = mode.write;
    file->pushed_count = 0;
    file->buffer = reinterpret_cast<unsigned char*>(file + 1);
    file->capacity = BUFSIZ;
    file->buffering = _IOFBF;
    if (*text == 'w' && size)
        data[0] = 0;
    stream_list.lock();
    file->next = streams;
    streams = file;
    stream_list.unlock();
    return file;
}

FILE* fopen(const char* path, const char* text) {
    tunix::thread::DeferCancellation defer;
    Mode mode;
    if (!parse_mode(text, mode)) {
        return nullptr;
    }
    int fd = open(path, mode.flags, 0666);
    if (fd < 0) {
        return nullptr;
    }
    FILE* file = fdopen(fd, text);
    if (!file) {
        const int error = errno;
        close(fd);
        errno = error;
    }
    return file;
}

/** Create an anonymous read/write scratch stream. The exclusive name is removed
 * before publication; fclose/exit releases the last reference and its storage. */
FILE* tmpfile(void) {
    tunix::thread::DeferCancellation defer;
    char name[] = "/tmp/tunix-stream-XXXXXX";
    const int fd = mkstemp(name);
    if (fd < 0)
        return nullptr;
    if (unlink(name)) {
        const int error = errno;
        close(fd);
        errno = error;
        return nullptr;
    }
    FILE* file = fdopen(fd, "w+");
    if (!file) {
        const int error = errno;
        close(fd);
        errno = error;
    }
    return file;
}

FILE* freopen(const char* path, const char* text, FILE* file) {
    tunix::thread::DeferCancellation defer;
    Mode mode;
    const bool valid = parse_mode(text, mode);
    Guard guard(file);
    // POSIX reopening closes the old association even when the new open fails.
    flush_output(file);
    if (file->memory && file->memory->owns_data)
        free(file->memory->data);
    free(file->memory);
    file->memory = nullptr;
    if (file->fd >= 0)
        close(file->fd);
    file->fd = -1;
    file->direction = 0;
    file->position = file->end = 0;
    file->pushed_count = 0;
    file->eof = file->error = false;
    if (!valid || !path) {
        errno = EINVAL;
        return nullptr;
    }
    const int fd = open(path, mode.flags, 0666);
    if (fd < 0)
        return nullptr;
    file->fd = fd;
    file->readable = mode.read;
    __atomic_store_n(&file->writable, mode.write, __ATOMIC_RELAXED);
    if (file->permanent)
        file->retired = false;
    file->used = false;
    file->orientation = 0;
    const int saved = errno;
    file->terminal = isatty(fd);
    errno = saved;
    return file;
}

char* ctermid(char* buffer) {
    static thread_local char path[L_ctermid];
    return strcpy(buffer ? buffer : path, "/dev/tty");
}

int fflush(FILE* file) {
    if (file) {
        Guard guard(file);
        return synchronize(file);
    }
    return flush_streams(nullptr);
}

int fclose(FILE* file) {
    tunix::thread::DeferCancellation defer;
    file->lock.lock();
    const int result = flush_output(file);
    const bool close_failed = !file->memory && close(file->fd);
    file->fd = -1;
    file->position = file->end = 0;
    stream_list.lock();
    file->retired = true;
    file->lock.retire();
    if (!file->permanent && !file->pins)
        reclaim_stream(file);
    stream_list.unlock();
    return close_failed ? EOF : result;
}

FILE* popen(const char* command, const char* mode) {
    tunix::thread::DeferCancellation defer;
    if (!command || !mode || (mode[0] != 'r' && mode[0] != 'w') ||
        (mode[1] && (mode[1] != 'e' || mode[2]))) {
        errno = EINVAL;
        return nullptr;
    }
    const bool reading = mode[0] == 'r';
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC))
        return nullptr;
    const int parent = pipefd[reading ? 0 : 1], child_end = pipefd[reading ? 1 : 0];
    FILE* file = fdopen(parent, reading ? "r" : "w");
    if (!file) {
        const int error = errno;
        close(parent);
        close(child_end);
        errno = error;
        return nullptr;
    }
    int error = 0;
    {
        Guard guard(file);
        // Register before dropping CLOEXEC. Concurrent popen forks then see
        // either a guarded pipe stream or an unpublished CLOEXEC descriptor.
        file->pipe_child = -1;
        if (!mode[1] && fcntl(parent, F_SETFD, 0) < 0)
            error = errno;
    }
    extern pid_t __tunix_fork_pipe();
    const auto child = error ? -1 : __tunix_fork_pipe();
    if (!child) {
        // The stdio fork hook already closed every previous/pending parent
        // stream, including this one. Do not close that numeric FD again: a
        // child atfork callback could have reused it for a different file.
        const int target = reading ? STDOUT_FILENO : STDIN_FILENO;
        if (child_end == target) {
            if (fcntl(target, F_SETFD, 0) < 0)
                _exit(127);
        } else {
            if (dup2(child_end, target) < 0)
                _exit(127);
            close(child_end);
        }
        char* const arguments[] = {const_cast<char*>("sh"), const_cast<char*>("-c"),
                                   const_cast<char*>(command), nullptr};
        execve("/bin/sh", arguments, environ);
        _exit(127);
    }
    if (child < 0 && !error)
        error = errno;
    close(child_end);
    if (child < 0) {
        fclose(file);
        errno = error;
        return nullptr;
    }
    {
        Guard guard(file);
        file->pipe_child = child;
    }
    return file;
}

int pclose(FILE* file) {
    tunix::thread::DeferCancellation defer;
    pid_t child;
    {
        Guard guard(file);
        child = file->pipe_child;
        if (child <= 0) {
            errno = EINVAL;
            return -1;
        }
    }
    const int closed = fclose(file), close_error = errno;
    int status;
    // No stream, registry or allocator lock survives the close or child wait.
    while (waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return -1;
    if (closed) {
        errno = close_error;
        return -1;
    }
    return status;
}

size_t fwrite(const void* source, size_t size, size_t count, FILE* file) {
    if (!size || !count) {
        return 0;
    }
    Guard guard(file);
    size_t bytes;
    if (__builtin_mul_overflow(size, count, &bytes)) {
        fail(file, EOVERFLOW);
        return 0;
    }
    return write_bytes(file, static_cast<const unsigned char*>(source), bytes) / size;
}

size_t fread(void* destination, size_t size, size_t count, FILE* file) {
    if (!size || !count) {
        return 0;
    }
    flush_prompts(file);
    Guard guard(file);
    size_t bytes;
    if (__builtin_mul_overflow(size, count, &bytes)) {
        fail(file, EOVERFLOW);
        return 0;
    }
    auto* output = static_cast<unsigned char*>(destination);
    size_t done = 0;
    while (done < bytes) {
        if (prepare_read(file)) {
            break;
        }
        if (!file->pushed_count && file->position < file->end) {
            size_t available = file->end - file->position;
            if (available > bytes - done) {
                available = bytes - done;
            }
            memcpy(output + done, file->buffer + file->position, available);
            file->position += available;
            done += available;
        } else {
            int c = read_character(file);
            if (c == EOF) {
                break;
            }
            output[done++] = c;
        }
    }
    return done / size;
}

int fgetc(FILE* file) {
    flush_prompts(file);
    Guard guard(file);
    return read_character(file);
}

int getc(FILE* file) {
    return fgetc(file);
}

int getchar() {
    return fgetc(stdin);
}

int fwide(FILE* file, int mode) {
    Guard guard(file);
    if (mode)
        orient(file, mode > 0 ? 1 : -1);
    return file->orientation;
}

wint_t fgetwc(FILE* file) {
    flush_prompts(file);
    Guard guard(file);
    return read_wide_character(file);
}

wint_t getwc(FILE* file) {
    return fgetwc(file);
}

wint_t getwchar() {
    return fgetwc(stdin);
}

wint_t fputwc(wchar_t value, FILE* file) {
    Guard guard(file);
    if (!orient(file, 1)) {
        fail(file, EINVAL);
        return WEOF;
    }
    if (wide_memory(file))
        return write_memory(file, &value, 1) == 1 ? wint_t(value) : WEOF;
    char encoded[4];
    const auto bytes = tunix::wide::encode(encoded, unsigned(value), file->wide_utf8);
    if (bytes == size_t(-1)) {
        file->error = true;
        return WEOF;
    }
    return write_bytes(file, reinterpret_cast<unsigned char*>(encoded), bytes, 1) == bytes
               ? wint_t(value)
               : WEOF;
}

wint_t putwc(wchar_t value, FILE* file) {
    return fputwc(value, file);
}

wint_t putwchar(wchar_t value) {
    return fputwc(value, stdout);
}

wchar_t* fgetws(wchar_t* output, int count, FILE* file) {
    flush_prompts(file);
    Guard guard(file);
    if (count <= 0) {
        fail(file, EINVAL);
        return nullptr;
    }
    if (prepare_read(file, 1))
        return nullptr;
    int written = 0;
    while (written < count - 1) {
        bool failed = false;
        const auto value = read_wide_character(file, &failed);
        if (value == WEOF) {
            if (failed || !written)
                return nullptr;
            break;
        }
        output[written++] = wchar_t(value);
        if (value == L'\n')
            break;
    }
    output[written] = L'\0';
    return output;
}

int fputws(const wchar_t* text, FILE* file) {
    Guard guard(file);
    if (!orient(file, 1))
        return fail(file, EINVAL);
    if (!file->writable || (file->fd < 0 && !file->memory))
        return fail(file, EBADF);
    if (wide_memory(file)) {
        const auto length = wcslen(text);
        return write_memory(file, text, length) == length ? 0 : EOF;
    }
    char buffer[BUFSIZ];
    size_t used = 0;
    while (*text) {
        if (used + 4 > sizeof(buffer)) {
            if (write_bytes(file, reinterpret_cast<unsigned char*>(buffer), used, 1) != used)
                return EOF;
            used = 0;
        }
        const auto bytes = tunix::wide::encode(buffer + used, unsigned(*text++), file->wide_utf8);
        if (bytes == size_t(-1)) {
            file->error = true;
            return EOF;
        }
        used += bytes;
    }
    return write_bytes(file, reinterpret_cast<unsigned char*>(buffer), used, 1) == used ? 0 : EOF;
}

wint_t ungetwc(wint_t value, FILE* file) {
    if (value == WEOF)
        return WEOF;
    Guard guard(file);
    if (prepare_read(file, 1))
        return WEOF;
    return push_wide_character(file, value);
}

int fputc(int c, FILE* file) {
    const unsigned char byte = c;
    return fwrite(&byte, 1, 1, file) == 1 ? byte : EOF;
}

int putc(int c, FILE* file) {
    return fputc(c, file);
}

int putchar(int c) {
    return fputc(c, stdout);
}

int fputs(const char* text, FILE* file) {
    const size_t length = strlen(text);
    return fwrite(text, 1, length, file) == length ? 0 : EOF;
}

int puts(const char* text) {
    Guard guard(stdout);
    const size_t length = strlen(text);
    return write_bytes(stdout, reinterpret_cast<const unsigned char*>(text), length) == length &&
                   write_bytes(stdout, reinterpret_cast<const unsigned char*>("\n"), 1) == 1
               ? 0
               : EOF;
}

char* fgets(char* output, int size, FILE* file) {
    if (size <= 0) {
        return nullptr;
    }
    flush_prompts(file);
    Guard guard(file);
    int n = 0;
    while (n < size - 1) {
        const auto count = read_span(file, output + n, size - 1 - n, '\n');
        if (!count) {
            if (!n || file->error)
                return nullptr;
            break;
        }
        n += int(count);
        if (output[n - 1] == '\n') {
            break;
        }
    }
    output[n] = 0;
    return output;
}

int ungetc(int c, FILE* file) {
    Guard guard(file);
    if (c == EOF || prepare_read(file) || file->pushed_count == sizeof(file->pushed)) {
        return EOF;
    }
    file->eof = false;
    return file->pushed[file->pushed_count++] = static_cast<unsigned char>(c);
}

int feof(FILE* file) {
    Guard guard(file);
    return file->eof;
}

int ferror(FILE* file) {
    Guard guard(file);
    return file->error;
}

void clearerr(FILE* file) {
    Guard guard(file);
    file->error = file->eof = false;
}

int fileno(FILE* file) {
    Guard guard(file);
    if (file->fd < 0)
        errno = EBADF;
    return file->fd;
}

int setvbuf(FILE* file, char* buffer, int mode, size_t size) {
    Guard guard(file);
    if (file->used || (mode != _IONBF && mode != _IOFBF && mode != _IOLBF) ||
        (buffer && !size && mode != _IONBF)) {
        errno = EINVAL;
        return -1;
    }
    if (buffer && size && mode != _IONBF) {
        file->buffer = reinterpret_cast<unsigned char*>(buffer);
        file->capacity = size;
    }
    file->buffering = mode;
    return 0;
}

void setbuf(FILE* file, char* buffer) {
    setvbuf(file, buffer, buffer ? _IOFBF : _IONBF, BUFSIZ);
}

int fseeko(FILE* file, off_t offset, int origin) {
    Guard guard(file);
    if (flush_output(file)) {
        return -1;
    }
    if (!file->memory && origin == SEEK_CUR && file->direction == 1 &&
        __builtin_sub_overflow(offset, off_t(unread(file)), &offset)) {
        errno = EOVERFLOW;
        return -1;
    }
    if (auto* memory = file->memory) {
        off_t base = origin == SEEK_SET   ? 0
                     : origin == SEEK_CUR ? off_t(memory->offset) - file->pushed_count
                     : origin == SEEK_END ? off_t(memory->length)
                                          : -1;
        off_t next;
        if (base < 0 || __builtin_add_overflow(base, offset, &next) || next < 0) {
            errno = EINVAL;
            return -1;
        }
        if (!memory->grows() && uint64_t(next) > memory->allocated) {
            errno = EINVAL;
            return -1;
        }
        memory->offset = size_t(next);
        file->pushed_count = 0;
        file->eof = false;
        file->direction = 0;
        file->used = true;
        return 0;
    }
    if (lseek(file->fd, offset, origin) < 0) {
        return -1;
    }
    file->direction = 0;
    file->position = file->end = 0;
    file->pushed_count = 0;
    file->eof = false;
    file->used = true;
    return 0;
}

int fseek(FILE* file, long offset, int origin) {
    return fseeko(file, offset, origin);
}

off_t ftello(FILE* file) {
    Guard guard(file);
    if (file->memory)
        return off_t(file->memory->offset) - file->pushed_count;
    off_t position = lseek(file->fd, 0, SEEK_CUR), result;
    if (position < 0) {
        return -1;
    }
    const off_t adjustment = file->direction == 1 ? -off_t(unread(file)) : off_t(file->end);
    if (__builtin_add_overflow(position, adjustment, &result)) {
        errno = EOVERFLOW;
        return -1;
    }
    return result;
}

int fgetpos(FILE* file, fpos_t* position) {
    const off_t offset = ftello(file);
    if (offset < 0)
        return -1;
    *position = offset;
    return 0;
}

int fsetpos(FILE* file, const fpos_t* position) {
    return fseeko(file, *position, SEEK_SET);
}

long ftell(FILE* file) {
    return ftello(file);
}

void rewind(FILE* file) {
    fseeko(file, 0, SEEK_SET);
    clearerr(file);
}

ssize_t getdelim(char** output, size_t* capacity, int delimiter, FILE* file) {
    if (!output || !capacity) {
        errno = EINVAL;
        return -1;
    }
    flush_prompts(file);
    Guard guard(file);
    constexpr size_t max_buffer = PTRDIFF_MAX - 1;
    size_t used = 0;
    for (;;) {
        if (used >= max_buffer - 1) {
            fail(file, EOVERFLOW);
            return -1;
        }
        const size_t required = used + 2;
        if (!*output || *capacity < required) {
            size_t next = *output ? *capacity : 0;
            next = next < 128 ? 128 : next > max_buffer / 2 ? max_buffer : next * 2;
            auto* replacement = static_cast<char*>(realloc(*output, next));
            if (!replacement) {
                file->error = true;
                return -1;
            }
            *output = replacement;
            *capacity = next;
        }
        const auto storage = *capacity < max_buffer ? *capacity : max_buffer;
        const auto room = storage - used - 1;
        const size_t got = read_span(file, *output + used, room, delimiter);
        if (!got) {
            (*output)[used] = 0;
            return file->error || !used ? -1 : ssize_t(used);
        }
        used += got;
        if (static_cast<unsigned char>((*output)[used - 1]) ==
            static_cast<unsigned char>(delimiter)) {
            (*output)[used] = 0;
            return ssize_t(used);
        }
    }
}

ssize_t getline(char** output, size_t* capacity, FILE* file) {
    return getdelim(output, capacity, '\n', file);
}

void flockfile(FILE* file) {
    file->lock.lock();
}

int ftrylockfile(FILE* file) {
    return file->lock.try_lock() ? 0 : 1;
}

void funlockfile(FILE* file) {
    file->lock.unlock();
}

int getc_unlocked(FILE* file) {
    return read_character(file);
}

int getchar_unlocked() {
    return getc_unlocked(stdin);
}

int putc_unlocked(int c, FILE* file) {
    const unsigned char byte = c;
    return write_bytes(file, &byte, 1) == 1 ? byte : EOF;
}

int putchar_unlocked(int c) {
    return putc_unlocked(c, stdout);
}

int feof_unlocked(FILE* file) {
    return file->eof;
}

int ferror_unlocked(FILE* file) {
    return file->error;
}

void clearerr_unlocked(FILE* file) {
    file->eof = file->error = false;
}

int fileno_unlocked(FILE* file) {
    if (file->fd < 0)
        errno = EBADF;
    return file->fd;
}

size_t __fpending(FILE* file) {
    return file->direction == 2 ? file->end : 0;
}

size_t __freadahead(FILE* file) {
    return file->direction == 1 ? unread(file) : 0;
}

int __freading(FILE* file) {
    return (file->readable && !file->writable) || file->direction == 1;
}

int __fwriting(FILE* file) {
    return (file->writable && !file->readable) || file->direction == 2;
}

int __freadable(FILE* file) {
    return file->readable;
}

int __fwritable(FILE* file) {
    return file->writable;
}

size_t __fbufsize(FILE* file) {
    return file->capacity;
}

int __flbf(FILE* file) {
    return file->buffering == _IOLBF;
}

void __fpurge(FILE* file) {
    Guard guard(file);
    file->position = file->end = 0;
    file->pushed_count = 0;
}

void __fseterr(FILE* file) {
    Guard guard(file);
    file->error = true;
}

void __tunix_stdio_prefork() {
    for (;;) {
        stream_list.lock();
        auto* busy = streams;
        while (busy && busy->lock.try_lock())
            busy = busy->next;
        if (!busy)
            return;
        for (auto* file = streams; file != busy; file = file->next)
            file->lock.unlock();

        // A caller holding flockfile may need the registry to open/close
        // another stream. Pin the contended object, wait outside, then retry
        // the current membership before freezing it across fork.
        Cursor cursor{nullptr, local_cursors};
        local_cursors = &cursor;
        move_cursor(cursor, busy);
        stream_list.unlock();
        busy->lock.lock();
        busy->lock.unlock();
        stream_list.lock();
        move_cursor(cursor, nullptr);
        local_cursors = cursor.previous;
        stream_list.unlock();
    }
}

void __tunix_stdio_postfork(long result, bool close_pipe_streams) {
    for (auto* file = streams; file; file = file->next) {
        if (!result) {
            if (close_pipe_streams && file->pipe_child) {
                // Close registered popen parent ends. Bypass libc dispatch:
                // the remaining fork-repair gates have not been released yet.
                if (file->fd >= 0)
                    tunix_syscall6(TU_CLOSE, file->fd, 0, 0, 0, 0, 0);
                file->fd = -1;
                file->pipe_child = 0;
                file->position = file->end = 0;
                file->pushed_count = 0;
            }
            file->lock.fork_child();
        } else {
            file->lock.unlock();
        }
    }
    if (!result) {
        // Other walkers vanished. Only cursors on this thread can resume.
        for (auto* file = streams; file; file = file->next)
            file->pins = 0;
        for (auto* cursor = local_cursors; cursor; cursor = cursor->previous)
            if (cursor->file)
                ++cursor->file->pins;
        for (auto* file = streams; file;) {
            auto* next = file->next;
            if (file->retired && !file->permanent && !file->pins)
                reclaim_stream(file);
            file = next;
        }
        __atomic_store_n(&stream_list.state, 0, __ATOMIC_RELEASE);
    } else {
        stream_list.unlock();
    }
}

void __tunix_stdio_startup() {
    const int saved = errno;
    input_stream.terminal = isatty(0);
    output_stream.terminal = isatty(1);
    error_stream.terminal = isatty(2);
    output_stream.buffering = output_stream.terminal ? _IOLBF : _IOFBF;
    errno = saved;
}

void __tunix_stdio_exit() {
    fflush(nullptr);
}
}
