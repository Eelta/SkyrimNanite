#include "core/SgrsFormat.h"

#include <cstring>
#include <fstream>

namespace snan
{
    namespace
    {
        struct SgrsFileHeader
        {
            std::uint32_t magic = kSgrsMagic;
            std::uint32_t version = kSgrsVersion;
            std::uint32_t meshCount = 0u;
            std::uint32_t vertexCount = 0u;
            std::uint32_t indexCount = 0u;
            std::uint32_t cellCount = 0u;
            std::uint32_t instanceCount = 0u;
            std::uint32_t stringTableBytes = 0u;
        };

        struct DiskSgrsMesh
        {
            std::uint32_t nifOffset = 0u;
            std::uint32_t nifLength = 0u;
            std::uint32_t diffuseOffset = 0u;
            std::uint32_t diffuseLength = 0u;
            float alphaThreshold = 0.5f;
            float boundingRadius = 64.0f;
            std::uint32_t vertexOffset = 0u;
            std::uint32_t vertexCount = 0u;
            std::uint32_t indexOffset = 0u;
            std::uint32_t indexCount = 0u;
        };

        struct VertexV1
        {
            float pos[3];
            std::uint32_t uvHalf;
        };

        template <typename T>
        bool WriteVec(std::ofstream& out, const std::vector<T>& v)
        {
            if (v.empty()) {
                return true;
            }
            out.write(reinterpret_cast<const char*>(v.data()),
                static_cast<std::streamsize>(v.size() * sizeof(T)));
            return static_cast<bool>(out);
        }

        template <typename T>
        bool ReadVec(std::ifstream& in, std::vector<T>& v, std::uint32_t count)
        {
            v.resize(count);
            if (count == 0u) {
                return true;
            }
            in.read(reinterpret_cast<char*>(v.data()),
                static_cast<std::streamsize>(static_cast<std::size_t>(count) * sizeof(T)));
            return static_cast<bool>(in);
        }

        void SetErr(std::string* outError, const std::string& msg)
        {
            if (outError) {
                *outError = msg;
            }
        }
    }

    bool SaveSgrsFile(const std::filesystem::path& path, const SgrsGrassCache& cache, std::string* outError)
    {
        if (cache.meshes.size() > kMaxSgrsMeshes) {
            SetErr(outError, "Too many grass meshes (>255).");
            return false;
        }
        for (const auto& m : cache.meshes) {
            if (static_cast<std::size_t>(m.vertexOffset) + m.vertexCount > cache.vertices.size() ||
                static_cast<std::size_t>(m.indexOffset) + m.indexCount > cache.indices.size()) {
                SetErr(outError, "Grass mesh vertex/index range out of bounds.");
                return false;
            }
        }
        for (const auto& c : cache.cells) {
            if (static_cast<std::size_t>(c.instanceOffset) + c.instanceCount > cache.instances.size()) {
                SetErr(outError, "Grass cell instance range out of bounds.");
                return false;
            }
        }

        std::error_code ec;
        if (path.has_parent_path()) {
            std::filesystem::create_directories(path.parent_path(), ec);
        }

        std::string strings;
        std::vector<DiskSgrsMesh> diskMeshes;
        diskMeshes.reserve(cache.meshes.size());
        auto addStr = [&](const std::string& s, std::uint32_t& off, std::uint32_t& len) {
            off = static_cast<std::uint32_t>(strings.size());
            len = static_cast<std::uint32_t>(s.size());
            strings.append(s);
        };

        for (const auto& m : cache.meshes) {
            DiskSgrsMesh dm{};
            addStr(m.nifPath, dm.nifOffset, dm.nifLength);
            addStr(m.diffusePath, dm.diffuseOffset, dm.diffuseLength);
            dm.alphaThreshold = m.alphaThreshold;
            dm.boundingRadius = m.boundingRadius;
            dm.vertexOffset = m.vertexOffset;
            dm.vertexCount = m.vertexCount;
            dm.indexOffset = m.indexOffset;
            dm.indexCount = m.indexCount;
            diskMeshes.push_back(dm);
        }

        std::vector<std::uint32_t> flags;
        for (const auto& m : cache.meshes) flags.push_back(m.flags);

        SgrsFileHeader hdr{};
        hdr.meshCount = static_cast<std::uint32_t>(diskMeshes.size());
        hdr.vertexCount = static_cast<std::uint32_t>(cache.vertices.size());
        hdr.indexCount = static_cast<std::uint32_t>(cache.indices.size());
        hdr.cellCount = static_cast<std::uint32_t>(cache.cells.size());
        hdr.instanceCount = static_cast<std::uint32_t>(cache.instances.size());
        hdr.stringTableBytes = static_cast<std::uint32_t>(strings.size());

        std::ofstream out(path, std::ios::binary | std::ios::trunc);
        if (!out) {
            SetErr(outError, "Failed to open .sgrs for writing: " + path.string());
            return false;
        }
        out.write(reinterpret_cast<const char*>(&hdr), sizeof(hdr));
        if (!out ||
            !WriteVec(out, diskMeshes) ||
            !WriteVec(out, cache.vertices) ||
            !WriteVec(out, cache.indices) ||
            !WriteVec(out, cache.cells) ||
            !WriteVec(out, cache.instances) ||
            !WriteVec(out, flags)) {
            SetErr(outError, "Failed writing .sgrs binary sections.");
            return false;
        }
        if (!strings.empty()) {
            out.write(strings.data(), static_cast<std::streamsize>(strings.size()));
            if (!out) {
                SetErr(outError, "Failed writing .sgrs string table.");
                return false;
            }
        }
        return true;
    }

