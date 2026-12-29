#include "ActiveCellCoverage.h"
#include "ActiveCellBindings.h"
#include "ActiveIndexCache.h"
#include <bit>
#include <fstream>
#include <vector>

namespace snan::skse::activecell {
namespace {
// The optional CSV field uses fixed-width hexadecimal words for a lossless
// round trip independent of locale, padding, and the host byte order.
void WriteProjection(std::ostream& out, const SurveyProjection& p) {
    constexpr char digits[] = "0123456789abcdef";
    auto word = [&](std::uint32_t bits) {
        char hex[8];
        for (int i = 7; i >= 0; --i) {
            hex[i] = digits[bits & 15];
            bits >>= 4;
        }
        out.write(hex, 8);
    };
    auto floats = [&](const auto& values) {
        for (float f : values) word(std::bit_cast<std::uint32_t>(f));
    };
    word(p.vertices);
    floats(p.x);
    floats(p.y);
    floats(p.w);
    floats(p.z);
    floats(p.eye);
    floats(std::array{p.width, p.height, p.pad, p.maxDepth});
    floats(p.world);
}
} // namespace

struct CoverageAudit::Data {
    struct Row {
        Stamp stamp;
        unsigned keptIndices{};
        UINT64 original{}, kept{}, omitted{};
        bool complete{};
    };
    struct Slot {
        ComPtr<ID3D11Query> native, kept, omitted;
        unsigned row{};
    };
    static constexpr UINT maxIndices = UINT16_MAX * 3;
    static constexpr unsigned limit = 65536;
    unsigned capacity{};
    bool survey{};
    ComPtr<ID3D11DeviceContext> context;
    ComPtr<ID3D11BlendState> noColor;
    ComPtr<ID3D11Buffer> removed;
    Totals totals;
    std::vector<Slot> slots;
    std::vector<Row> rows;
    std::vector<SurveyProjection> projections;
    unsigned head{}, used{};
    bool ready{};

    bool Start(ID3D11DeviceContext& ctx, Mode mode) {
        if (context || ctx.GetType() != D3D11_DEVICE_CONTEXT_IMMEDIATE) return false;
        context = &ctx;
        ComPtr<ID3D11Device> device;
        ctx.GetDevice(&device);
        if (!device) return false;
        survey = mode == Mode::NativeVisibility;
        capacity = survey ? 1024 : 256;
        slots.resize(capacity);
        if (!survey) {
            D3D11_BLEND_DESC blend = CD3D11_BLEND_DESC(D3D11_DEFAULT);
            blend.IndependentBlendEnable = TRUE;
            for (auto& target : blend.RenderTarget) target.RenderTargetWriteMask = 0;
            if (FAILED(device->CreateBlendState(&blend, &noColor))) return false;
            D3D11_BUFFER_DESC ib{};
            ib.ByteWidth = maxIndices * 2;
            ib.BindFlags = D3D11_BIND_INDEX_BUFFER;
            ib.Usage = D3D11_USAGE_DEFAULT;
            if (FAILED(device->CreateBuffer(&ib, nullptr, &removed))) return false;
        }
        const D3D11_QUERY_DESC desc{D3D11_QUERY_OCCLUSION, 0};
        for (auto& slot : slots) {
            if (FAILED(device->CreateQuery(&desc, &slot.native))) return false;
            if (!survey && (FAILED(device->CreateQuery(&desc, &slot.kept)) ||
                            FAILED(device->CreateQuery(&desc, &slot.omitted)))) return false;
        }
        rows.reserve(limit);
        if (survey) projections.reserve(limit);
        ready = true;
        return true;
    }

    bool Valid(Stamp stamp, const Bindings& b) const noexcept {
        return ready && used < capacity && rows.size() < limit && stamp.run && stamp.frame && stamp.reference &&
               stamp.base && stamp.radius <= 2 && stamp.nativeIndices && stamp.nativeIndices <= maxIndices &&
               stamp.nativeIndices % 3 == 0 && b.ib && !b.indexOffset && b.indexFormat == DXGI_FORMAT_R16_UINT &&
               b.ds.DepthEnable && !b.ds.StencilEnable && b.ds.DepthFunc == D3D11_COMPARISON_EQUAL &&
               b.ds.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ZERO && (b.sampleMask & 1);
    }

    void Original(Stamp stamp, unsigned retained) noexcept {
        auto& slot = slots[(head + used) % capacity];
        context->Begin(slot.native.Get());
        context->DrawIndexed(stamp.nativeIndices, 0, 0);
        context->End(slot.native.Get());
        slot.row = unsigned(rows.size());
        rows.push_back({stamp, retained});
        ++used;
        ++totals.submitted;
    }

    bool Observe(Stamp stamp, const Bindings& b, const SurveyProjection& projection) noexcept {
        ++totals.attempted;
        if (!survey || !stamp.series || !Valid(stamp, b) || !projection.vertices || projection.vertices > UINT16_MAX)
            return false;
        // Both vectors reserve the same limit before drawing. Nothing can
        // allocate or fail between the query and its matching camera record.
        projections.push_back(projection);
        Original(stamp, 0);
        return true;
    }

