#include "viewer/VirtualTerrainPass.h"
#include "viewer/TerrainSelection.h"
#include "viewer/TerrainStreaming.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "pipeline/VirtualTerrainMaterials.h"
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <new>
#include <stdexcept>
#include <string>

namespace snan::viewer {
namespace {
using Microsoft::WRL::ComPtr;
using world::TerrainCluster;
using world::LandSample;
constexpr UINT Invalid = UINT_MAX;
constexpr UINT IndexCount = 8 * 8 * 6;
constexpr std::array<UINT, 14> Commands{IndexCount,0,0,0,0, IndexCount,0,0,0,0, 0,0,1,1};
bool decodeArguments(const std::array<UINT, 14>& args, UINT pages, TerrainStats& stats) noexcept {
    stats.first = args[1];
    stats.rescued = args[6];
    stats.deferred = args[10];
    return args[0] == IndexCount && args[5] == IndexCount &&
           size_t(stats.first) + stats.deferred <= terrain::QueueCapacity(pages) &&
           stats.rescued <= stats.deferred && args[11] == (stats.deferred + 63) / 64;
}

struct Cut {
    DirectX::XMFLOAT2 gridCenter{}, gridFocus{};
    UINT nodes{}, audit{};
    DirectX::XMFLOAT2 auditScale{}, auditCenter{};
    UINT noise{};
    float noiseMean{};
    terrain::Splits splits{};
};
static_assert(sizeof(Cut) == 80);

void check(HRESULT hr, const char* message) {
    if (FAILED(hr)) throw std::runtime_error(message);
}
ComPtr<ID3DBlob> compile(const std::filesystem::path& shader, const terrain::SampleLayout& layout,
                         const char* entry, const char* target, const pipeline::TerrainPaintUsage* paint = nullptr) {
    // A pass owns its shaders and one immutable lattice. Specializing it
    // also removes the second page lookup from a coarse vertex morph.
    const std::string pitch = std::to_string(layout.pitch) + "u";
    const std::string firstCell = std::to_string(layout.firstCell) + "u";
    const std::string rows = std::to_string(layout.samples / layout.pitch) + "u";
    const std::string palette = std::to_string(layout.paletteBase) + "u";
    const std::string layers = paint ? std::to_string(paint->layers) : std::string{};
    D3D_SHADER_MACRO defs[10]{};
    unsigned i = 0;
    if (target[0] == 'c')
        defs[i++] = {std::strcmp(entry, "ReadEdges") == 0 ? "TERRAIN_AUDIT" : "TERRAIN_CULL", "1"};
    else if (paint) {
        defs[i++] = {"TERRAIN_MATERIALS", "1"};
        defs[i++] = {"TERRAIN_PAINT_LAYERS", layers.c_str()};
        if (paint->pairedMaps) defs[i++] = {"TERRAIN_PAIRED_MAPS", "1"};
    }
    if (layout.shared) {
        defs[i++] = {"TERRAIN_ROW_PITCH", pitch.c_str()};
        defs[i++] = {"TERRAIN_FIRST_CELL", firstCell.c_str()};
        defs[i++] = {"TERRAIN_ROWS", rows.c_str()};
    }
    if (layout.paletteBase) defs[i++] = {"TERRAIN_PALETTE_BASE", palette.c_str()};
    if (layout.fineColors) defs[i++] = {"TERRAIN_FINE_COLORS", "1"};
    if (layout.normalXY) defs[i++] = {"TERRAIN_NORMAL_XY", "1"};
    ComPtr<ID3DBlob> code, errors;
    const HRESULT hr = D3DCompileFromFile(shader.c_str(), defs,
        D3D_COMPILE_STANDARD_FILE_INCLUDE, entry, target,
        D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS | D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
    if (FAILED(hr)) throw std::runtime_error(errors ? static_cast<const char*>(errors->GetBufferPointer()) :
                                            "Cannot compile VirtualTerrain.hlsl");
    return code;
}
struct Buffer {
    ComPtr<ID3D11Buffer> buffer;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11UnorderedAccessView> uav;
};
void read(ID3D11DeviceContext* context, ID3D11Buffer* source, void* dst, UINT bytes) {
    if (!bytes) return;
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    D3D11_BUFFER_DESC desc{bytes, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0, 0};
    ComPtr<ID3D11Buffer> staging;
    check(device->CreateBuffer(&desc, nullptr, &staging), "Terrain staging buffer");
    const D3D11_BOX copy{0,0,0,bytes,1,1};
    context->CopySubresourceRegion(staging.Get(), 0, 0, 0, 0, source, 0, &copy);
    D3D11_MAPPED_SUBRESOURCE mapped{};
    check(context->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &mapped), "Terrain readback");
    std::memcpy(dst, mapped.pData, bytes);
    context->Unmap(staging.Get(), 0);
}
} // namespace

struct VirtualTerrainPass::State {
    TerrainGrid geometry;
    Buffer nodes, children, cells, coarse, slots, fine, visible, deferred, args, indirect, constants, indices;
    Buffer paint, water, joins;
    terrain::SampleLayout layout;
    pipeline::TerrainPaintUsage paintUsage;
    std::vector<world::NativeTerrainHeight> nativeEdges;
    world::TerrainStitches stitches, uploaded;
    bool clipJoins{};
    std::vector<std::vector<char>> paintPages;
    ComPtr<ID3D11ShaderResourceView> colorMap, normalMap, normalBytes, diffuse, normals;
    UINT noise{};
    float noiseMean{};
    ComPtr<ID3D11ComputeShader> select, rescue;
    ComPtr<ID3D11ComputeShader> audit;
    std::filesystem::path shader;
    ComPtr<ID3D11VertexShader> vs, joinVs;
    ComPtr<ID3D11PixelShader> ps, materialPs, joinPs, joinMaterialPs;
    ComPtr<ID3D11RasterizerState> raster;
    ComPtr<ID3D11SamplerState> sampler;
    std::vector<UINT> cellPage, slot;
    std::vector<std::uint8_t> detailedPages;
    struct DistantPage { int x, y; UINT index; };
    std::vector<DistantPage> distantPages;
    terrain::PagePool<terrain::MaxPages, 0> finePool;
    std::vector<UINT> fineSource;
    std::vector<terrain::FinePage> finePages;
    std::vector<terrain::FineCodes> fineCodes;
    terrain::PagePool<terrain::PaintPages, 16> paintPool;
    std::vector<pipeline::TerrainPaint> paintScratch;
    world::LandCoord lastEye{INT_MAX, INT_MAX};
    std::optional<world::LandCoord> lastGrid;
    float lastSplit{};
    TerrainStats stats;
    bool slotsDirty = true;
    bool ready{};