    bool LoadSgrsFile(const std::filesystem::path& path, SgrsGrassCache& outCache, std::string* outError, bool withInstances)
    {
        outCache = SgrsGrassCache{};
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            SetErr(outError, "Failed to open .sgrs file: " + path.string());
            return false;
        }
        SgrsFileHeader hdr{};
        in.read(reinterpret_cast<char*>(&hdr), sizeof(hdr));
        if (!in || hdr.magic != kSgrsMagic || (hdr.version != kSgrsVersion && hdr.version != 1u)) {
            SetErr(outError, "Invalid or unsupported .sgrs header.");
            return false;
        }
        if (hdr.meshCount > kMaxSgrsMeshes) {
            SetErr(outError, "Corrupt .sgrs meshCount.");
            return false;
        }

        std::vector<DiskSgrsMesh> diskMeshes;
        std::vector<std::uint32_t> flags(hdr.meshCount);
        const auto readInstances = [&] {
            if (withInstances) return ReadVec(in, outCache.instances, hdr.instanceCount);
            in.seekg(static_cast<std::streamoff>(hdr.instanceCount) * sizeof(SgrsGrassInstance), std::ios::cur);
            return static_cast<bool>(in);
        };
        const auto readVertices = [&] {
            if (hdr.version == kSgrsVersion) return ReadVec(in, outCache.vertices, hdr.vertexCount);
            std::vector<VertexV1> old;
            if (!ReadVec(in, old, hdr.vertexCount)) return false;
            for (const auto& v : old)
                outCache.vertices.push_back({{v.pos[0], v.pos[1], v.pos[2]}, v.uvHalf});
            return true;
        };
        if (!ReadVec(in, diskMeshes, hdr.meshCount) ||
            !readVertices() ||
            !ReadVec(in, outCache.indices, hdr.indexCount) ||
            !ReadVec(in, outCache.cells, hdr.cellCount) ||
            !readInstances() ||
            (hdr.version == kSgrsVersion && !ReadVec(in, flags, hdr.meshCount))) {
            SetErr(outError, "Truncated .sgrs binary sections.");
            return false;
        }

        std::string strings;
        if (hdr.stringTableBytes > 0u) {
            strings.resize(hdr.stringTableBytes);
            in.read(strings.data(), static_cast<std::streamsize>(hdr.stringTableBytes));
            if (!in) {
                SetErr(outError, "Truncated .sgrs string table.");
                return false;
            }
        }

        auto getStr = [&](std::uint32_t off, std::uint32_t len, std::string& dst) -> bool {
            if (static_cast<std::size_t>(off) + len > strings.size()) {
                return false;
            }
            dst.assign(strings.data() + off, len);
            return true;
        };

        outCache.meshes.reserve(diskMeshes.size());
        for (const auto& dm : diskMeshes) {
            SgrsMeshRecord m{};
            if (!getStr(dm.nifOffset, dm.nifLength, m.nifPath) ||
                !getStr(dm.diffuseOffset, dm.diffuseLength, m.diffusePath)) {
                SetErr(outError, "Invalid string slice in .sgrs mesh record.");
                return false;
            }
            m.alphaThreshold = dm.alphaThreshold;
            m.boundingRadius = dm.boundingRadius;
            m.vertexOffset = dm.vertexOffset;
            m.vertexCount = dm.vertexCount;
            m.indexOffset = dm.indexOffset;
            m.indexCount = dm.indexCount;
            m.flags = flags[outCache.meshes.size()];
            if (static_cast<std::size_t>(m.vertexOffset) + m.vertexCount > outCache.vertices.size() ||
                static_cast<std::size_t>(m.indexOffset) + m.indexCount > outCache.indices.size()) {
                SetErr(outError, "Out-of-bounds grass mesh slice.");
                return false;
            }
            outCache.meshes.push_back(std::move(m));
        }

        for (const auto& c : outCache.cells) {
            if (static_cast<std::size_t>(c.instanceOffset) + c.instanceCount > hdr.instanceCount) {
                SetErr(outError, "Out-of-bounds grass cell slice.");
                return false;
            }
        }
        return true;
    }
}
