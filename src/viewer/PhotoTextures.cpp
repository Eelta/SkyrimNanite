#include "viewer/PhotoTextures.h"
#include "pipeline/CityDiffuse.h"
#include <d3dcompiler.h>
#include <algorithm>
#include <bit>
#include <cstring>
#include <format>
#include <map>
#include <optional>
#include <stdexcept>
#include <tuple>

namespace snan::viewer {
namespace {
using Microsoft::WRL::ComPtr;
void check(HRESULT hr, const char* op) {
    if (FAILED(hr)) throw std::runtime_error(std::format("{} failed (0x{:08X})", op, UINT(hr)));
}
constexpr UINT stripes = 16;
static_assert(kPhotoSlots == 8192 && kPhotoBanks == 80);
static_assert(17 + kPhotoBanks <= D3D11_COMMONSHADER_INPUT_RESOURCE_SLOT_COUNT);

// Upload the file's own subresources without recoding color or alpha. The
// normal SATL baker uses DDS_LOADER_IGNORE_SRGB, so both paths read UNORM.
struct Layout {
    DXGI_FORMAT format{};
    UINT width{}, height{}, levels{};
    auto operator<=>(const Layout&) const = default;
    UINT block() const { return format == DXGI_FORMAT_R8G8B8A8_UNORM || format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                                format == DXGI_FORMAT_B8G8R8X8_UNORM ? 1u : 4u; }
    UINT pitch() const {
        if (block() == 1) return width * 4u;
        const auto bytes = format == DXGI_FORMAT_BC1_UNORM || format == DXGI_FORMAT_BC4_UNORM ? 8u : 16u;
        return ((width + 3u) / 4u) * bytes;
    }
    UINT bytes() const { return pitch() * ((height + block() - 1u) / block()); }
    Layout next() const { return {format, std::max(1u, width/2u), std::max(1u, height/2u), levels-1u}; }
};
struct Sheet {
    Layout full, top;
    std::size_t offset{}, bytes{};
};

std::optional<Sheet> inspect(std::span<const std::uint8_t> bytes, std::uint64_t fileSize, UINT demand) {
    auto word = [&](UINT pos) {
        UINT value{};
        std::memcpy(&value, bytes.data() + pos, 4);
        return value;
    };
    if (bytes.size() < 128 || word(0) != 0x20534444 || word(4) != 124 || word(76) != 32 ||
        (word(112) & 0x0020fe00u) || word(24) > 1) return {};
    Layout layout{DXGI_FORMAT_UNKNOWN, word(16), word(12), std::max(1u, word(28))};
    if (!layout.width || !layout.height || std::max(layout.width, layout.height) > 16384 ||
        layout.levels > UINT(std::bit_width(std::max(layout.width, layout.height)))) return {};
    size_t offset = 128;
    if (word(80) & 4) {
        switch (word(84)) {
        case 0x31545844: layout.format = DXGI_FORMAT_BC1_UNORM; break; // DXT1
        case 0x33545844: layout.format = DXGI_FORMAT_BC2_UNORM; break; // DXT3
        case 0x35545844: layout.format = DXGI_FORMAT_BC3_UNORM; break; // DXT5
        case 0x31495441: case 0x55344342: layout.format = DXGI_FORMAT_BC4_UNORM; break;
        case 0x32495441: case 0x55354342: layout.format = DXGI_FORMAT_BC5_UNORM; break;
        case 0x53354342: layout.format = DXGI_FORMAT_BC5_SNORM; break;
        case 0x30315844: { // DX10
            if (bytes.size() < 148 || word(132) != 3 || word(136) & 4 || word(140) != 1) return {};
            offset = 148;
            const auto fmt = static_cast<DXGI_FORMAT>(word(128));
            switch (fmt) {
            case DXGI_FORMAT_BC1_UNORM_SRGB: layout.format = DXGI_FORMAT_BC1_UNORM; break;
            case DXGI_FORMAT_BC2_UNORM_SRGB: layout.format = DXGI_FORMAT_BC2_UNORM; break;
            case DXGI_FORMAT_BC3_UNORM_SRGB: layout.format = DXGI_FORMAT_BC3_UNORM; break;
            case DXGI_FORMAT_BC7_UNORM_SRGB: layout.format = DXGI_FORMAT_BC7_UNORM; break;
            case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: layout.format = DXGI_FORMAT_R8G8B8A8_UNORM; break;
            case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: layout.format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
            case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB: layout.format = DXGI_FORMAT_B8G8R8X8_UNORM; break;
            case DXGI_FORMAT_BC1_UNORM: case DXGI_FORMAT_BC2_UNORM: case DXGI_FORMAT_BC3_UNORM:
            case DXGI_FORMAT_BC4_UNORM: case DXGI_FORMAT_BC5_UNORM: case DXGI_FORMAT_BC5_SNORM: case DXGI_FORMAT_BC7_UNORM:
            case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8X8_UNORM:
                layout.format = fmt; break;
            default: return {};
            }
            break;
        }
        default: return {};
        }
    } else if ((word(80) & 0x40) && word(88) == 32 && word(96) == 0xff00) {
        if (word(92) == 0xff && word(100) == 0xff0000 && word(104) == 0xff000000)
            layout.format = DXGI_FORMAT_R8G8B8A8_UNORM;
        else if (word(92) == 0xff0000 && word(100) == 0xff && (!word(104) || word(104) == 0xff000000))
            layout.format = word(104) ? DXGI_FORMAT_B8G8R8A8_UNORM : DXGI_FORMAT_B8G8R8X8_UNORM;
        else return {};
    } else return {};
    if ((layout.width % layout.block()) || (layout.height % layout.block())) return {};
    Sheet s{layout, layout, offset, 0};
    // The normalized coordinates and their gradients stay unchanged. Only
    // omit levels above the finest measurable footprint. Keep block-aligned
    // first mips so each array can be a standalone D3D11 resource.
    while (s.top.levels > 1) {
        const auto next = s.top.next();
        // A small floor merges disparate tiny allocations into a few arrays
        // and preserves additional high frequencies at glancing angles.
        if (std::min(next.width, next.height) < std::max(64u, demand) || next.width % next.block() ||
            next.height % next.block()) break;
        s.offset += s.top.bytes();
        s.top = next;
    }
    for (Layout m = s.top; m.levels; m = m.next()) s.bytes += m.bytes();
    if (s.offset + s.bytes > fileSize) return {};
    return s;
}

size_t bankCapacity(size_t sliceBytes) {
    return std::clamp<size_t>((256ull << 20) / sliceBytes, 1, 2048);
}
} // namespace

void PhotoCatalog::Add(const pipeline::AtlasUpload& atlas, bool normal) {
    if (paths.empty()) paths.resize(kPhotoSlots);
    const UINT base = normal ? pipeline::kMaxAtlasSlices : 0;
    for (UINT i = 1; i < atlas.Paths().size(); ++i) {
        const UINT id = atlas.DeviceSlice(i);
        if (!id || id >= pipeline::kMaxAtlasSlices || !paths.at(base + id).empty())
            throw std::runtime_error("Ambiguous source texture mapping");
        paths[base + id] = atlas.Paths()[i];
    }
}

void PhotoTextureDraw::Compile(ID3D11Device* device, const std::filesystem::path& shaders, bool gather) {
    for (unsigned a = 0; a != 2; ++a) {
        const D3D_SHADER_MACRO defines[] = {{"NANITE_GBUFFER","1"}, {"NANITE_LIT_MAIN","1"},
            {"NANITE_ALPHA_TEST",a ? "1" : "0"}, {gather ? "PHOTO_GATHER" : "PHOTO_SOURCE","1"}, {}};
        ComPtr<ID3DBlob> code, errors;
        const auto hr = D3DCompileFromFile((shaders / L"NaniteDraw.hlsl").c_str(), defines,
            D3D_COMPILE_STANDARD_FILE_INCLUDE, "PSMain", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS |
            D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors);
        if (FAILED(hr) && errors) throw std::runtime_error(static_cast<const char*>(errors->GetBufferPointer()));
        check(hr, "Compile photo material");
        check(device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr,
                                       ps[a].ReleaseAndGetAddressOf()), "Create photo shader");
    }
}

