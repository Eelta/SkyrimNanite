#pragma once
#include <algorithm>
#include <array>
#include <span>
#include <stdexcept>
#include <vector>

namespace snan::viewer::terrain {
// Keep the geometry in the same order as the streamer's row scans.
// The cache and both halves of the GPU page map still use the
// original CELL indices. Only this CPU buffer is permuted.
inline std::vector<unsigned> RowPages(std::span<const unsigned> cells, unsigned count,
                                      std::vector<unsigned>& source) {
    std::vector<unsigned> order;
    order.reserve(count);
    source.assign(count, ~0u);
    for (const unsigned page : cells) {
        if (page == ~0u) continue;
        if (page >= count || source[page] != ~0u) throw std::runtime_error("Duplicate or invalid terrain page");
        source[page] = unsigned(order.size());
        order.push_back(page);
    }
    if (order.size() != count) throw std::runtime_error("Missing terrain page");
    return order;
}

inline constexpr unsigned UploadPages = 16;

// Geometry and paint share a uint per cell but have different working sets.
// Pin all hits before replacing any page. Duplicates from overlapping eye
// and grid windows count toward the bound and upload at most once.
template<unsigned Budget, unsigned Shift>
struct PagePool {
    static constexpr unsigned Empty = 0xffff;
    std::array<unsigned, Budget> owner{}, pending{};
    std::array<bool, Budget> pinned{};
    unsigned count{}, resident{}, next{};
    PagePool() { owner.fill(~0u); }
    void reset() { count = 0; pinned.fill(false); }
    static unsigned index(unsigned entry) { return (entry >> Shift) & Empty; }
    void request(unsigned page, const std::vector<unsigned>& map) {
        const unsigned i = index(map[page]);
        if (i == Empty) pending[count++] = page;
        else pinned[i] = true;
    }
    // Prepare returns a source offset. Geometry points into the packed
    // row array. Paint decodes into the next free element of scratch.
    // Publish each consecutive run before reusing its scratch space.
    template<class T, class Prepare, class Submit>
    bool fill(std::vector<unsigned>& map, unsigned& uploads, std::span<T> source, Prepare prepare, Submit submit) {
        unsigned from = 0, to = 0, length = 0;
        const auto flush = [&] {
            if (length) submit(to, source.subspan(from, length));
            length = 0;
        };

        // Continue after the last replacement. Use empty slots before
        // evicting old neighbours, and visit a slot at most once per fill.
        const unsigned capacity = std::min(Budget, unsigned(map.size()));
        unsigned remaining = capacity;
        const auto advance = [&] {
            --remaining;
            if (++next == capacity) next = 0;
        };
        for (unsigned j = 0; j < count; ++j) {
            const unsigned page = pending[j];
            if (index(map[page]) != Empty) continue;
            while (remaining && pinned[next]) advance();
            if (length == UploadPages || next != to + length) flush();
            const unsigned offset = remaining ? prepare(page, length) : ~0u;
            if (offset >= source.size()) {
                // Earlier slots already have new owners. Their bytes
                // must be in place if a later frame retries this fill.
                flush();
                return false;
            }
            if (offset != from + length) flush();
            if (!length) {
                from = offset;
                to = next;
            }
            ++length;
            if (owner[next] != ~0u) map[owner[next]] |= Empty << Shift;
            else ++resident;
            owner[next] = page;
            map[page] = (map[page] & ~(Empty << Shift)) | (next << Shift);
            ++uploads;
            advance();
        }
        flush();
        return true;
    }
};
} // namespace snan::viewer::terrain
