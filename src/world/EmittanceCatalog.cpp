#include "EmittanceCatalog.h"
#include <bit>
#include <fstream>
#include <random>
#include <stdexcept>
#include <type_traits>

namespace snan::world {
namespace {

constexpr uint32_t kSemiMagic = 0x494d4553u; // "SEMI"
constexpr uint32_t kSemiVersion = 1u;
constexpr uint64_t kHeaderBytes = 28u;

static_assert(std::endian::native == std::endian::little);
static_assert(sizeof(EmittanceSource) == 24 && std::is_trivially_copyable_v<EmittanceSource>);
static_assert(sizeof(EmittanceAssignment) == 8 && std::is_trivially_copyable_v<EmittanceAssignment>);

[[noreturn]] void invalid(const char* msg = "Invalid SEMI emittance catalog") {
    throw std::runtime_error(msg);
}

void validate(const EmittanceCatalog& c) {
    if (c.sources.size() > kMaxEmittanceSources)
        invalid("SEMI source count exceeds 255");
    uint32_t prevSource = 0;
    for (const auto& s : c.sources) {
        if (!s.sourceFormId || s.sourceFormId <= prevSource || s.kind > static_cast<uint32_t>(EmittanceKind::Region))
            invalid("Invalid SEMI source entry or ordering");
        prevSource = s.sourceFormId;
    }
    uint32_t prevPlacement = 0;
    for (const auto& a : c.assignments) {
        if (!a.placementFormId || a.placementFormId <= prevPlacement ||
            a.sourceIndex == 0 || a.sourceIndex > c.sources.size())
            invalid("Invalid SEMI assignment entry or ordering");
        prevPlacement = a.placementFormId;
    }
}

template <typename T>
void writeVal(std::ofstream& f, const T& v) {
    f.write(reinterpret_cast<const char*>(&v), sizeof(T));
}

template <typename T>
T readVal(std::ifstream& f) {
    T v{};
    if (!f.read(reinterpret_cast<char*>(&v), sizeof(T))) invalid();
    return v;
}

} // namespace

void SaveEmittanceCatalog(const std::filesystem::path& file, const EmittanceCatalog& catalog) {
    validate(catalog);
    auto temp = file;
    temp += ".tmp." + std::to_string(std::random_device{}());
    std::ofstream f(temp, std::ios::binary | std::ios::noreplace);
    if (!f) throw std::runtime_error("Cannot create emittance catalog beside " + file.string());
    try {
        f.exceptions(std::ios::badbit | std::ios::failbit);
        writeVal(f, kSemiMagic);
        writeVal(f, kSemiVersion);
        writeVal(f, catalog.loadOrderHash);
        writeVal(f, catalog.worldspaceFormId);
        writeVal(f, static_cast<uint32_t>(catalog.sources.size()));
        writeVal(f, static_cast<uint32_t>(catalog.assignments.size()));
        if (!catalog.sources.empty())
            f.write(reinterpret_cast<const char*>(catalog.sources.data()),
                    static_cast<std::streamsize>(catalog.sources.size() * sizeof(EmittanceSource)));
        if (!catalog.assignments.empty())
            f.write(reinterpret_cast<const char*>(catalog.assignments.data()),
                    static_cast<std::streamsize>(catalog.assignments.size() * sizeof(EmittanceAssignment)));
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

EmittanceCatalog LoadEmittanceCatalog(const std::filesystem::path& file, uint64_t expectedHash,
                                      uint32_t expectedWorld) {
    std::ifstream f(file, std::ios::binary | std::ios::ate);
    const auto length = f.tellg();
    if (length < static_cast<std::streamoff>(kHeaderBytes)) invalid();
    f.seekg(0);
    if (readVal<uint32_t>(f) != kSemiMagic) invalid();
    if (readVal<uint32_t>(f) != kSemiVersion) invalid("Unsupported SEMI version");
    EmittanceCatalog c;
    c.loadOrderHash = readVal<uint64_t>(f);
    c.worldspaceFormId = readVal<uint32_t>(f);
    if (expectedHash && c.loadOrderHash != expectedHash)
        invalid("SEMI load order hash mismatch");
    if (expectedWorld && c.worldspaceFormId != expectedWorld)
        invalid("SEMI worldspace mismatch");
    const auto sourceCount = readVal<uint32_t>(f);
    const auto assignmentCount = readVal<uint32_t>(f);
    if (sourceCount > kMaxEmittanceSources) invalid("SEMI source count exceeds 255");
    const uint64_t expectedBytes =
        kHeaderBytes + uint64_t(sourceCount) * sizeof(EmittanceSource) +
        uint64_t(assignmentCount) * sizeof(EmittanceAssignment);
    if (static_cast<uint64_t>(length) != expectedBytes) invalid("SEMI size mismatch");
    c.sources.resize(sourceCount);
    if (sourceCount &&
        !f.read(reinterpret_cast<char*>(c.sources.data()),
                static_cast<std::streamsize>(sourceCount * sizeof(EmittanceSource))))
        invalid();
    c.assignments.resize(assignmentCount);
    if (assignmentCount &&
        !f.read(reinterpret_cast<char*>(c.assignments.data()),
                static_cast<std::streamsize>(assignmentCount * sizeof(EmittanceAssignment))))
        invalid();
    validate(c);
    return c;
}

} // namespace snan::world