void PhotoTextureDraw::Bind(ID3D11DeviceContext* ctx) const {
    if (survey) {
        ctx->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr,
                                                      nullptr, 2, 1, survey.GetAddressOf(), nullptr);
    } else {
        ID3D11ShaderResourceView* views[1 + kPhotoBanks]{lookup.Get()};
        for (size_t i = 0; i < banks.size(); ++i) views[1+i] = banks[i].Get();
        ctx->PSSetShaderResources(16, 1 + kPhotoBanks, views);
    }
}
void PhotoTextureDraw::Unbind(ID3D11DeviceContext* ctx) const {
    if (survey) {
        ID3D11UnorderedAccessView* nullUav{};
        ctx->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr,
                                                      nullptr, 2, 1, &nullUav, nullptr);
        ID3D11ShaderResourceView* nullViews[2]{};
        ctx->PSSetShaderResources(16, 2, nullViews);
    } else {
        ID3D11ShaderResourceView* views[1 + kPhotoBanks]{};
        ctx->PSSetShaderResources(16, 1 + kPhotoBanks, views);
    }
}

void PhotoSurvey::Prepare(ID3D11Device* device, const std::filesystem::path& shaders) {
    draw.Compile(device, shaders, true);
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = kPhotoSlots * stripes * sizeof(UINT);
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
    check(device->CreateBuffer(&d, nullptr, requests.ReleaseAndGetAddressOf()), "Create texture survey");
    D3D11_UNORDERED_ACCESS_VIEW_DESC view{};
    view.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    view.Format = DXGI_FORMAT_R32_UINT;
    view.Buffer.NumElements = kPhotoSlots * stripes;
    check(device->CreateUnorderedAccessView(requests.Get(), &view, draw.survey.ReleaseAndGetAddressOf()),
          "Create texture survey UAV");
    d.BindFlags = 0;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    check(device->CreateBuffer(&d, nullptr, readback.ReleaseAndGetAddressOf()), "Create texture readback");
}
void PhotoSurvey::Clear(ID3D11DeviceContext* ctx, UINT width, UINT height) {
    // Hold the nearest solid object at each sample. An alpha-tested canopy
    // must never block a request for the surface visible through its holes.
    ComPtr<ID3D11Device> device;
    ctx->GetDevice(&device);
    D3D11_TEXTURE2D_DESC desc{};
    desc.Width = width;
    desc.Height = height;
    desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
    desc.Format = DXGI_FORMAT_R32_TYPELESS;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_DEPTH_STENCIL;
    ComPtr<ID3D11Texture2D> texture;
    check(device->CreateTexture2D(&desc, nullptr, &texture), "Create photo depth");
    D3D11_DEPTH_STENCIL_VIEW_DESC depth{};
    depth.Format = DXGI_FORMAT_D32_FLOAT;
    depth.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    check(device->CreateDepthStencilView(texture.Get(), &depth, draw.opaqueDSV.ReleaseAndGetAddressOf()),
          "Create photo depth target");
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32_FLOAT;
    view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    view.Texture2D.MipLevels = 1;
    check(device->CreateShaderResourceView(texture.Get(), &view, draw.opaqueDepth.ReleaseAndGetAddressOf()),
          "Expose photo depth");
    ctx->ClearDepthStencilView(draw.opaqueDSV.Get(), D3D11_CLEAR_DEPTH, 0.f, 0);
    const UINT zero[4]{};
    ctx->ClearUnorderedAccessViewUint(draw.survey.Get(), zero);
}
PhotoDemand PhotoSurvey::Read(ID3D11DeviceContext* ctx) const {
    PhotoDemand result{};
    ctx->CopyResource(readback.Get(), requests.Get());
    D3D11_MAPPED_SUBRESOURCE m{};
    check(ctx->Map(readback.Get(), 0, D3D11_MAP_READ, 0, &m), "Read texture survey");
    const auto* words = static_cast<const UINT*>(m.pData);
    for (UINT i = 0; i < stripes * kPhotoSlots; ++i)
        result[i % kPhotoSlots] = std::max(result[i % kPhotoSlots], words[i]);
    ctx->Unmap(readback.Get(), 0);
    return result;
}