    bool Submit(Stamp stamp, const Bindings& b, const Ready& cut,
                std::span<const std::uint16_t> omitted) noexcept {
        ++totals.attempted;
        const auto retained = cut.full ? stamp.nativeIndices : cut.count;
        if (survey || stamp.series || !Valid(stamp, b) || cut.count % 3 || cut.count >= stamp.nativeIndices ||
            omitted.size() != stamp.nativeIndices - retained || cut.simplified || cut.occluded ||
            (cut.full && cut.empty) || ((cut.empty || cut.full) ? (cut.index || cut.count) : !cut)) return false;

        auto& ctx = *context.Get();
        auto& slot = slots[(head + used) % capacity];
        const auto omittedCount = UINT(omitted.size());
        const D3D11_BOX region{0, 0, 0, omittedCount * 2, 1, 1};
        if (omittedCount) ctx.UpdateSubresource(removed.Get(), 0, &region, omitted.data(), 0, 0);
        ctx.OMSetBlendState(noColor.Get(), b.blendFactor.data(), b.sampleMask);
        ComPtr<ID3D11BlendState> bound;
        UINT mask{};
        ctx.OMGetBlendState(&bound, nullptr, &mask);
        if (bound.Get() != noColor.Get() || mask != b.sampleMask) {
            ctx.OMSetBlendState(b.blend.Get(), b.blendFactor.data(), b.sampleMask);
            return false;
        }
        // All allocations and checks precede the first probe. IA and OM are
        // restored before the original draw and the control query.
        if (omittedCount) {
            ctx.IASetIndexBuffer(removed.Get(), DXGI_FORMAT_R16_UINT, 0);
            ctx.Begin(slot.omitted.Get());
            ctx.DrawIndexed(omittedCount, 0, 0);
            ctx.End(slot.omitted.Get());
        }
        if (retained) {
            ctx.IASetIndexBuffer(cut.full ? b.ib.Get() : cut.index, DXGI_FORMAT_R16_UINT, 0);
            ctx.Begin(slot.kept.Get());
            ctx.DrawIndexed(retained, 0, 0);
            ctx.End(slot.kept.Get());
        }
        ctx.IASetIndexBuffer(b.ib.Get(), b.indexFormat, b.indexOffset);
        ctx.OMSetBlendState(b.blend.Get(), b.blendFactor.data(), b.sampleMask);
        Original(stamp, retained);
        totals.empty += cut.empty;
        return true;
    }

    bool Resolve() noexcept {
        // Oldest first. Never force a flush and never spin on a query.
        while (used) {
            auto& slot = slots[head];
            auto& row = rows[slot.row];
            auto get = [&](ID3D11Query* q, UINT64& result) {
                return context->GetData(q, &result, sizeof(result), D3D11_ASYNC_GETDATA_DONOTFLUSH);
            };
            const auto native = get(slot.native.Get(), row.original);
            if (native == S_FALSE) return false;
            const auto kept = row.keptIndices ? get(slot.kept.Get(), row.kept) : S_OK;
            const auto omitted = !survey && row.keptIndices < row.stamp.nativeIndices ?
                                     get(slot.omitted.Get(), row.omitted) : S_OK;
            if (kept == S_FALSE || omitted == S_FALSE) return false;
            row.complete = native == S_OK && kept == S_OK && omitted == S_OK;
            if (row.complete) {
                ++totals.completed;
                totals.visible += row.original > 0;
                totals.samples += row.original;
                totals.kept += row.kept;
                totals.omitted += row.omitted;
                if (!survey) totals.invalid += row.original != row.kept || row.omitted != 0;
            } else ++totals.failed;
            head = (head + 1) % capacity;
            --used;
        }
        return true;
    }
};

CoverageAudit::CoverageAudit() : data_(std::make_unique<Data>()) {}
CoverageAudit::~CoverageAudit() = default;
bool CoverageAudit::Open(ID3D11DeviceContext& context, Mode mode) { return data_->Start(context, mode); }

bool CoverageAudit::Observe(Stamp stamp, const Bindings& bindings, const SurveyProjection& projection) noexcept {
    return data_->Observe(stamp, bindings, projection);
}

bool CoverageAudit::Record(Stamp stamp, const Bindings& b, const Ready& cut,
                           std::span<const std::uint16_t> omitted) noexcept {
    return data_->Submit(stamp, b, cut, omitted);
}

bool CoverageAudit::Poll() noexcept { return data_->Resolve(); }
const CoverageAudit::Totals& CoverageAudit::Stats() const noexcept { return data_->totals; }

bool CoverageAudit::Write(const std::filesystem::path& file) const {
    if (!data_->ready || data_->used || (data_->survey && data_->projections.size() != data_->rows.size()) ||
        std::filesystem::exists(file)) return false;
    auto tmp = file;
    tmp += L".tmp";
    if (std::filesystem::exists(tmp)) return false;
    std::ofstream out(tmp);
    out << "run,ordinal,frame,reference,base,radius,original,";
    if (data_->survey) out << "series,native_samples,complete,projection_v1\n";
    else out << "cut,native_samples,kept_samples,omitted_samples,complete\n";
    for (std::size_t ordinal = 0; ordinal < data_->rows.size(); ++ordinal) {
        const auto& r = data_->rows[ordinal];
        const auto& s = r.stamp;
        out << s.run << ',' << ordinal << ',' << s.frame << ',' << s.reference << ',' << s.base << ','
            << s.radius << ',' << s.nativeIndices / 3 << ',';
        if (data_->survey) out << s.series << ',' << r.original;
        else out << r.keptIndices / 3 << ',' << r.original << ',' << r.kept << ',' << r.omitted;
        out << ',' << r.complete;
        if (data_->survey) {
            out << ',';
            WriteProjection(out, data_->projections[ordinal]);
        }
        out << '\n';
    }
    out.close();
    if (!out) return false;
    std::filesystem::rename(tmp, file);
    return true;
}
} // namespace snan::skse::activecell
