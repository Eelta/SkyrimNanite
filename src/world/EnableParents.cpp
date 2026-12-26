#include "EnableParents.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <xxhash.h>
#include <fstream>
#include <random>
#include <set>
#include <stdexcept>
#include <type_traits>
#include <utility>

namespace snan::world {
namespace {
// Little-endian header followed by (slot, length, filename) records and
// then fixed-size (parent, expected base, disabled) triples. No padding.
constexpr uint32_t magic = 0x52415053u, version = 2;
constexpr size_t maxOwners = 254 + 4096, maxParents = 65535, maxName = 259;
constexpr std::streamoff headerBytes = 28;
static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(EnableParent) == 12 && std::is_trivially_copyable_v<EnableParent>);
[[noreturn]] void invalid() { throw std::runtime_error("Invalid SPAR enable-parent catalog"); }

static_assert(sizeof(QuestTree) == 80 && std::is_trivially_copyable_v<QuestTree> &&
              offsetof(QuestTree, sourceHash) == 64 && offsetof(QuestTree, pathHash) == 72);
constexpr size_t questBytes = 16 + questRoles.size() * sizeof(QuestTree);
[[noreturn]] void badQuest() { throw std::runtime_error("Invalid SPAR quest tree group"); }

uint64_t digest(const ParentCatalog& c) {
    auto h = XXH64(&c.questMeshCount, sizeof(c.questMeshCount), c.loadOrderHash);
    for (const auto& [slot, name] : c.owners) {
        h = XXH64(&slot, sizeof(slot), h);
        h = XXH64(name.data(), name.size(), h);
    }
    h = XXH64(c.parents.data(), c.parents.size() * sizeof(EnableParent), h);
    return XXH64(c.questTrees.data(), c.questTrees.size() * sizeof(QuestTree), h);
}

void validateQuest(const ParentCatalog& c, std::set<uint32_t>& used) {
    const auto& trees = c.questTrees;
    if (trees.empty()) {
        if (c.questMeshCount) badQuest();
        return;
    }
    if (trees.size() != questRoles.size() || !c.questMeshCount) badQuest();
    const uint32_t sky = ParentOwnerSlot(c.worldspaceFormId);
    const uint32_t growth = ParentOwnerSlot(trees[3].marker);
    if (sky >= 0xfe000000u || c.worldspaceFormId != (sky | 0x3cu) ||
        !c.owners.contains(sky) || c.owners.at(sky) != "skyrim.esm" ||
        !c.owners.contains(growth) || c.owners.at(growth) != questGrowthOwner) badQuest();
    std::set<uint32_t> ids;
    for (size_t i = 0; i < trees.size(); ++i) {
        const auto& t = trees[i];
        const auto owner = i < 3 ? sky : growth;
        const auto parent = std::ranges::lower_bound(c.parents, t.marker, {}, &EnableParent::formId);
        if (t.role != i || t.reserved || t.meshIndex >= c.questMeshCount || !t.sourceHash || !t.pathHash ||
            t.worldspaceFormId != (sky | 0x1a26fu) || parent == c.parents.end() ||
            parent->formId != t.marker || parent->baseFormId != (sky | 0x3bu) ||
            parent->initiallyDisabled != uint32_t(i != 0) || ParentOwnerSlot(t.marker) != owner ||
            ParentOwnerSlot(t.formId) != owner || !ids.insert(t.formId).second || !ids.insert(t.marker).second ||
            t.formId == t.baseFormId || t.marker == t.baseFormId ||
            !std::isfinite(t.yaw) || !(t.scale >= .4f && t.scale <= 2.f) ||
            std::floor(double(t.pos[0]) / 4096.) != t.cellX || std::floor(double(t.pos[1]) / 4096.) != t.cellY)
            badQuest();
        for (size_t k = 0; k < 3; ++k)
            if (!std::isfinite(t.pos[k]) || std::abs(t.pos[k] - trees[2].pos[k]) > 128.f) badQuest();
        for (uint32_t id : {t.formId, t.baseFormId}) {
            const auto slot = ParentOwnerSlot(id);
            if (id == slot || !c.owners.contains(slot)) badQuest();
            used.insert(slot);
        }
        for (uint32_t slot : {t.referenceWinner, t.modelWinner}) {
            if (!c.owners.contains(slot)) badQuest();
            used.insert(slot);
        }
        for (size_t j = 0; j < i; ++j) {
            const auto& other = trees[j];
            if ((t.meshIndex == other.meshIndex) != (t.baseFormId == other.baseFormId) ||
                (t.meshIndex != other.meshIndex && t.sourceHash == other.sourceHash) ||
                (t.meshIndex == other.meshIndex &&
                 (t.sourceHash != other.sourceHash || t.pathHash != other.pathHash))) badQuest();
        }
    }
    for (const auto& t : trees)
        if (ids.contains(t.baseFormId)) badQuest();
    if (trees[0].scale != 1 || trees[1].scale != 1 || trees[2].scale != 1 ||
        trees[3].scale <= 1 || !(trees[4].scale < trees[5].scale && trees[5].scale < 1) ||
        trees[0].baseFormId == trees[1].baseFormId || trees[0].baseFormId == trees[2].baseFormId ||
        trees[1].baseFormId == trees[2].baseFormId || trees[3].baseFormId != trees[2].baseFormId ||
        trees[4].baseFormId != trees[1].baseFormId || trees[5].baseFormId != trees[1].baseFormId) badQuest();
}

void validate(const ParentCatalog& c) {
    if (c.worldspaceFormId >= 0xff000000u || c.worldspaceFormId == ParentOwnerSlot(c.worldspaceFormId) ||
        c.owners.empty() || c.owners.size() > maxOwners ||
        c.parents.empty() || c.parents.size() > maxParents) invalid();
    std::set<std::string_view> names;
    for (const auto& [slot, name] : c.owners) {
        if (slot >= 0xff000000u || slot != ParentOwnerSlot(slot) || !IsParentOwnerName(name) ||
            (name.ends_with(".esl") && slot < 0xfe000000u) || !names.insert(name).second) invalid();
    }
    std::set<uint32_t> used;
    uint32_t previous = 0;
    for (const auto& p : c.parents) {
        if (p.formId <= previous || p.formId == p.baseFormId || p.initiallyDisabled > 1) invalid();
        previous = p.formId;
        for (uint32_t id : {p.formId, p.baseFormId}) {
            const auto slot = ParentOwnerSlot(id);
            if (id == slot || !c.owners.contains(slot)) invalid();
            used.insert(slot);
        }
    }
    validateQuest(c, used);
    if (used.size() != c.owners.size()) invalid();
}

template<class T> T read(std::ifstream& file) {
    T result;
    if (!file.read(reinterpret_cast<char*>(&result), sizeof(result))) invalid();
    return result;
}
}

