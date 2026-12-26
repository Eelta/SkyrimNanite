#include "AnimationCatalog.h"
#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <stdexcept>

namespace snan::world {
namespace {

constexpr uint32_t kSaniMagic = 0x494E4153u; // "SANI"
constexpr uint32_t kSaniVersion = 1u;
constexpr uint32_t kMaxAnimatedParts = 65535u;
constexpr size_t kHeaderBytes = 24u;
constexpr size_t kPartBytes = 48u;

template <class T> void writePod(std::ofstream& out, const T& v) {
    out.write(reinterpret_cast<const char*>(&v), sizeof(v));
}

template <class T> bool readPod(std::ifstream& in, T& v) {
    return bool(in.read(reinterpret_cast<char*>(&v), sizeof(v)));
}

bool validSpin(const RigidSpin& s) noexcept {
    for (float f : {s.pivot[0], s.pivot[1], s.pivot[2], s.axis[0], s.axis[1], s.axis[2], s.omega, s.phase})
        if (!std::isfinite(f)) return false;
    const float len2 = s.axis[0] * s.axis[0] + s.axis[1] * s.axis[1] + s.axis[2] * s.axis[2];
    return std::abs(len2 - 1.0f) <= 0.05f && std::abs(s.omega) > 1e-5f && std::abs(s.omega) <= 100.0f;
}

} // namespace

void SaveAnimationCatalog(const std::filesystem::path& file, const AnimationCatalog& catalog) {
    if (catalog.parts.size() > kMaxAnimatedParts)
        throw std::runtime_error("Too many animated mesh parts for SANI");
    std::vector<AnimatedMeshPart> sorted = catalog.parts;
    std::ranges::sort(sorted, [](const AnimatedMeshPart& a, const AnimatedMeshPart& b) {
        return a.meshIndex != b.meshIndex ? a.meshIndex < b.meshIndex : a.submeshMask < b.submeshMask;
    });

    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    if (!out) throw std::runtime_error("Cannot open " + file.string());
    writePod(out, kSaniMagic);
    writePod(out, kSaniVersion);
    writePod(out, catalog.loadOrderHash);
    writePod(out, catalog.worldspaceFormId);
    const uint32_t count = static_cast<uint32_t>(sorted.size());
    writePod(out, count);
    for (const auto& p : sorted) {
        if (!p.submeshMask || !validSpin(p.spin))
            throw std::runtime_error("Invalid animated mesh part in SANI");
        writePod(out, p.meshIndex);
        writePod(out, p.flags);
        writePod(out, p.submeshMask);
        writePod(out, p.spin.pivot);
        writePod(out, p.spin.axis);
        writePod(out, p.spin.omega);
        writePod(out, p.spin.phase);
    }
    if (!out.good()) throw std::runtime_error("Failed writing " + file.string());
}

AnimationCatalog LoadAnimationCatalog(const std::filesystem::path& file, uint64_t expectedHash,
                                      uint32_t expectedWorld) {
    std::error_code ec;
    const auto fileSize = std::filesystem::file_size(file, ec);
    if (ec || fileSize < kHeaderBytes || fileSize > (4ull << 20u))
        throw std::runtime_error("Invalid world.sani size");
    std::ifstream in(file, std::ios::binary);
    if (!in) throw std::runtime_error("Cannot open " + file.string());

    uint32_t magic{}, version{}, world{}, count{};
    uint64_t hash{};
    if (!readPod(in, magic) || !readPod(in, version) || !readPod(in, hash) ||
        !readPod(in, world) || !readPod(in, count))
        throw std::runtime_error("Truncated world.sani header");
    if (magic != kSaniMagic || version != kSaniVersion)
        throw std::runtime_error("Unsupported world.sani format");
    if (hash != expectedHash || world != expectedWorld)
        throw std::runtime_error("world.sani load order or worldspace mismatch");
    if (count > kMaxAnimatedParts || fileSize != kHeaderBytes + static_cast<uint64_t>(count) * kPartBytes)
        throw std::runtime_error("Corrupt world.sani length");

    AnimationCatalog out;
    out.loadOrderHash = hash;
    out.worldspaceFormId = world;
    out.parts.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        AnimatedMeshPart p{};
        if (!readPod(in, p.meshIndex) || !readPod(in, p.flags) || !readPod(in, p.submeshMask) ||
            !readPod(in, p.spin.pivot) || !readPod(in, p.spin.axis) ||
            !readPod(in, p.spin.omega) || !readPod(in, p.spin.phase))
            throw std::runtime_error("Truncated world.sani part");
        if (!p.submeshMask || (p.flags & ~kAnimPartWholeMesh) != 0u || !validSpin(p.spin))
            throw std::runtime_error("Invalid world.sani part entry");
        if (!out.parts.empty()) {
            const auto& prev = out.parts.back();
            if (p.meshIndex < prev.meshIndex ||
                (p.meshIndex == prev.meshIndex && p.submeshMask <= prev.submeshMask))
                throw std::runtime_error("Unsorted or duplicate world.sani part");
        }
        out.parts.push_back(p);
    }
    return out;
}

} // namespace snan::world