    using Clock = std::chrono::steady_clock;
    struct Times { double mainThread, mainGpu, terrainThread, terrainGpu; };
    std::unique_ptr<Times[]> history;
    struct Sample {
        std::array<ComPtr<ID3D11Query>, 2> start;
        ComPtr<ID3D11Buffer> arguments;
        TerrainStats submitted;
        uint64_t frame = UINT64_MAX;
        Clock::time_point cpu, phase;
        double cpuMs{}, terrainMs{}, checkMs{};
        unsigned phases{};
        bool failed{};
    };
    std::array<Sample, kQueryRingSize> samples;
    Sample* current{};
    TerrainTimings timings;
    double nextCheckMs{};
    unsigned warmup{}, target{};
    bool delivered{};

    void make(ID3D11Device* device, Buffer& b, UINT bytes, UINT bind,
              const void* data = nullptr, UINT stride = 0u, UINT misc = 0u) {
        D3D11_BUFFER_DESC d{bytes, data ? D3D11_USAGE_IMMUTABLE : D3D11_USAGE_DEFAULT, bind, 0,
                            stride ? UINT(D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) : misc, stride};
        D3D11_SUBRESOURCE_DATA init{data, 0, 0};
        check(device->CreateBuffer(&d, data ? &init : nullptr, &b.buffer), "Terrain buffer");
        stats.gpuBytes += bytes;
        if (bind & D3D11_BIND_SHADER_RESOURCE) {
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            if (!stride) {
                view.Format = DXGI_FORMAT_R32_TYPELESS;
                view.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
                view.BufferEx.NumElements = bytes / 4;
                view.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
            }
            check(device->CreateShaderResourceView(b.buffer.Get(), stride ? nullptr : &view, &b.srv), "Terrain SRV");
        }
        if (bind & D3D11_BIND_UNORDERED_ACCESS) {
            D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
            u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
            u.Format = stride ? DXGI_FORMAT_UNKNOWN : DXGI_FORMAT_R32_TYPELESS;
            u.Buffer.NumElements = bytes / (stride ? stride : 4u);
            u.Buffer.Flags = stride ? 0u : UINT(D3D11_BUFFER_UAV_FLAG_RAW);
            check(device->CreateUnorderedAccessView(b.buffer.Get(), &u, &b.uav), "Terrain UAV");
        }
    }

    std::array<ID3D11ShaderResourceView*, 7> vertexInputs() const noexcept {
        return {visible.srv.Get(), cells.srv.Get(), coarse.srv.Get(), slots.srv.Get(),
                fine.srv.Get(), joins.srv.Get(), normalBytes.Get()};
    }