uint64_t QuestPathHash(std::string_view path, uint64_t sourceHash) noexcept {
    return XXH64(path.data(), path.size(), sourceHash);
}

namespace {
uint64_t visibilityDigest(const ParentCatalog& c, std::span<const uint32_t> words) {
    const auto seed = XXH64(&c.worldspaceFormId, sizeof(c.worldspaceFormId), digest(c));
    return XXH64(words.data(), words.size_bytes(), seed);
}
std::size_t visibilityWords(const ParentCatalog& c) {
    return (c.parents.size() + 15u) / 16u + !c.questTrees.empty();
}
constexpr uint32_t visibilityMagic = 0x31565053u; // SPV1
}

void SaveParentVisibility(const std::filesystem::path& file, const ParentCatalog& c,
                          std::span<const uint32_t> words) {
    if (words.size() != visibilityWords(c))
        throw std::runtime_error("Spot visibility mask does not match the parent catalog");
    const auto check = visibilityDigest(c, words);
    std::ofstream out(file, std::ios::binary | std::ios::noreplace);
    out.exceptions(std::ios::badbit | std::ios::failbit);
    out.write(reinterpret_cast<const char*>(&visibilityMagic), sizeof(visibilityMagic));
    out.write(reinterpret_cast<const char*>(&check), sizeof(check));
    if (!words.empty()) out.write(reinterpret_cast<const char*>(words.data()), words.size_bytes());
    out.close();
}

std::vector<uint32_t> LoadParentVisibility(const std::filesystem::path& file, const ParentCatalog& c) {
    const auto count = visibilityWords(c);
    if (std::filesystem::file_size(file) != sizeof(visibilityMagic) + sizeof(uint64_t) + count * sizeof(uint32_t))
        throw std::runtime_error("Invalid spot visibility size");
    std::ifstream in(file, std::ios::binary);
    if (read<uint32_t>(in) != visibilityMagic) throw std::runtime_error("Invalid spot visibility format");
    const auto stored = read<uint64_t>(in);
    std::vector<uint32_t> words(count);
    if (count) in.read(reinterpret_cast<char*>(words.data()), count * sizeof(uint32_t));
    if (!in || stored != visibilityDigest(c, words))
        throw std::runtime_error("Spot visibility data or parent catalog changed");
    return words;
}

