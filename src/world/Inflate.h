#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include <miniz.h>

namespace snan::world {
// Unpacks a whole zlib stream. True if it gives exactly `size` bytes and uses up all of `in`.
// Like mz_uncompress2, but that one allocates its state for each call, and the threads wait for each other there.
inline bool Inflate(std::span<const uint8_t> in, uint8_t* out, size_t size) {
    tinfl_decompressor state;
    tinfl_init(&state);
    uint8_t none{};
    if (!size) out = &none;
    size_t used = in.size(), made = std::max<size_t>(size, 1);
    return tinfl_decompress(&state, in.data(), &used, out, out, &made, TINFL_FLAG_PARSE_ZLIB_HEADER |
                            TINFL_FLAG_COMPUTE_ADLER32 | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF) == TINFL_STATUS_DONE &&
           made == size && used == in.size();
}
}