    void prepare(ID3D11Device* device, const std::filesystem::path& folder, const world::VirtualTerrain& terrain) {
        constexpr UINT input = D3D11_BIND_SHADER_RESOURCE, output = D3D11_BIND_UNORDERED_ACCESS;
        constexpr UINT draw = D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS;
        const UINT count = UINT(terrain.pages.size());
        cellPage.resize(256 * 256, Invalid);
        slot.resize(count, Invalid);
        for (UINT i = 0; i < count; ++i) {
            const auto& page = terrain.pages[i];
            cellPage[(page.y + 128) * 256 + page.x + 128] = i;
        }
        const auto resident = terrain::PackCoarsePages(terrain.pages);
        layout = resident.layout;
        const bool textured = std::filesystem::exists(folder / "world.svm");
        {
            UINT support = 0;
            const bool canShare = layout.shared && textured &&
                SUCCEEDED(device->CheckFormatSupport(DXGI_FORMAT_R8G8_SINT, &support)) &&
                (support & D3D11_FORMAT_SUPPORT_SHADER_LOAD);
            const auto upload = [&](const auto& packed) {
                layout.paletteBase = (layout.samples + 1) / 2;
                make(device, coarse, UINT(packed.size() * sizeof(packed.front())), input, packed.data(), 0,
                     D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
            };
            if (const auto colors = canShare ? terrain::PackCoarseColors(resident.samples) :
                                             std::vector<UINT>{}; !colors.empty()) {
                layout.normalXY = true;
                upload(colors);
            } else if (const auto pairs = terrain::PackCoarsePalette(resident.samples); !pairs.empty()) {
                upload(pairs);
            } else {
                make(device, coarse, UINT(resident.samples.size() * sizeof(LandSample)), input,
                     resident.samples.data(), sizeof(LandSample));
            }
        }
        auto selection = terrain::DrawClusters(terrain, cellPage);
        detailedPages = std::move(selection.detailedPages);
        for (UINT i = 0; i < count; ++i) {
            if (detailedPages[i] <= terrain::LocalGrade) continue;
            const auto& page = terrain.pages[i];
            distantPages.push_back({page.x, page.y, i});
        }
        make(device, nodes, UINT(selection.nodes.size() * sizeof(TerrainCluster)), input, selection.nodes.data(), sizeof(TerrainCluster));
        constexpr UINT childStride = sizeof(terrain::ChildHeights);
        make(device, children, UINT(selection.children.size() * childStride), input, selection.children.data(), childStride);
        make(device, slots, count * sizeof(UINT), input, nullptr, sizeof(UINT));
        // Both draws consume the same origin/flags buffer. Only deferred
        // candidates need the third word for the fresh depth test.
        const UINT capacity = terrain::QueueCapacity(count);
        constexpr UINT drawStride = 2 * sizeof(UINT);
        make(device, visible, capacity * drawStride, input | output, nullptr, drawStride);
        make(device, deferred, capacity * sizeof(TerrainCluster), output, nullptr, sizeof(TerrainCluster));
        make(device, args, sizeof(Commands), output, nullptr, 0, draw | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
        make(device, indirect, 12, 0, nullptr, 0, draw);
        make(device, constants, sizeof(Cut), D3D11_BIND_CONSTANT_BUFFER);
        // One diagonal at every level. When odd rows/columns collapse,
        // each 2x2 block has exactly the two parent triangles remaining.
        std::array<std::uint16_t, IndexCount> pattern{};
        unsigned k = 0;
        for (unsigned y = 0; y < 8; ++y) for (unsigned x = 0; x < 8; ++x) {
            const auto a = y * 9 + x;
            for (const auto j : {0u, 1u, 10u, 0u, 10u, 9u}) pattern[k++] = std::uint16_t(a + j);
        }
        make(device, indices, sizeof(pattern), D3D11_BIND_INDEX_BUFFER, pattern.data());

        if (!textured) return;
        auto data = pipeline::LoadTerrainMaterials(folder, terrain, &paintUsage);
        const auto& materials = data.pages;
        nativeEdges = std::move(data.nativeEdges);
        if (!nativeEdges.empty())
            make(device, joins, sizeof(stitches.segments), input, nullptr, sizeof(world::TerrainStitch));
        noise = data.noise;
        noiseMean = data.noiseMean;
        diffuse = data.diffuse.UploadToD3D11TextureArrays(device)[0];
        normals = data.normal.UploadToD3D11TextureArrays(device)[0];
        stats.gpuBytes += data.diffuse.TexelBytes() + data.normal.TexelBytes();
        make(device, paint, UINT(sizeof(pipeline::TerrainPaint)) * std::min(terrain::PaintPages, count), input, nullptr, 8);
        // LoadTerrainMaterials verifies the color and snow at every shared
        // texel. Use the same lattice as the coarse normals when it fits.
        // Sparse worlds keep independent tiles and texel-center addressing.
        constexpr UINT perRow = 128;
        const UINT width = layout.shared ? layout.pitch : perRow * 17;
        const UINT height = layout.shared ? layout.samples / width : ((count + perRow - 1) / perRow) * 17;
        std::vector<UINT> colors(width * height);
        std::vector<std::array<std::int8_t, 2>> xy(width * height);
        // Per page, retain the local plane and the highest potential
        // shoreline across its eight neighbours. A uniform neighbourhood
        // never needs the extra pixel shader fetches, even at corners.
        struct Bank { float local, highest; };
        std::vector<Bank> planes(count);
        for (UINT i = 0; i < count; ++i) {
            const UINT first = layout.First(i, terrain.pages[i]);
            const UINT base = layout.shared ? first : (i / perRow) * 17 * width + (i % perRow) * 17;
            for (UINT y = 0; y < 17; ++y) for (UINT x = 0; x < 17; ++x) {
                const UINT dst = base + y * width + x;
                colors[dst] = materials[i].color[y * 17 + x];
                const auto& n = resident.samples[first + y * layout.pitch + x].normal;
                xy[dst] = {n[0], n[1]};
            }
            const float local = materials[i].water;
            float highest = pipeline::NoTerrainWater;
            const auto& page = terrain.pages[i];
            for (int dy = -1; dy <= 1; ++dy) for (int dx = -1; dx <= 1; ++dx) {
                const auto x = page.x + world::TerrainCellBias + dx;
                const auto y = page.y + world::TerrainCellBias + dy;
                if (x < 0 || y < 0 || x >= world::TerrainCells || y >= world::TerrainCells) continue;
                const UINT neighbour = cellPage[y * world::TerrainCells + x];
                if (neighbour == Invalid || materials[neighbour].water == local) continue;
                highest = std::max(highest, std::max(local, materials[neighbour].water));
            }
            planes[i] = {local, highest};
        }
        make(device, water, count * sizeof(Bank), input, planes.data(), sizeof(Bank));
        const auto map = [&](auto& view, DXGI_FORMAT format, const void* bytes, UINT stride, bool share = false) {
            const auto storage = share ? DXGI_FORMAT_R8G8_TYPELESS : format;
            const D3D11_TEXTURE2D_DESC d{width, height, 1, 1, storage, {1,0}, D3D11_USAGE_IMMUTABLE, input, 0, 0};
            const D3D11_SUBRESOURCE_DATA init{bytes, width * stride, 0};
            ComPtr<ID3D11Texture2D> texture;
            check(device->CreateTexture2D(&d, &init, &texture), "Terrain surface map");
            D3D11_SHADER_RESOURCE_VIEW_DESC srv{format, D3D11_SRV_DIMENSION_TEXTURE2D};
            srv.Texture2D.MipLevels = 1;
            check(device->CreateShaderResourceView(texture.Get(), &srv, &view), "Terrain surface SRV");
            if (share) {
                // SNORM filtering maps both -128 and -127 to -1. Signed integer
                // vertex reads retain the original bytes, even at that limit.
                srv.Format = DXGI_FORMAT_R8G8_SINT;
                check(device->CreateShaderResourceView(texture.Get(), &srv, &normalBytes), "Terrain normal bytes");
            }
            stats.gpuBytes += size_t(width) * height * stride;
        };
        map(colorMap, DXGI_FORMAT_R8G8B8A8_UNORM, colors.data(), 4);
        map(normalMap, DXGI_FORMAT_R8G8_SNORM, xy.data(), 2, layout.normalXY);
        // Color, shoreline and normals now live on the device. Only
        // compressed splat weights and palettes stream after upload.
        paintScratch.resize(terrain::UploadPages);
        paintPages.reserve(count);
        for (auto& page : data.pages) paintPages.push_back(std::move(page.detail));
    }

    void prepareStreaming(ID3D11Device* device, std::span<const world::TerrainPage> pages) {
        constexpr UINT input = D3D11_BIND_SHADER_RESOURCE;
        const UINT count = std::min(terrain::MaxPages, UINT(pages.size()));
        const auto order = terrain::RowPages(cellPage, UINT(pages.size()), fineSource);
        auto packed = terrain::PackFineColors(pages, order);
        layout.fineColors = !packed.codes.empty();
        if (layout.fineColors) {
            fineCodes = std::move(packed.codes);
            // Retain only the 256x256 index on the CPU. The GPU can
            // address the appended colors with the same resource slot.
            auto lookup = cellPage;
            lookup.insert(lookup.end(), packed.colors.begin(), packed.colors.end());
            make(device, cells, UINT(lookup.size() * sizeof(UINT)), input, lookup.data(), sizeof(UINT));
            make(device, fine, count * UINT(sizeof(terrain::FineCodes)), input, nullptr, sizeof(terrain::FinePair));
        } else {
            finePages.reserve(pages.size());
            for (const auto i : order) terrain::PackFinePage(pages[i], finePages.emplace_back());
            make(device, cells, UINT(cellPage.size() * sizeof(UINT)), input, cellPage.data(), sizeof(UINT));
            make(device, fine, count * UINT(sizeof(terrain::FinePage)), input, nullptr, sizeof(LandSample));
        }
    }

    bool stream(ID3D11DeviceContext* context, const DirectX::XMFLOAT3& camera,
                const TerrainView& view, const Cut& cut) noexcept {
        stats.uploaded = stats.paintUploaded = 0;
        if (!(std::abs(camera.x) < 1e7f && std::abs(camera.y) < 1e7f)) return false;
        const world::LandCoord eye{int(std::floor(camera.x / 4096)), int(std::floor(camera.y / 4096))};
        // All split radii grow monotonically with the first one.
        // The previous window still covers the entire eye cell at a
        // shorter focal length. Keep it until either center moves.
        if (eye == lastEye && lastGrid == view.grid && cut.splits[0] <= lastSplit) return true;
        const auto limits = terrain::PageLimits(cut.splits);
        lastEye = {INT_MAX, INT_MAX};
        finePool.reset();
        paintPool.reset();
        const auto include = [&](world::LandCoord center, int radius, bool grid) {
            for (int y = center.second - radius; y <= center.second + radius; ++y)
                for (int x = center.first - radius; x <= center.first + radius; ++x) {
                    if (x < -128 || x >= 128 || y < -128 || y >= 128) continue;
                    const UINT i = cellPage[(y + 128) * 256 + x + 128];
                    if (i == Invalid) continue;
                    const int d2 = terrain::CellDistanceSq(x - center.first, y - center.second);
                    if (grid || d2 <= limits[detailedPages[i]]) finePool.request(i, slot);
                    if (!grid && !paintPages.empty() && d2 <= terrain::PaintCells * terrain::PaintCells)
                        paintPool.request(i, slot);
                }
        };
        // Paint keeps its own range even when the nearest split shrinks.
        // The native grid can be arbitrarily far from the eye after travel.
        const int local = int(terrain::PageRadius(cut.splits[terrain::LocalGrade]));
        const int radius = (paintPages.empty() ? local : std::max(local, terrain::PaintCells)) + 1;
        include(eye, radius, false);
        // Only rare high-error pages can extend beyond the local square.
        // Exclude pages already visited so each eye request counts once.
        if (limits.back() > limits[terrain::LocalGrade]) {
            for (const auto& [x, y, i] : distantPages) {
                const int dx = x - eye.first, dy = y - eye.second;
                if (std::abs(dx) <= radius && std::abs(dy) <= radius) continue;
                if (terrain::CellDistanceSq(dx, dy) <= limits[detailedPages[i]]) finePool.request(i, slot);
            }
        }
        if (view.grid) include(*view.grid, terrain::GridCells, true);
        if (paintPool.count || finePool.count) slotsDirty = true;
        const auto write = [context](ID3D11Buffer* buffer) {
            return [context, buffer]<class T>(UINT dst, std::span<T> pages) {
                const UINT begin = dst * UINT(sizeof(T));
                const D3D11_BOX box{begin, 0, 0, begin + UINT(pages.size_bytes()), 1, 1};
                context->UpdateSubresource(buffer, 0, &box, pages.data(), 0, 0);
            };
        };
        const auto decode = [&](UINT i, UINT offset) {
            return paintScratch[offset].Decode(paintPages[i]) ? offset : Invalid;
        };
        if (!paintPool.fill(slot, stats.paintUploaded, std::span(paintScratch), decode, write(paint.buffer.Get())))
            return false;
        const auto source = [&](UINT i, UINT) { return fineSource[i]; };
        const auto upload = [&](const auto& pages) {
            return finePool.fill(slot, stats.uploaded, std::span(pages), source, write(fine.buffer.Get()));
        };
        if (!(layout.fineColors ? upload(fineCodes) : upload(finePages))) return false;
        stats.resident = finePool.resident;
        stats.paintResident = paintPool.resident;
        // Publish both halves together. Re-publish after a failed paint
        // decode too, even if a later request finds every page resident.
        if (slotsDirty) {
            context->UpdateSubresource(slots.buffer.Get(), 0, nullptr, slot.data(), 0, 0);
            slotsDirty = false;
        }
        lastEye = eye;
        lastGrid = view.grid;
        lastSplit = cut.splits[0];
        return true;
    }
};

VirtualTerrainPass::VirtualTerrainPass() : state_(std::make_unique<State>()) {}
VirtualTerrainPass::~VirtualTerrainPass() = default;
const TerrainGrid& VirtualTerrainPass::Data() const noexcept { return state_->geometry; }
std::span<const world::NativeTerrainHeight> VirtualTerrainPass::NativeEdges() const noexcept { return state_->nativeEdges; }
bool VirtualTerrainPass::HasMaterials() const noexcept { return !state_->paintPages.empty(); }

bool VirtualTerrainPass::PrepareBoundary(const world::TerrainBoundary& boundary, float& maxError) noexcept {
    auto& s = *state_;
    return HasMaterials() && boundary.Matches(s.geometry.pages, s.cellPage, maxError, s.nativeEdges, &s.stitches);
}

bool VirtualTerrainPass::DrewStitches() const noexcept { return state_->stats.stitches != 0; }
VirtualTerrainPass::Uploads VirtualTerrainPass::LastUploads() const noexcept {
    return {state_->stats.uploaded, state_->stats.paintUploaded};
}

std::optional<TerrainTimings> VirtualTerrainPass::Benchmark(ID3D11Device* device, UINT run,
                                                           unsigned warmup, unsigned count, double checkMs) noexcept {
    auto& s = *state_;
    if (s.timings.run != run) {
        s.timings = {.run = run, .gpuBytes = s.stats.gpuBytes};
        s.delivered = false;
        s.warmup = warmup;
        s.target = 0;
        s.current = nullptr;
        for (auto& sample : s.samples) sample.frame = UINT64_MAX;
        s.history.reset();
        if (device && run && count) {
            const D3D11_QUERY_DESC desc{D3D11_QUERY_TIMESTAMP, 0};
            for (auto& sample : s.samples) for (auto& query : sample.start)
                if (!query && FAILED(device->CreateQuery(&desc, &query))) return {};
            s.history.reset(new (std::nothrow) State::Times[count]);
            if (!s.history) return {};
            // One optional copy per query slot. Keep timing even if the
            // driver cannot allocate the auxiliary command readback.
            const D3D11_BUFFER_DESC staging{UINT(sizeof(Commands)), D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ};
            for (auto& sample : s.samples) {
                if (!sample.arguments && FAILED(device->CreateBuffer(&staging, nullptr, &sample.arguments))) continue;
                s.timings.stagingBytes += staging.ByteWidth;
            }
            s.target = count;
        } else {
            for (auto& sample : s.samples) sample.arguments.Reset();
        }
    }
    // Store this frame's check with the same query-ring entry as its
    // submission. Warmup, disjoint and failed frames drop all three times.
    s.nextCheckMs = checkMs;
    if (!s.target || s.delivered || s.timings.samples < s.target) return {};
    s.delivered = true;
    auto result = s.timings;
    result.mainCpuMs /= result.samples;
    result.mainGpuMs /= result.samples;
    result.terrainCpuMs /= result.samples;
    result.terrainGpuMs /= result.samples;
    result.terrainCheckMs /= result.samples;
    // Rank once, outside all timed intervals. Match the viewer's zero-based
    // median and p95 indices, including for short diagnostic captures.
    const auto distribution = [&](double State::Times::*field) {
        const std::span frames(s.history.get(), result.samples);
        std::ranges::sort(frames, {}, field);
        return TerrainTimings::Distribution{frames[frames.size()/2].*field,
            frames[(frames.size()-1)*95/100].*field, frames.back().*field};
    };
    result.mainThread = distribution(&State::Times::mainThread);
    result.mainGpu = distribution(&State::Times::mainGpu);
    result.terrainThread = distribution(&State::Times::terrainThread);
    result.terrainGpu = distribution(&State::Times::terrainGpu);
    s.history.reset();
    return result;
}

bool VirtualTerrainPass::BeginSample(uint64_t frame) noexcept {
    auto& s = *state_;
    if (s.timings.samples >= s.target) return false;
    auto& sample = s.samples[frame % kQueryRingSize];
    sample.frame = frame;
    sample.cpu = State::Clock::now();
    sample.terrainMs = 0;
    sample.checkMs = s.nextCheckMs;
    sample.phases = 0;
    sample.failed = false;
    s.current = &sample;
    return true;
}
void VirtualTerrainPass::BeginPhase(ID3D11DeviceContext* context, bool rescue) noexcept {
    auto& sample = *state_->current;
    sample.phase = State::Clock::now();
    context->End(sample.start[rescue ? 1 : 0].Get());
}
void VirtualTerrainPass::EndPhase(bool drawn) noexcept {
    auto& sample = *state_->current;
    sample.terrainMs += std::chrono::duration<double, std::milli>(State::Clock::now() - sample.phase).count();
    ++sample.phases;
    sample.failed |= !drawn;
}
void VirtualTerrainPass::EndSample(ID3D11DeviceContext* context) noexcept {
    auto& s = *state_;
    auto& sample = *s.current;
    sample.cpuMs = std::chrono::duration<double, std::milli>(State::Clock::now() - sample.cpu).count();
    s.current = nullptr;
    // Stamp 9 is already in the queue. Copy after the final draw so both
    // phase counts belong to this frame even when resolution runs late.
    if (sample.phases && !sample.failed) {
        sample.submitted = s.stats;
        if (sample.arguments) context->CopyResource(sample.arguments.Get(), s.args.buffer.Get());
    }
}

void VirtualTerrainPass::ResolveSample(ID3D11DeviceContext* context, uint64_t frame, UINT64 frequency,
                                       const std::array<UINT64, 10>& stamps) noexcept {
    auto& s = *state_;
    auto& sample = s.samples[frame % kQueryRingSize];
    auto& r = s.timings;
    if (sample.frame != frame || r.samples >= s.target) return;
    sample.frame = UINT64_MAX;
    if (sample.failed || !frequency) { ++r.rejected; return; }
    // Reuse the renderer's completed disjoint clock and phase ends. The
    // new queries go just after object work, inside the same intervals.
    UINT64 elapsed{};
    for (unsigned i = 0; i < sample.phases; ++i) {
        UINT64 start{};
        const unsigned end = i ? 5 : 2;
        if (context->GetData(sample.start[i].Get(), &start, sizeof(start), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK ||
            start < stamps[end-1] || start > stamps[end]) { ++r.rejected; return; }
        elapsed += stamps[end] - start;
    }
    if (s.warmup) { --s.warmup; return; }
    ++r.samples;
    r.drawn += sample.phases != 0;
    const double ms = 1000.0 / double(frequency);
    r.mainGpuMs += double(stamps.back() - stamps.front()) * ms;
    r.terrainGpuMs += double(elapsed) * ms;
    r.mainCpuMs += sample.cpuMs;
    r.terrainCpuMs += sample.terrainMs;
    r.terrainCheckMs += sample.checkMs;
    s.history[r.samples - 1] = {sample.cpuMs, double(stamps.back() - stamps.front()) * ms,
                                sample.terrainMs + sample.checkMs, double(elapsed) * ms};
    if (!sample.phases) return;
    auto& stats = sample.submitted;
    r.peakResident = std::max(r.peakResident, stats.resident);
    r.peakPaint = std::max(r.peakPaint, stats.paintResident);
    r.uploads += stats.uploaded;
    r.paintUploads += stats.paintUploaded;

    // The copy follows the last timestamp. A valid timing does not
    // guarantee the copy has finished. Never wait, flush or infer a zero.
    D3D11_MAPPED_SUBRESOURCE mapped{};
    if (!sample.arguments || context->Map(sample.arguments.Get(), 0, D3D11_MAP_READ,
                                          D3D11_MAP_FLAG_DO_NOT_WAIT, &mapped) != S_OK) return;
    std::array<UINT, 14> args;
    std::memcpy(args.data(), mapped.pData, sizeof(args));
    context->Unmap(sample.arguments.Get(), 0);
    if (!decodeArguments(args, UINT(s.geometry.pages.size()), stats)) return;
    ++r.readbacks;
    r.triangles += stats.triangles();
    r.peakTriangles = std::max(r.peakTriangles, stats.triangles());
    r.rescued += stats.rescued;
    r.stitches += stats.stitches;
}

void VirtualTerrainPass::ReloadShaders(ID3D11Device* device) {
    // Retain all the old stages until every replacement has compiled and
    // the driver has accepted it. Reloading never evicts resident pages.
    auto& s = *state_;
    const auto& path = s.shader;
    ComPtr<ID3D11ComputeShader> select, rescue;
    ComPtr<ID3D11VertexShader> vs, joinVs;
    auto code = compile(path, s.layout, "SelectTerrainGrades", "cs_5_0");
    check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &select), "Terrain selection");
    code = compile(path, s.layout, "RescueTerrain", "cs_5_0");
    check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &rescue), "Terrain rescue");
    code = compile(path, s.layout, s.layout.normalXY ? "VSTerrainXY" : "VSTerrain", "vs_5_0");
    check(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &vs), "Terrain VS");
    if (!s.nativeEdges.empty()) {
        code = compile(path, s.layout, "VSJoin", "vs_5_0");
        check(device->CreateVertexShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &joinVs), "Terrain join VS");
    }
    const auto pixel = [&](const char* entry) {
        auto blob = compile(path, s.layout, entry, "ps_5_0", HasMaterials() ? &s.paintUsage : nullptr);
        ComPtr<ID3D11PixelShader> shader;
        check(device->CreatePixelShader(blob->GetBufferPointer(), blob->GetBufferSize(), nullptr, &shader), entry);
        return shader;
    };
    auto ps = pixel("PSTerrain");
    ComPtr<ID3D11PixelShader> materialPs, joinPs, joinMaterialPs;
    if (HasMaterials()) materialPs = pixel("PSTerrainNative");
    if (joinVs) {
        joinPs = pixel("PSJoin");
        joinMaterialPs = pixel("PSJoinNative");
    }
    s.select = std::move(select);
    s.rescue = std::move(rescue);
    s.vs = std::move(vs);
    s.joinVs = std::move(joinVs);
    s.ps = std::move(ps);
    s.materialPs = std::move(materialPs);
    s.joinPs = std::move(joinPs);
    s.joinMaterialPs = std::move(joinMaterialPs);
    s.audit.Reset();
}