bool IsParentOwnerName(std::string_view name) noexcept {
    return name.size() > 4 && name.size() <= maxName && !name.contains("..") &&
           (name.ends_with(".esm") || name.ends_with(".esp") || name.ends_with(".esl")) &&
           name.find_first_of("/\\:\"*?<>|") == name.npos &&
           std::ranges::all_of(name, [](unsigned char c) {
               return c >= 32 && c < 127 && !(c >= 'A' && c <= 'Z');
           });
}

void SaveParentCatalog(const std::filesystem::path& file, const ParentCatalog& c) {
    validate(c);
    auto temp = file;
    temp += ".tmp." + std::to_string(std::random_device{}());
    std::ofstream f(temp, std::ios::binary | std::ios::noreplace);
    if (!f) throw std::runtime_error("Cannot create parent catalog beside " + file.string());
    try {
        f.exceptions(std::ios::badbit | std::ios::failbit);
        const auto write = [&](auto value) { f.write(reinterpret_cast<const char*>(&value), sizeof(value)); };
        write(magic);
        write(c.questTrees.empty() ? 1u : version);
        write(c.loadOrderHash);
        write(c.worldspaceFormId);
        write(uint32_t(c.owners.size()));
        write(uint32_t(c.parents.size()));
        for (const auto& [slot, name] : c.owners) {
            write(slot);
            write(uint32_t(name.size()));
            f.write(name.data(), name.size());
        }
        f.write(reinterpret_cast<const char*>(c.parents.data()), c.parents.size() * sizeof(EnableParent));
        if (!c.questTrees.empty()) {
            write(uint32_t(c.questTrees.size()));
            write(c.questMeshCount);
            write(digest(c));
            f.write(reinterpret_cast<const char*>(c.questTrees.data()), c.questTrees.size() * sizeof(QuestTree));
        }
        f.close();
        std::filesystem::rename(temp, file);
    } catch (...) {
        f.exceptions(std::ios::goodbit);
        f.close();
        std::error_code ec;
        std::filesystem::remove(temp, ec);
        throw;
    }
}

ParentCatalog LoadParentCatalog(const std::filesystem::path& file, uint64_t hash, uint32_t world) {
    std::ifstream f(file, std::ios::binary | std::ios::ate);
    const std::streamoff length = f.tellg();
    if (length < headerBytes || length > 4 * 1024 * 1024 || !f.seekg(0) ||
        read<uint32_t>(f) != magic) invalid();
    const auto format = read<uint32_t>(f);
    if (!format || format > version || read<uint64_t>(f) != hash || read<uint32_t>(f) != world) invalid();
    const auto owners = read<uint32_t>(f), parents = read<uint32_t>(f);
    if (!owners || owners > maxOwners || !parents || parents > maxParents) invalid();
    const auto bytes = size_t(parents) * sizeof(EnableParent);
    if (headerBytes + 9ull * owners + bytes > uint64_t(length)) invalid();
    ParentCatalog c;
    c.loadOrderHash = hash;
    c.worldspaceFormId = world;
    for (uint32_t i = 0; i < owners; ++i) {
        const auto slot = read<uint32_t>(f), n = read<uint32_t>(f);
        if (!n || n > maxName || (!c.owners.empty() && c.owners.rbegin()->first >= slot)) invalid();
        std::string name(n, '\0');
        if (!f.read(name.data(), n)) invalid();
        c.owners.emplace_hint(c.owners.end(), slot, std::move(name));
    }
    const auto extra = format == 2 ? questBytes : 0;
    if (std::streamoff(f.tellg()) != length - std::streamoff(bytes + extra)) invalid();
    c.parents.resize(parents);
    if (!f.read(reinterpret_cast<char*>(c.parents.data()), bytes)) invalid();
    if (format == 2) {
        if (read<uint32_t>(f) != questRoles.size()) badQuest();
        c.questMeshCount = read<uint32_t>(f);
        const auto expected = read<uint64_t>(f);
        c.questTrees.resize(questRoles.size());
        if (!f.read(reinterpret_cast<char*>(c.questTrees.data()), questRoles.size() * sizeof(QuestTree)) ||
            digest(c) != expected) badQuest();
    }
    validate(c);
    return c;
}
}
