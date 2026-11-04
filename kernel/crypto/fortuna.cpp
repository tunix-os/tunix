/*-
 * Copyright (c) 2017 W. Dean Freeman
 * Copyright (c) 2013-2015 Mark R V Murray
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer
 *    in this position and unchanged.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY THE AUTHOR ``AS IS'' AND ANY EXPRESS OR
 * IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES
 * OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED.
 * IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR ANY DIRECT, INDIRECT,
 * INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT
 * NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
 * DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
 * THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF
 * THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 *
 */

// Adapted from FreeBSD 833d39bd2e38421a14ea489a956261a0fa993fbc.
// ChaCha-only, explicit owner locking, saturating lengths and checked counters.
#include <kernel/fortuna.hpp>

namespace kernel::crypto {
void wipe(void* pointer, size_t bytes) {
    auto* p = static_cast<volatile uint8_t*>(pointer);
    while (bytes--)
        *p++ = 0;
}

bool Counter::add(uint64_t blocks) {
    const auto old = low;
    low += blocks;
    if (low < old && ++high == 0)
        return false;
    return true;
}

void Fortuna::initialize() {
    wipe(this, sizeof(*this));
    for (auto& pool : pools_)
        pool.init();
}

void Fortuna::event(unsigned pool, uint64_t timestamp, const void* data, size_t bytes) {
    pool %= 32;
    pools_[pool].update(&timestamp, sizeof(timestamp));
    pools_[pool].update(data, bytes);
    const auto added = bytes + sizeof(timestamp);
    lengths_[pool] = lengths_[pool] > UINT64_MAX - added ? UINT64_MAX : lengths_[pool] + added;
}

bool Fortuna::reseed(uint64_t now, bool trusted) {
    if (!trusted || lengths_[0] < 64 || (seeded_ && now - last_reseed_ < 100000000) ||
        reseeds_ == UINT64_MAX)
        return false;
    ++reseeds_;
    Sha256 hash;
    hash.init();
    uint8_t zeros[64]{}, digest[32];
    hash.update(zeros, sizeof(zeros));
    if (seeded_)
        hash.update(key_, sizeof(key_));
    for (unsigned i = 0; i < 32 && !(reseeds_ & ((uint64_t(1) << i) - 1)); ++i) {
        pools_[i].finish(digest);
        pools_[i].init();
        lengths_[i] = 0;
        Sha256 second;
        second.init();
        second.update(digest, sizeof(digest));
        second.finish(digest);
        hash.update(digest, sizeof(digest));
    }
    hash.finish(digest);
    hash.init();
    hash.update(digest, sizeof(digest));
    hash.finish(key_);
    wipe(digest, sizeof(digest));
    if (!counter_.add(1)) {
        seeded_ = false;
        return false;
    }
    last_reseed_ = now;
    seeded_ = true;
    return true;
}

bool Fortuna::reserve(size_t bytes, FortunaOutput& output) {
    if (!seeded_ || !bytes || bytes > 4096)
        return false;
    output.counter = counter_;
    for (unsigned i = 0; i < 32; ++i)
        output.key[i] = key_[i];
    // Reserve consumer blocks, then an additional private block for rekeying.
    auto next = counter_;
    if (!next.add((bytes + 63) / 64) || (next.low == UINT64_MAX && next.high == UINT64_MAX)) {
        seeded_ = false;
        wipe(&output, sizeof(output));
        wipe(key_, sizeof(key_));
        return false;
    }
    chacha_scalar(key_, next, key_, sizeof(key_));
    next.add(1);
    counter_ = next;
    return true;
}
}
