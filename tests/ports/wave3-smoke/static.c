// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Execute all three installed static archives, including GCC LTO archives. */
#include <stdio.h>
#include <string.h>
#include <zlib.h>
#include <bzlib.h>
#include <lzma.h>

int main(void) {
    const unsigned char input[] = "Tunix native static codec archive";
    unsigned char compressed[1024], decoded[sizeof(input)];
    uLongf size = sizeof(compressed), result = sizeof(decoded);
    if (compress2(compressed, &size, input, sizeof(input), 1) != Z_OK ||
        uncompress(decoded, &result, compressed, size) != Z_OK || result != sizeof(input) ||
        memcmp(input, decoded, sizeof(input)))
        return 73;
    unsigned bz_size = sizeof(compressed), bz_result = sizeof(decoded);
    if (BZ2_bzBuffToBuffCompress((char*)compressed, &bz_size, (char*)input, sizeof(input), 1, 0,
                                 30) != BZ_OK ||
        BZ2_bzBuffToBuffDecompress((char*)decoded, &bz_result, (char*)compressed, bz_size, 0, 0) !=
            BZ_OK ||
        bz_result != sizeof(input) || memcmp(input, decoded, sizeof(input)))
        return 74;
    size_t packed = 0, in = 0, out = 0;
    uint64_t limit = 64u << 20;
    if (lzma_easy_buffer_encode(1, LZMA_CHECK_CRC64, NULL, input, sizeof(input), compressed,
                                &packed, sizeof(compressed)) != LZMA_OK ||
        lzma_stream_buffer_decode(&limit, 0, NULL, compressed, &in, packed, decoded, &out,
                                  sizeof(decoded)) != LZMA_OK ||
        in != packed || out != sizeof(input) || memcmp(input, decoded, sizeof(input)))
        return 75;
    puts("Wave3 static codec archives passed");
    return 0;
}