std::unique_ptr<VirtualTerrainPass> VirtualTerrainPass::Load(ID3D11Device* device, const std::filesystem::path& shaderDir,
    const std::filesystem::path& file, UINT worldId, std::uint64_t order) {
    if (!device) throw std::invalid_argument("No device for virtual terrain");
    auto pass = std::unique_ptr<VirtualTerrainPass>(new VirtualTerrainPass());
    auto& s = *pass->state_;
    {
        const auto data = world::LoadVirtualTerrain(file, worldId, order);
        s.prepare(device, file.parent_path(), data);
        // Allocate the streaming copy after the temporary atlases and
        // coarse grids have been released. No repacking on grid changes.
        s.geometry.world = data.world;
        s.geometry.order = data.order;
        s.geometry.clusterCount = data.clusters.size();
        s.geometry.pages.reserve(data.pages.size());
        for (const auto& page : data.pages) s.geometry.pages.emplace_back(page);
        s.prepareStreaming(device, data.pages);
    }
    s.shader = shaderDir / "VirtualTerrain.hlsl";
    pass->ReloadShaders(device);
    D3D11_RASTERIZER_DESC r{};
    r.FillMode = D3D11_FILL_SOLID;
    r.CullMode = D3D11_CULL_NONE;
    r.DepthClipEnable = TRUE;
    check(device->CreateRasterizerState(&r, &s.raster), "Terrain rasterizer");
    D3D11_SAMPLER_DESC desc{};
    desc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    desc.AddressU = desc.AddressV = desc.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
    desc.MaxAnisotropy = 1;
    desc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    desc.MaxLOD = D3D11_FLOAT32_MAX;
    check(device->CreateSamplerState(&desc, &s.sampler), "Terrain sampler");
    return pass;
}