void PhotoSources::Build(ID3D11Device* device, const std::filesystem::path& shaders, const PhotoCatalog& catalog,
                         const PhotoDemand& demand, const world::VirtualFileSystem& vfs,
                         std::uint64_t budget, std::stop_token stop) {
    if (!device || requested || catalog.paths.size() != kPhotoSlots || !budget)
        throw std::runtime_error("Invalid photo texture request");
    struct Slice { UINT key; std::vector<std::uint8_t> bytes; };
    std::map<Layout, std::vector<Slice>> groups;
    UINT banks = 0;
    std::array<std::uint8_t, 148> header{};
    report.emplace_back("slot\tkind\tdemand\toriginal\ttop\tmips\tformat\tbytes\tpath");
    // Prioritize sheets with a large projected footprint. A rare format
    // or a tight budget must never make all the other source maps disappear.
    std::vector<UINT> keys;
    for (UINT i = 0; i < kPhotoSlots; ++i) if (demand[i]) keys.push_back(i);
    std::stable_sort(keys.begin(), keys.end(), [&](UINT a, UINT b) { return demand[a] > demand[b]; });
    for (UINT i : keys) {
        if (stop.stop_requested()) throw std::runtime_error("Texture load cancelled");
        ++requested;
        const auto& path = catalog.paths.at(i);
        const bool normal = i >= pipeline::kMaxAtlasSlices;
        const auto* kind = normal ? "normal" : "diffuse";
        std::vector<std::uint8_t> bytes;
        std::optional<Sheet> sheet;
        std::uint64_t size{}, transferred{};
        bool newBank = false;
        const char* reason = "unsupported";
        const auto choose = [&](std::span<const std::uint8_t> head, uint64_t fileSize) -> world::VirtualFileSystem::FileRange {
            sheet = inspect(head, fileSize, demand[i]);
            if (!sheet || (!normal && sheet->top.format == DXGI_FORMAT_BC5_SNORM)) return {};
            const auto& s = *sheet;
            if (s.full.levels == 1 && std::max(s.top.width, s.top.height) > 512 && demand[i] < 512) {
                reason = "no-mips";
                return {};
            }
            if (s.bytes > budget - payloadBytes || s.bytes > (256ull << 20)) {
                reason = "budget";
                return {};
            }
            const auto it = groups.find(s.top);
            newBank = it == groups.end() || it->second.size() % bankCapacity(s.bytes) == 0;
            if (newBank && banks >= kPhotoBanks) {
                reason = "bank-limit";
                return {};
            }
            size = fileSize;
            return {s.offset, s.bytes};
        };
        // These two proxy sheets may contain reconstructed panels in SATL.
        // Replacing those panels with a vanilla LOD sheet would lose detail.
        const bool panel = !normal && pipeline::city::findSheet(path, 512);
        if (panel) reason = "city-panels";
        const bool read = !panel && path.starts_with("textures\\") && path.ends_with(".dds") &&
                          vfs.ReadSelected(path, header, choose, bytes, transferred);
        readBytes += transferred;
        if (!read) {
            ++unsupported;
            report.push_back(std::format("{}\t{}\t{}\t{}\tatlas\t0\t0\t0\t{}", i, kind, demand[i], reason, path));
            continue;
        }
        const auto& s = *sheet;
        originalBytes += size;
        payloadBytes += s.bytes;
        groups[s.top].push_back({i, std::move(bytes)});
        if (newBank) ++banks;
        ++loaded;
        normals += UINT(normal);
        fullChains += UINT(s.top == s.full);
        report.push_back(std::format("{}\t{}\t{}\t{}x{}\t{}x{}\t{}\t{}\t{}\t{}", i, kind, demand[i],
            s.full.width, s.full.height, s.top.width, s.top.height, s.top.levels, UINT(s.top.format), s.bytes, path));
    }
    if (!loaded) throw std::runtime_error("No compatible source DDS fit this view");
    if (stop.stop_requested()) throw std::runtime_error("Texture load cancelled");
    if (!draw.ps[0] || !draw.ps[1]) draw.Compile(device, shaders, false);
    std::array<UINT, kPhotoSlots> lookup{};
    for (auto& [top, slices] : groups) {
        for (std::size_t start = 0; start < slices.size();) {
            if (stop.stop_requested()) throw std::runtime_error("Texture load cancelled");
            if (draw.banks.size() >= kPhotoBanks) throw std::runtime_error("Source bank capacity exceeded");
            const size_t bankLimit = bankCapacity(slices[start].bytes.size());
            const UINT count = static_cast<UINT>(std::min(slices.size()-start, bankLimit));
            std::vector<D3D11_SUBRESOURCE_DATA> init;
            init.reserve(size_t(top.levels) * count);
            for (UINT j = 0; j < count; ++j) {
                const auto& src = slices[start+j];
                lookup[src.key] = ((UINT(draw.banks.size()) + 1u) << 16) | j;
                if (top.format == DXGI_FORMAT_BC5_SNORM) lookup[src.key] |= 0x8000u;
                const auto* ptr = src.bytes.data();
                for (Layout m = top; m.levels; m = m.next()) {
                    init.push_back({ptr, m.pitch(), m.bytes()});
                    ptr += m.bytes();
                }
            }
            D3D11_TEXTURE2D_DESC desc{};
            desc.Width = top.width;
            desc.Height = top.height;
            desc.MipLevels = top.levels;
            desc.ArraySize = count;
            desc.Format = top.format;
            desc.SampleDesc.Count = 1;
            desc.Usage = D3D11_USAGE_IMMUTABLE;
            desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ComPtr<ID3D11Texture2D> array;
            check(device->CreateTexture2D(&desc, init.data(), &array), "Upload source mip chain");
            D3D11_SHADER_RESOURCE_VIEW_DESC view{};
            view.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY;
            view.Format = desc.Format;
            view.Texture2DArray.MipLevels = top.levels;
            view.Texture2DArray.ArraySize = count;
            check(device->CreateShaderResourceView(array.Get(), &view, draw.banks.emplace_back().GetAddressOf()),
                  "Expose source mip chain");
            start += count;
        }
        slices.clear();
    }
    D3D11_BUFFER_DESC table{};
    table.ByteWidth = sizeof(lookup);
    table.Usage = D3D11_USAGE_IMMUTABLE;
    table.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{lookup.data(), 0, 0};
    ComPtr<ID3D11Buffer> buffer;
    check(device->CreateBuffer(&table, &init, &buffer), "Upload source mapping");
    D3D11_SHADER_RESOURCE_VIEW_DESC view{};
    view.Format = DXGI_FORMAT_R32_UINT;
    view.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    view.Buffer.NumElements = kPhotoSlots;
    check(device->CreateShaderResourceView(buffer.Get(), &view, &draw.lookup), "Expose source mapping");
    draw.loaded = loaded;
    draw.requested = requested;
}
} // namespace snan::viewer
