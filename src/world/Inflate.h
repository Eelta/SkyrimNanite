#pragma once
#include <algorithm>
#include <cstdint>
#include <span>
#include <miniz.h>

namespace snan::world {
struct InflateResult {
    tinfl_status status{TINFL_STATUS_FAILED};
    size_t used{};
    size_t made{};
    bool ok{};
};

// Unpacks a whole zlib stream. Requires a valid Adler-32-verified stream producing exactly
// `size` bytes, while accepting trailing padding bytes after the stream (matching Skyrim's
// zlib, xEdit, and mz_uncompress).
// Like mz_uncompress2, but avoids per-call heap allocation and thread contention.
inline InflateResult InflateDetailed(std::span<const uint8_t> in, uint8_t* out, size_t size) {
    tinfl_decompressor state;
    tinfl_init(&state);
    uint8_t none{};
    if (!size) out = &none;
    size_t used = in.size(), made = std::max<size_t>(size, 1);
    const tinfl_status status = tinfl_decompress(
        &state, in.data(), &used, out, out, &made,
        TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_COMPUTE_ADLER32 | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    const bool ok = status == TINFL_STATUS_DONE && made == size && used <= in.size();
    return {status, used, made, ok};
}

inline bool Inflate(std::span<const uint8_t> in, uint8_t* out, size_t size) {
    return InflateDetailed(in, out, size).ok;
}
}