bool VirtualTerrainPass::Draw(ID3D11DeviceContext* context, bool rescue, ID3D11ShaderResourceView* pyramid,
    ID3D11RenderTargetView* const* rtvs, unsigned count, ID3D11DepthStencilView* dsv, ID3D11DepthStencilState* depthState,
    const D3D11_VIEWPORT& viewport, ID3D11Buffer* frameCb, const NaniteFrameConstants& frame,
    const TerrainLighting::Binding& lighting) noexcept {
    auto& s = *state_;
    if (!rescue) s.ready = false;
    // Local PBR merge: the fork's native-lighting material path binds a sixth
    // private PBR render target (t6 in NativeSurface.hlsli). PSTerrainNative /
    // PSJoinNative still write SV_Target0..4; the extra target stays cleared,
    // which disables PBR for terrain and keeps the legacy highlight fallback.
    const bool material = (count == 5 || count == 6) && s.materialPs;
    if (!context || !frame.reverseZ || !frameCb || !dsv || !depthState || !rtvs || !count || (count > 2 && !material) ||
        std::find(rtvs, rtvs + count, nullptr) != rtvs + count || (rescue && !s.ready)) return false;
    if (!rescue) {
        Cut cut;
        if (view_.grid) {
            const auto [x, y] = *view_.grid;
            if (x < -128 || x >= 128 || y < -128 || y >= 128) return false;
            cut.gridCenter = {float(x * 4096 + 2048), float(y * 4096 + 2048)};
            cut.gridFocus = {
                std::clamp(frame.cameraPos.x, cut.gridCenter.x - 4863.f, cut.gridCenter.x + 4863.f),
                std::clamp(frame.cameraPos.y, cut.gridCenter.y - 4863.f, cut.gridCenter.y + 4863.f)};
        }
        const float focal = std::abs(frame.projY) * frame.screenHeight * 0.5f;
        // A regular sample is at most 1.6 times the pixel control at
        // the first split. Compute all longer ranges once per view.
        const float firstSplit = std::clamp(80.f * focal / frame.errorThresholdPx, 8192.f, terrain::MaxSplit);
        if (!std::isfinite(firstSplit)) return false;
        cut.splits = terrain::SplitDistances(firstSplit);
        if (!s.stream(context, frame.cameraPos, view_, cut)) return false;
        cut.nodes = UINT(s.geometry.clusterCount);
        cut.noise = s.noise | (view_.albedoOnly ? 0x80000000u : 0u) |
                    (view_.enbMaterial && !material ? 0x40000000u : 0u) | (view_.grid ? 0x20000000u : 0u);
        cut.noiseMean = s.noiseMean;
        s.stats.firstSplit = firstSplit;
        s.stats.stitches = view_.grid == s.stitches.center ? s.stitches.count : 0;
        if (s.stats.stitches) {
            const auto first = s.stitches.segments.begin(), end = first + s.stats.stitches;
            if (s.uploaded.count != s.stats.stitches || !std::equal(first, end, s.uploaded.segments.begin())) {
                const UINT size = s.stats.stitches * UINT(sizeof(world::TerrainStitch));
                const D3D11_BOX region{0, 0, 0, size, 1, 1};
                context->UpdateSubresource(s.joins.buffer.Get(), 0, &region, s.stitches.segments.data(), 0, 0);
                std::copy(first, end, s.uploaded.segments.begin());
                s.uploaded.count = s.stats.stitches;
                // Only a sign change needs the pixel half-plane test. Check
                // once per upload, using the same endpoint ordering as VSJoin.
                s.clipJoins = std::any_of(first, end, [](const world::TerrainStitch& e) {
                    const auto n0 = e.native & 65535u, n1 = e.native >> 16;
                    const auto d0 = e.distant & 65535u, d1 = e.distant >> 16;
                    return (n0 < d0 && n1 > d1) || (n0 > d0 && n1 < d1);
                });
            }
        }
        if (view_.auditHalfWidth > 0) {
            cut.audit = 1;
            cut.auditScale = {1.f / view_.auditHalfWidth, frame.screenWidth / (frame.screenHeight * view_.auditHalfWidth)};
            cut.auditCenter = view_.auditCenter;
        } else if (s.stats.stitches && s.clipJoins) {
            // Reuse the audit transform for projected joins. The top-down
            // audit sees every vertical join edge-on and needs no clipping.
            cut.auditScale = {0.5f * viewport.Width, -0.5f * viewport.Height};
            cut.auditCenter = {viewport.TopLeftX + cut.auditScale.x, viewport.TopLeftY - cut.auditScale.y};
        }
        context->UpdateSubresource(s.constants.buffer.Get(), 0, nullptr, &cut, 0, 0);
        context->UpdateSubresource(s.args.buffer.Get(), 0, nullptr, Commands.data(), 0, 0);
        s.ready = true;
    } else {
        const D3D11_BOX command{44, 0, 0, 56, 1, 1};
        context->CopySubresourceRegion(s.indirect.buffer.Get(), 0, 0, 0, 0, s.args.buffer.Get(), 0, &command);
    }
    ID3D11UnorderedAccessView* outputs[]{s.visible.uav.Get(), s.deferred.uav.Get(), s.args.uav.Get()};
    ID3D11ShaderResourceView* inputs[]{s.nodes.srv.Get(), pyramid, s.children.srv.Get()};
    context->CSSetConstantBuffers(0, 1, &frameCb);
    context->CSSetConstantBuffers(2, 1, s.constants.buffer.GetAddressOf());
    context->CSSetUnorderedAccessViews(0, 3, outputs, nullptr);
    context->CSSetShaderResources(0, 3, inputs);
    context->CSSetShader(rescue ? s.rescue.Get() : s.select.Get(), nullptr, 0);
    if (rescue) context->DispatchIndirect(s.indirect.buffer.Get(), 0);
    else context->Dispatch((UINT(s.geometry.clusterCount) + 63) / 64, 1, 1);
    ID3D11ShaderResourceView* none[7]{};
    ID3D11UnorderedAccessView* noUav[3]{};
    context->CSSetUnorderedAccessViews(0, 3, noUav, nullptr);
    context->CSSetShaderResources(0, 3, none);
    context->CSSetShader(nullptr, nullptr, 0);
    context->OMSetRenderTargets(count, rtvs, dsv);
    context->OMSetDepthStencilState(depthState, 0);
    context->OMSetBlendState(nullptr, nullptr, UINT_MAX);
    context->RSSetState(s.raster.Get());
    context->RSSetViewports(1, &viewport);
    context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context->IASetInputLayout(nullptr);
    context->IASetIndexBuffer(s.indices.buffer.Get(), DXGI_FORMAT_R16_UINT, 0);
    context->VSSetShader(s.vs.Get(), nullptr, 0);
    context->VSSetConstantBuffers(0, 1, &frameCb);
    context->VSSetConstantBuffers(2, 1, s.constants.buffer.GetAddressOf());
    const auto land = s.vertexInputs();
    context->VSSetShaderResources(0, UINT(land.size()), land.data());
    context->PSSetShader(material ? s.materialPs.Get() : s.ps.Get(), nullptr, 0);
    context->PSSetConstantBuffers(0, 1, &frameCb);
    if (HasMaterials()) {
        context->PSSetConstantBuffers(2, 1, s.constants.buffer.GetAddressOf());
        ID3D11ShaderResourceView* atlases[]{s.diffuse.Get(), nullptr, s.normals.Get()};
        ID3D11ShaderResourceView* detail[]{s.paint.srv.Get(), s.colorMap.Get(), s.normalMap.Get(), s.water.srv.Get()};
        context->PSSetShaderResources(1, 3, land.data() + 1);
        context->PSSetShaderResources(10, 3, atlases);
        context->PSSetShaderResources(16, 4, detail);
    }
    context->PSSetSamplers(0, 1, s.sampler.GetAddressOf());
    ID3D11ShaderResourceView* shadows[]{lighting.current, lighting.previous};
    context->PSSetShaderResources(14, 2, shadows);
    context->DrawIndexedInstancedIndirect(s.args.buffer.Get(), rescue ? 20 : 0);
    if (!rescue && s.stats.stitches) {
        context->VSSetShader(s.joinVs.Get(), nullptr, 0);
        if (s.clipJoins)
            context->PSSetShader(material ? s.joinMaterialPs.Get() : s.joinPs.Get(), nullptr, 0);
        context->DrawInstanced(6, s.stats.stitches, 0, 0);
    }
    context->VSSetShaderResources(0, UINT(land.size()), none);
    if (HasMaterials()) {
        context->PSSetShaderResources(1, 3, none);
        context->PSSetShaderResources(10, 3, none);
        context->PSSetShaderResources(16, 4, none);
    }
    context->PSSetShaderResources(14, 2, none);
    context->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0);
    context->OMSetRenderTargets(0, nullptr, nullptr);
    return true;
}

