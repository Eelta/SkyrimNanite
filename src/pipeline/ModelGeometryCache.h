#pragma once
#include "core/DagBuilder.h"
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <type_traits>
#include <unordered_map>

namespace snan::pipeline
{
// Texture replacements often leave every vertex intact. A cache belongs to
// one pass of CookWorld with one fixed DagBuildConfig. The complete ordered
// set of shapes matters because the DAG builder locks shared positions.
class ModelGeometryCache
{
    struct Shape
    {
        std::vector<RawVertex> vertices;
        std::vector<uint32_t> indices;
        uint32_t flags;
        bool colors;
    };
    struct Item
    {
        size_t bytes{};
        std::vector<Shape> shapes;
        SnanAsset geometry;
    };
    const size_t limit_;
    size_t held_{};
    std::mutex mutex_;
    std::unordered_map<uint64_t, std::shared_ptr<const Item>> entries_;
    std::deque<uint64_t> order_;

  public:
    explicit ModelGeometryCache(size_t limit) : limit_(limit) {}

    static uint64_t Key(std::span<const RawSubmeshInput> shapes);

    bool Get(uint64_t key, std::span<const RawSubmeshInput> shapes, SnanAsset &asset)
    {
        std::shared_ptr<const Item> found;
        {
            std::lock_guard guard(mutex_);
            const auto it = entries_.find(key);
            if (it == entries_.end()) return false;
            found = it->second;
        }
        // A match on the hash alone must never substitute geometry. In
        // particular, preserve the bit pattern of zero in vertex attributes.
        if (shapes.size() != found->shapes.size()) return false;
        static_assert(std::is_trivially_copyable_v<RawVertex> &&
                      sizeof(RawVertex) == 12 * sizeof(float) + sizeof(uint32_t));
        for (size_t i = 0; i < shapes.size(); ++i)
        {
            const auto &a = shapes[i];
            const auto &b = found->shapes[i];
            if (a.material.flags != b.flags || a.hasVertexColors != b.colors || a.indices != b.indices ||
                a.vertices.size() != b.vertices.size() ||
                (!a.vertices.empty() &&
                 std::memcmp(a.vertices.data(), b.vertices.data(), a.vertices.size() * sizeof(RawVertex)) != 0))
                return false;
        }
        asset = found->geometry;
        asset.materials.reserve(shapes.size());
        for (const auto &s : shapes) asset.materials.push_back(s.material);
        return true;
    }

    // Called after the source-specific SNAN and all its material metadata
    // have been written. Retain only the geometry and the inputs to verify it.
    void Store(uint64_t key, std::vector<RawSubmeshInput> &&shapes, SnanAsset &&asset)
    try
    {
        const auto bytes = [](const auto &v) { return v.capacity() * sizeof(v[0]); };
        size_t cost = sizeof(Item) + 256 + shapes.size() * sizeof(Shape) + bytes(asset.vertices) +
                      bytes(asset.packedTriangles) + bytes(asset.submeshes) + bytes(asset.clusters) +
                      bytes(asset.groups) + bytes(asset.bvhNodes);
        for (const auto &s : shapes) cost += bytes(s.vertices) + bytes(s.indices);
        if (cost > limit_) return;
        auto item = std::make_shared<Item>();
        item->bytes = cost;
        item->shapes.reserve(shapes.size());
        for (auto &s : shapes)
            item->shapes.push_back({std::move(s.vertices), std::move(s.indices), s.material.flags, s.hasVertexColors});
        item->geometry = std::move(asset);
        item->geometry.sourceHash = 0;
        std::vector<SnanMaterialRecord>().swap(item->geometry.materials);

        std::lock_guard guard(mutex_);
        if (entries_.contains(key)) return;
        while (held_ > limit_ - cost)
        {
            const auto oldest = entries_.find(order_.front());
            held_ -= oldest->second->bytes;
            entries_.erase(oldest);
            order_.pop_front();
        }
        order_.push_back(key);
        try { entries_.emplace(key, std::move(item)); }
        catch (...)
        {
            order_.pop_back();
            throw;
        }
        held_ += cost;
    }
    catch (const std::bad_alloc &) {} // The file is complete even without a cache entry.
};
} // namespace snan::pipeline
