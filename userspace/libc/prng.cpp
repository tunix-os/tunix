/* BSD random algorithm/seeding adapted from musl 1.2.6 src/prng/random.c and
 * rand.c; see upstream/musl/COPYRIGHT and upstream.json. Not cryptographic:
 * use arc4random/getrandom for secrets. No kernel transitions on the fast path. */
#include <stdlib.h>
#include <string.h>
#include "wait_internal.hpp"

namespace {
tunix::sync::Lock lock;
uint64_t rand_seed;
uint32_t initial[] = {
    0, 0x5851f42d, 0xc0b18ccf, 0xcbb5f646, 0xc7033129, 0x30705b04, 0x20fd5db4, 0x9a8b7f78,
    0x502959d8, 0xab894868, 0x6c0356a7, 0x88cdb7ff, 0xb477d43f, 0x70a3a52b, 0xa8e4baf1,
    0xfd8341fc, 0x8ae16fd9, 0x742d2f7a, 0x0d1f0796, 0x76035e09, 0x40f7702c, 0x6fa72ca5,
    0xaaa84157, 0x58a0df74, 0xc74a0364, 0xae533cc4, 0x04185faf, 0x6de3b115, 0x0cab8628,
    0xf043bfa4, 0x398150e9, 0x37521657
};
char* state = reinterpret_cast<char*>(initial);
unsigned degree = 31, front = 3, rear = 0;

struct Guard {
    Guard() { lock.lock(); }
    ~Guard() { lock.unlock(); }
};

// POSIX accepts a char buffer: do not require incidental uint32_t alignment.
uint32_t load(unsigned word) {
    uint32_t value;
    __builtin_memcpy(&value, state + word * sizeof(value), sizeof(value));
    return value;
}

void store(unsigned word, uint32_t value) {
    __builtin_memcpy(state + word * sizeof(value), &value, sizeof(value));
}

char* save() {
    store(0, degree << 16 | front << 8 | rear);
    return state;
}

void seed(unsigned value) {
    if (!degree) {
        store(1, value);
        return;
    }
    front = degree == 31 || degree == 7 ? 3 : 1;
    rear = 0;
    uint64_t accumulator = value;
    for (unsigned word = 1; word <= degree; ++word) {
        accumulator = 6364136223846793005ull * accumulator + 1;
        store(word, accumulator >> 32);
    }
    store(1, load(1) | 1);
}
}

extern "C" {
void __tunix_random_prefork() { lock.lock(); }

void __tunix_random_postfork(long result) {
    if (!result)
        __atomic_store_n(&lock.state, 0, __ATOMIC_RELEASE);
    else
        lock.unlock();
}

void srand(unsigned value) {
    Guard guard;
    rand_seed = value - 1;
}

int rand() {
    Guard guard;
    rand_seed = 6364136223846793005ull * rand_seed + 1;
    return rand_seed >> 33;
}

int rand_r(unsigned* value) {
    unsigned x = *value = *value * 1103515245u + 12345;
    x ^= x >> 11;
    x ^= x << 7 & 0x9d2c5680;
    x ^= x << 15 & 0xefc60000;
    return (x ^ (x >> 18)) >> 1;
}

void srandom(unsigned value) {
    Guard guard;
    seed(value);
}

long random() {
    Guard guard;
    if (!degree) {
        const auto value = (1103515245u * load(1) + 12345) & 0x7fffffff;
        store(1, value);
        return value;
    }
    const auto value = load(front + 1) + load(rear + 1);
    store(front + 1, value);
    if (++front == degree) front = 0;
    if (++rear == degree) rear = 0;
    return value >> 1;
}

char* initstate(unsigned value, char* buffer, size_t bytes) {
    if (!buffer || bytes < 8) {
        errno = EINVAL;
        return nullptr;
    }
    Guard guard;
    auto* previous = save();
    degree = bytes < 32 ? 0 : bytes < 64 ? 7 : bytes < 128 ? 15 : bytes < 256 ? 31 : 63;
    state = buffer;
    front = rear = 0;
    seed(value);
    save();
    return previous;
}

char* setstate(char* buffer) {
    if (!buffer) {
        errno = EINVAL;
        return nullptr;
    }
    Guard guard;
    // Save before reading: the caller may be reselecting the active state.
    auto* previous = save();
    uint32_t header;
    __builtin_memcpy(&header, buffer, sizeof(header));
    const unsigned n = header >> 16, i = header >> 8 & 255, j = header & 255;
    if ((n != 0 && n != 7 && n != 15 && n != 31 && n != 63) ||
        (n ? i >= n || j >= n : i || j)) {
        errno = EINVAL;
        return nullptr;
    }
    state = buffer;
    degree = n;
    front = i;
    rear = j;
    return previous;
}
}