TerrainStats VirtualTerrainPass::Readback(ID3D11DeviceContext* context, std::vector<TerrainCluster>* flatCut) const {
    const auto& s = *state_;
    if (!s.ready) throw std::runtime_error("Terrain pass was not submitted");
    auto stats = s.stats;
    std::array<UINT, 14> args;
    read(context, s.args.buffer.Get(), args.data(), sizeof(args));
    if (!decodeArguments(args, UINT(s.geometry.pages.size()), stats))
        throw std::runtime_error("Invalid terrain indirect arguments");
    if (flatCut) {
        if (stats.deferred || !view_.auditHalfWidth) throw std::logic_error("Need a complete, unculled terrain cut");
        flatCut->resize(stats.first);
        // Flat selection writes the complete patch here at its draw
        // index. ReadEdges still runs the actual vertex shader on visible.
        read(context, s.deferred.buffer.Get(), flatCut->data(), stats.first * sizeof(TerrainCluster));
    }
    return stats;
}
std::vector<world::TerrainStitch> VirtualTerrainPass::ReadStitches(ID3D11DeviceContext* context) const {
    const auto& s = *state_;
    std::vector<world::TerrainStitch> rows(s.stats.stitches);
    if (!rows.empty()) {
        read(context, s.joins.buffer.Get(), rows.data(), UINT(rows.size() * sizeof(rows[0])));
        if (!std::equal(rows.begin(), rows.end(), s.stitches.segments.begin()))
            throw std::runtime_error("Stale terrain stitch buffer");
    }
    return rows;
}

std::vector<VirtualTerrainPass::Edges> VirtualTerrainPass::ReadEdges(ID3D11DeviceContext* context) const {
    auto& s = *state_;
    if (!view_.auditHalfWidth) throw std::logic_error("Terrain edge readback requires an audit view");
    const UINT count = Readback(context).first;
    if (!count) return {};
    ComPtr<ID3D11Device> device;
    context->GetDevice(&device);
    if (!s.audit) {
        const auto code = compile(s.shader, s.layout, "ReadEdges", "cs_5_0");
        check(device->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &s.audit), "Terrain edge audit");
    }
    static_assert(sizeof(Edges) == 36 * 12);
    D3D11_BUFFER_DESC d{UINT(count * sizeof(Edges)), D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                        D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 12};
    Buffer output;
    check(device->CreateBuffer(&d, nullptr, &output.buffer), "Terrain audit output");
    check(device->CreateUnorderedAccessView(output.buffer.Get(), nullptr, &output.uav), "Terrain audit UAV");
    // Frame and cut CBs still belong to the completed standalone terrain pass.
    const auto land = s.vertexInputs();
    ID3D11UnorderedAccessView* outputs[]{output.uav.Get(), s.args.uav.Get()};
    context->CSSetShaderResources(0, UINT(land.size()), land.data());
    context->CSSetUnorderedAccessViews(0, 2, outputs, nullptr);
    context->CSSetShader(s.audit.Get(), nullptr, 0);
    context->Dispatch(std::min(65535u, count), (count + 65534u) / 65535u, 1);
    ID3D11ShaderResourceView* none[7]{};
    ID3D11UnorderedAccessView* noUav[2]{};
    context->CSSetUnorderedAccessViews(0, 2, noUav, nullptr);
    context->CSSetShaderResources(0, UINT(land.size()), none);
    context->CSSetShader(nullptr, nullptr, 0);
    std::vector<Edges> edges(count);
    read(context, output.buffer.Get(), edges.data(), d.ByteWidth);
    return edges;
}
} // namespace snan::viewer
