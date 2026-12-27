#include "pipeline/WorldFxExtractor.h"
#include "core/Quantization.h"
#include "pipeline/DistantTextureAtlas.h"
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include <NifFile.hpp>
#include <Particles.hpp>
#ifdef _MSC_VER
#pragma warning(pop)
#endif
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <spanstream>
#include <thread>
#include <unordered_map>
#include <unordered_set>

namespace snan::pipeline {
namespace {

using namespace nifly;

std::string normalizeTexturePath(std::string_view raw) {
    if (raw.empty()) return {};
    std::string p = world::NormalizeVirtualPath(raw);
    if (p.empty()) return {};
    if (p.starts_with("data\\")) p.erase(0, 5);
    if (!p.starts_with("textures\\")) p = "textures\\" + p;
    return p;
}

bool isFiniteVec3(const Vector3& v) noexcept {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

// Compute linear UV scroll rate (units/sec) from a BSEffectShaderPropertyFloatController's float keys.
float extractFloatScrollRate(NifFile& file, const BSEffectShaderPropertyFloatController* ctrl) {
    if (!ctrl || ctrl->interpolatorRef.IsEmpty()) return 0.f;
    auto* interp = file.GetHeader().GetBlock<NiFloatInterpolator>(ctrl->interpolatorRef);
    if (!interp || interp->dataRef.IsEmpty()) return 0.f;
    auto* data = file.GetHeader().GetBlock<NiFloatData>(interp->dataRef);
    if (!data) return 0.f;
    const uint32_t n = data->data.GetNumKeys();
    if (n < 2) return 0.f;
    const float t0 = data->data.GetKey(0).time;
    const float t1 = data->data.GetKey(n - 1).time;
    const float v0 = data->data.GetKey(0).value;
    const float v1 = data->data.GetKey(n - 1).value;
    if (!std::isfinite(t0) || !std::isfinite(t1) || !std::isfinite(v0) || !std::isfinite(v1))
        return 0.f;
    const float dt = t1 - t0;
    const float dv = v1 - v0;
    if (dt <= 0.05f || std::abs(dv) < 0.05f) return 0.f;
    const float freq = (std::isfinite(ctrl->frequency) && ctrl->frequency > 0.f) ? ctrl->frequency : 1.f;
    const float rate = (dv / dt) * freq;
    if (!std::isfinite(rate) || std::abs(rate) > 20.f) return 0.f;
    return rate;
}

void extractUvScroll(NifFile& file, BSShaderProperty* shader, float (&uvScroll)[2]) {
    uvScroll[0] = 0.f;
    uvScroll[1] = 0.f;
    if (!shader || shader->controllerRef.IsEmpty()) return;
    std::unordered_set<uint32_t> visited;
    uint32_t refId = shader->controllerRef.index;
    while (refId != NIF_NPOS && visited.insert(refId).second) {
        auto* tc = file.GetHeader().GetBlock<NiTimeController>(refId);
        if (!tc) break;
        if (auto* effCtrl = dynamic_cast<BSEffectShaderPropertyFloatController*>(tc)) {
            const float rate = extractFloatScrollRate(file, effCtrl);
            if (rate != 0.f) {
                // Skyrim BSEffectShaderPropertyFloatController variables: 6 = U Offset, 8 = V Offset.
                if (effCtrl->typeOfControlledVariable == 6u) uvScroll[0] = rate;
                else if (effCtrl->typeOfControlledVariable == 8u) uvScroll[1] = rate;
            }
        }
        refId = tc->nextControllerRef.index;
    }
}

struct ExtractedSubmesh {
    world::FxMaterial material;
    std::string sourceTexPath;
    std::string greyscaleTexPath;
    std::vector<world::FxVertex> vertices;
    std::vector<uint32_t> indices;
    float pivot[3]{};
    float aabbMin[3]{};
    float aabbMax[3]{};
};

struct ExtractedMesh {
    uint32_t swldMeshIndex{};
    world::DistantFxKind kind{world::DistantFxKind::None};
    std::vector<ExtractedSubmesh> submeshes;
    uint32_t skippedSubmeshes{};
};

void extractShapeFx(NifFile& file,
                    NiShape* shape,
                    const MatTransform& worldXform,
                    world::DistantFxKind kind,
                    bool underBillboard,
                    const Vector3& billboardPivot,
                    std::vector<ExtractedSubmesh>& out,
                    uint32_t& skippedCount) {
    if (!shape || shape->HasSkinInstance() || shape->IsSkinned() || dynamic_cast<BSDynamicTriShape*>(shape)) {
        ++skippedCount;
        return;
    }
    auto* shader = dynamic_cast<BSShaderProperty*>(file.GetShader(shape));
    if (!shader) {
        ++skippedCount;
        return;
    }
    const uint32_t f1 = shader->shaderFlags1;
    const uint32_t f2 = shader->shaderFlags2;
    if ((f1 & (SLSF1_REFRACTION | SLSF1_TEMP_REFRACTION)) != 0u) {
        ++skippedCount;
        return;
    }
    if (dynamic_cast<const BSWaterShaderProperty*>(shader) || dynamic_cast<const WaterShaderProperty*>(shader)) {
        ++skippedCount;
        return;
    }
    if (!shape->HasUVs()) {
        ++skippedCount;
        return;
    }

    auto* effect = dynamic_cast<BSEffectShaderProperty*>(shader);
    auto* lighting = dynamic_cast<BSLightingShaderProperty*>(shader);
    const auto* alpha = file.GetAlphaProperty(shape);
    const bool window = kind == world::DistantFxKind::Window;
    const bool lamp = kind == world::DistantFxKind::Lamp;
    const bool glowOnly = kind == world::DistantFxKind::FireGlow;
    const bool fire = kind == world::DistantFxKind::Fire || glowOnly;
    if (glowOnly && (!effect || !(f1 & SLSF1_ZBUFFER_TEST) || (f2 & SLSF2_ZBUFFER_WRITE) ||
                     !alpha || (alpha->flags & 0x1ffu) != 13u || (f1 & SLSF1_EXTERNAL_EMITTANCE)))
        return;
    if (window) {
        // Require an actual SRC_ALPHA, ONE overlay, never the solid window
        // underneath it. Riften uses both effect and lighting properties.
        if (underBillboard || !(f1 & SLSF1_EXTERNAL_EMITTANCE) ||
            !(f1 & SLSF1_ZBUFFER_TEST) || (f2 & SLSF2_ZBUFFER_WRITE) ||
            !alpha || (alpha->flags & 0x1ffu) != 13u || !shape->name.get().starts_with("WindowGlow"))
            return;
    }
    // Solid self-lit lanterns already go through NaniteDraw. Only add the
    // missing emission of cutout wicks, never the diffuse housing or flames.
    if (lamp && (!lighting || !alpha || (alpha->flags & 0x201u) != 0x200u ||
                 !(f1 & SLSF1_ZBUFFER_TEST) || !(f2 & SLSF2_ZBUFFER_WRITE)))
        return;

    world::FxMaterial mat{};
    std::string srcTex, greyTex;
    Vector2 uvScale = shader->GetUVScale();
    Vector2 uvOffset = shader->GetUVOffset();
    if (!std::isfinite(uvScale.u) || uvScale.u == 0.f) uvScale.u = 1.f;
    if (!std::isfinite(uvScale.v) || uvScale.v == 0.f) uvScale.v = 1.f;
    if (!std::isfinite(uvOffset.u)) uvOffset.u = 0.f;
    if (!std::isfinite(uvOffset.v)) uvOffset.v = 0.f;

    if (window && lighting) {
        // Riften stores the additive mask in slot zero instead of the
        // ordinary opaque material's slot two. Its colour comes from XEMI.
        std::string mask;
        file.GetTextureSlot(shape, mask, 0);
        srcTex = normalizeTexturePath(mask);
        if (lighting->GetShaderType() != BSLSP_GLOWMAP || !(f2 & SLSF2_GLOW_MAP) ||
            !srcTex.ends_with("_g.dds") || world::IsDisallowedFxTexturePath(srcTex) ||
            !std::isfinite(lighting->emissiveMultiple) || lighting->emissiveMultiple <= 0.f ||
            !std::isfinite(lighting->alpha) || lighting->alpha <= 0.f)
            return;
        mat.flags = world::kFxFlagExternalWindow | world::kFxFlagAdditive;
        if (f2 & SLSF2_DOUBLE_SIDED) mat.flags |= world::kFxFlagDoubleSided;
        if ((f2 & SLSF2_VERTEX_COLORS) && shape->HasVertexColors()) mat.flags |= world::kFxFlagVertexColor;
        if ((f1 & SLSF1_VERTEX_ALPHA) && shape->HasVertexColors()) mat.flags |= world::kFxFlagVertexAlpha;
        mat.baseColor[3] = std::min(lighting->alpha, 1.f);
        mat.baseColorScale = std::min(lighting->emissiveMultiple, 8.f);
    } else if (effect) {
        srcTex = normalizeTexturePath(effect->sourceTexture.get());
        greyTex = normalizeTexturePath(effect->greyscaleTexture.get());
        // The lighthouse's outer halo covers the whole tower at distance.
        // Keep the core and inner glow, and skip the black light proxy.
        if (glowOnly && (srcTex == "textures\\effects\\glowbig.dds" ||
                         srcTex == "textures\\effects\\pp_black.dds"))
            return;
        if (window && (!effect->greyscaleTexture.get().empty() ||
                       (!effect->sourceTexture.get().empty() && !srcTex.ends_with("_g.dds"))))
            return;
        if ((!window || !srcTex.empty()) && world::IsDisallowedFxTexturePath(srcTex)) {
            ++skippedCount;
            return;
        }
        // Reject vapor/mist cards unless explicitly paired with a flame gradient on a Fire mesh.
        if (srcTex.find("vapor") != std::string::npos &&
            !(kind == world::DistantFxKind::Fire && greyTex.find("flame") != std::string::npos)) {
            ++skippedCount;
            return;
        }
        // Reject billboard cards on waterfalls/rapids (spray puffs).
        if (underBillboard && !fire) {
            ++skippedCount;
            return;
        }
        // Reject non-blended non-emissive effect shapes unless Z-write ember bed.
        const bool blendEnabled = alpha && (alpha->flags & 1u);
        const uint32_t dstBlend = alpha ? ((alpha->flags >> 5u) & 0xFu) : 7u;
        const bool isAdditive = blendEnabled && (dstBlend == 0u); // NiAlphaProperty dst=0 -> ONE
        const bool isZWriteCoal = !blendEnabled && (f2 & SLSF2_ZBUFFER_WRITE) != 0u && kind == world::DistantFxKind::Fire;
        if (!blendEnabled && !isZWriteCoal) {
            ++skippedCount;
            return;
        }
        if (underBillboard && !isAdditive && greyTex.find("flame") == std::string::npos) {
            ++skippedCount;
            return;
        }

        if (window) mat.flags |= world::kFxFlagExternalWindow;
        if (isAdditive) mat.flags |= world::kFxFlagAdditive;
        if (f2 & SLSF2_DOUBLE_SIDED) mat.flags |= world::kFxFlagDoubleSided;
        if ((f1 & SLSF1_GREYSCALETOPALETTE_COLOR) && !greyTex.empty() && !world::IsDisallowedFxTexturePath(greyTex))
            mat.flags |= world::kFxFlagGreyscaleColor;
        if ((f1 & SLSF1_GREYSCALETOPALETTE_ALPHA) && !greyTex.empty() && !world::IsDisallowedFxTexturePath(greyTex))
            mat.flags |= world::kFxFlagGreyscaleAlpha;
        if (f1 & SLSF1_USE_FALLOFF) {
            mat.flags |= world::kFxFlagUseFalloff;
            if (f1 & SLSF1_ENVIRONMENT_MAPPING) // Bit 7 on BSEffectShaderProperty = USE_RGB_FALLOFF
                mat.flags |= world::kFxFlagFalloffColor;
        }
        if (kind == world::DistantFxKind::Waterfall || kind == world::DistantFxKind::Rapids ||
            (f2 & SLSF2_EFFECT_LIGHTING) != 0u) {
            if (!fire && !window)
                mat.flags |= world::kFxFlagLit;
        }
        // textureClampMode: bit 1 = wrap S (U), bit 0 = wrap T (V)
        if ((effect->textureClampMode & 2u) == 0u) mat.flags |= world::kFxFlagClampU;
        if ((effect->textureClampMode & 1u) == 0u) mat.flags |= world::kFxFlagClampV;
        if ((f2 & SLSF2_VERTEX_COLORS) && shape->HasVertexColors()) mat.flags |= world::kFxFlagVertexColor;
        if ((f1 & SLSF1_VERTEX_ALPHA) && shape->HasVertexColors()) mat.flags |= world::kFxFlagVertexAlpha;
        if (underBillboard) mat.flags |= world::kFxFlagBillboardZ;

        auto clamp01 = [](float x, float def) { return std::isfinite(x) ? std::clamp(x, 0.f, 1.f) : def; };
        mat.baseColor[0] = clamp01(effect->baseColor.r, 1.f);
        mat.baseColor[1] = clamp01(effect->baseColor.g, 1.f);
        mat.baseColor[2] = clamp01(effect->baseColor.b, 1.f);
        mat.baseColor[3] = clamp01(effect->baseColor.a, 1.f);
        mat.baseColorScale = std::isfinite(effect->baseColorScale) ? std::clamp(effect->baseColorScale, 0.f, 8.f) : 1.f;
        if (mat.baseColorScale <= 0.001f ||
            ((mat.flags & world::kFxFlagGreyscaleColor) == 0u &&
             std::max({mat.baseColor[0], mat.baseColor[1], mat.baseColor[2]}) <= 0.001f)) {
            ++skippedCount;
            return;
        }
        mat.falloff[0] = std::isfinite(effect->falloffStartAngle) ? std::clamp(effect->falloffStartAngle, 0.f, 1.f) : 1.f;
        mat.falloff[1] = std::isfinite(effect->falloffStopAngle) ? std::clamp(effect->falloffStopAngle, 0.f, 1.f) : 0.f;
        mat.falloff[2] = std::isfinite(effect->falloffStartOpacity) ? std::clamp(effect->falloffStartOpacity, 0.f, 1.f) : 1.f;
        mat.falloff[3] = std::isfinite(effect->falloffStopOpacity) ? std::clamp(effect->falloffStopOpacity, 0.f, 1.f) : 0.f;
        extractUvScroll(file, effect, mat.uvScroll);
    } else if (lighting && (kind == world::DistantFxKind::Fire || lamp)) {
        // Capture self-emissive ember beds and alpha-tested lamp wicks.
        if ((f1 & SLSF1_OWN_EMIT) == 0u || (f1 & SLSF1_EXTERNAL_EMITTANCE) != 0u || underBillboard) {
            ++skippedCount;
            return;
        }
        const float emMult = std::isfinite(lighting->emissiveMultiple) ? lighting->emissiveMultiple : 0.f;
        const float emR = std::isfinite(lighting->emissiveColor.x) ? std::clamp(lighting->emissiveColor.x, 0.f, 1.f) : 0.f;
        const float emG = std::isfinite(lighting->emissiveColor.y) ? std::clamp(lighting->emissiveColor.y, 0.f, 1.f) : 0.f;
        const float emB = std::isfinite(lighting->emissiveColor.z) ? std::clamp(lighting->emissiveColor.z, 0.f, 1.f) : 0.f;
        if (emMult <= 0.05f || std::max({emR, emG, emB}) <= 0.01f) {
            ++skippedCount;
            return;
        }
        std::string diffRaw, glowRaw;
        file.GetTextureSlot(shape, diffRaw, 0);
        file.GetTextureSlot(shape, glowRaw, 2);
        srcTex = normalizeTexturePath(diffRaw);
        greyTex = normalizeTexturePath(glowRaw);
        if (world::IsDisallowedFxTexturePath(srcTex)) {
            ++skippedCount;
            return;
        }
        mat.flags |= world::kFxFlagOpaqueEmissive;
        if (f2 & SLSF2_DOUBLE_SIDED) mat.flags |= world::kFxFlagDoubleSided;
        if (lamp) {
            // The stock Candles01 cutouts supply a _g map in slot 2
            // without setting the glow-map technique bit.
            if (!greyTex.ends_with("_g.dds") || world::IsDisallowedFxTexturePath(greyTex)) return;
            mat.flags |= world::kFxFlagLampGlow | world::kFxFlagAdditive | world::kFxFlagGlowMap;
        } else if ((f2 & SLSF2_GLOW_MAP) && !greyTex.empty() && !world::IsDisallowedFxTexturePath(greyTex))
            mat.flags |= world::kFxFlagGlowMap;
        if ((f2 & SLSF2_VERTEX_COLORS) && shape->HasVertexColors()) mat.flags |= world::kFxFlagVertexColor;
        if (alpha && (alpha->flags & (1u << 9)))
            mat.alphaThreshold = float(alpha->threshold) / 255.f;
        mat.baseColor[0] = emR;
        mat.baseColor[1] = emG;
        mat.baseColor[2] = emB;
        mat.baseColor[3] = std::isfinite(lighting->alpha) ? std::clamp(lighting->alpha, 0.f, 1.f) : 1.f;
        mat.baseColorScale = std::clamp(emMult, 0.1f, 6.f);
    } else {
        ++skippedCount;
        return;
    }

    std::vector<Triangle> tris;
    if (!shape->GetTriangles(tris) || tris.empty()) {
        ++skippedCount;
        return;
    }
    const auto* positions = file.GetVertsForShape(shape);
    const auto* uvs = file.GetUvsForShape(shape);
    if (!positions || positions->empty() || !uvs || uvs->size() != positions->size()) {
        ++skippedCount;
        return;
    }
    const auto* normals = file.GetNormalsForShape(shape);
    const auto* colors = shape->HasVertexColors() ? file.GetColorsForShape(shape) : nullptr;
    const bool hasColors = colors && colors->size() == positions->size();

    Matrix3 inv{};
    if (worldXform.scale == 0.f || !worldXform.rotation.Invert(&inv)) {
        ++skippedCount;
        return;
    }
    const Matrix3 normMat = inv.Transpose();
    const float sign = worldXform.scale < 0.f ? -1.f : 1.f;
    const bool reflected = (worldXform.rotation.Determinant() < 0.f) != (sign < 0.f);

    ExtractedSubmesh sm;
    sm.material = mat;
    sm.sourceTexPath = std::move(srcTex);
    if ((mat.flags & (world::kFxFlagGreyscaleColor | world::kFxFlagGreyscaleAlpha | world::kFxFlagGlowMap)) != 0u)
        sm.greyscaleTexPath = std::move(greyTex);
    sm.pivot[0] = billboardPivot.x;
    sm.pivot[1] = billboardPivot.y;
    sm.pivot[2] = billboardPivot.z;

    sm.aabbMin[0] = sm.aabbMin[1] = sm.aabbMin[2] = std::numeric_limits<float>::max();
    sm.aabbMax[0] = sm.aabbMax[1] = sm.aabbMax[2] = std::numeric_limits<float>::lowest();

    sm.vertices.resize(positions->size());
    for (size_t i = 0; i < positions->size(); ++i) {
        const Vector3 p = worldXform.ApplyTransform((*positions)[i]);
        if (!isFiniteVec3(p)) {
            ++skippedCount;
            return;
        }
        auto& v = sm.vertices[i];
        v.pos[0] = p.x;
        v.pos[1] = p.y;
        v.pos[2] = p.z;
        sm.aabbMin[0] = std::min(sm.aabbMin[0], p.x);
        sm.aabbMin[1] = std::min(sm.aabbMin[1], p.y);
        sm.aabbMin[2] = std::min(sm.aabbMin[2], p.z);
        sm.aabbMax[0] = std::max(sm.aabbMax[0], p.x);
        sm.aabbMax[1] = std::max(sm.aabbMax[1], p.y);
        sm.aabbMax[2] = std::max(sm.aabbMax[2], p.z);

        Vector3 n{0.f, 0.f, 1.f};
        if (normals && i < normals->size()) {
            n = normMat * (*normals)[i] * sign;
            if (isFiniteVec3(n) && !n.IsZero()) n.Normalize();
            else n = {0.f, 0.f, 1.f};
        }
        v.normal[0] = n.x;
        v.normal[1] = n.y;
        v.normal[2] = n.z;

        const float u = (*uvs)[i].u * uvScale.u + uvOffset.u;
        const float tv = (*uvs)[i].v * uvScale.v + uvOffset.v;
        v.uv[0] = std::isfinite(u) ? u : 0.f;
        v.uv[1] = std::isfinite(tv) ? tv : 0.f;

        if (hasColors) {
            const auto& c = (*colors)[i];
            const float r = (mat.flags & world::kFxFlagVertexColor) ? c.r : 1.f;
            const float g = (mat.flags & world::kFxFlagVertexColor) ? c.g : 1.f;
            const float b = (mat.flags & world::kFxFlagVertexColor) ? c.b : 1.f;
            const float a = (mat.flags & world::kFxFlagVertexAlpha) ? c.a : 1.f;
            v.colorRgba8 = PackRgba8(r, g, b, a);
        } else {
            v.colorRgba8 = 0xFFFFFFFFu;
        }
    }

    sm.indices.reserve(tris.size() * 3u);
    for (auto tri : tris) {
        if (std::max({tri.p1, tri.p2, tri.p3}) >= positions->size()) continue;
        if (reflected) std::swap(tri.p2, tri.p3);
        sm.indices.push_back(tri.p1);
        sm.indices.push_back(tri.p2);
        sm.indices.push_back(tri.p3);
    }
    if (sm.indices.empty()) {
        ++skippedCount;
        return;
    }
    out.push_back(std::move(sm));
}

void walkFxNode(NifFile& file,
                NiObject* obj,
                const MatTransform& parent,
                world::DistantFxKind kind,
                bool underBillboard,
                const Vector3& billboardPivot,
                std::unordered_set<NiObject*>& seen,
                std::vector<ExtractedSubmesh>& out,
                uint32_t& skippedCount) {
    if (!obj || !seen.insert(obj).second) return;
    // Never extract particle emitters, editor markers, or switched variants.
    if (dynamic_cast<NiParticles*>(obj) || dynamic_cast<NiParticleSystem*>(obj) || dynamic_cast<NiSwitchNode*>(obj)) return;
    auto* av = dynamic_cast<NiAVObject*>(obj);
    if (!av || (av->flags & 1u) != 0u) return; // hidden

    const std::string& nodeName = av->name.get();
    if (!nodeName.empty()) {
        std::string lc = nodeName;
        for (char& c : lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        if (lc.find("editormarker") != std::string::npos || lc.find("mist") != std::string::npos ||
            lc.find("smoke") != std::string::npos || lc.find("spray") != std::string::npos ||
            lc.find("fog") != std::string::npos || lc.find("steam") != std::string::npos)
            return;
    }

    const MatTransform worldXform = parent.ComposeTransforms(av->transform);
    const bool isBillboard = dynamic_cast<NiBillboardNode*>(av) != nullptr;
    const bool nextBillboard = underBillboard || isBillboard;
    const Vector3 nextPivot = isBillboard ? worldXform.translation : billboardPivot;

    if (auto* shape = dynamic_cast<NiShape*>(av)) {
        extractShapeFx(file, shape, worldXform, kind, nextBillboard, nextPivot, out, skippedCount);
    }
    if (auto* node = dynamic_cast<NiNode*>(av)) {
        for (const auto& childRef : node->childRefs) {
            if (!childRef.IsEmpty()) {
                walkFxNode(file, file.GetHeader().GetBlock<NiObject>(childRef), worldXform,
                           kind, nextBillboard, nextPivot, seen, out, skippedCount);
            }
        }
    }
}

} // namespace

world::FxCatalog ExtractWorldFxAssets(const world::ScannedWorldspace& world,
                                      const world::VirtualFileSystem& vfs,
                                      uint32_t threads,
                                      std::vector<std::string>* outSourcePaths,
                                      const world::VirtualFileSystem* fallback,
                                      WorldFxExtractStats* outStats) {
    world::FxCatalog catalog;
    catalog.loadOrderHash = world.loadOrderHash;
    catalog.worldspaceFormId = world.worldspaceFormId;
    catalog.textureSize = 128u;
    WorldFxExtractStats stats{};

    // The detailed city meshes already have indices, but their placements
    // are conditional on both atlases passing validation later in the cook.
    std::vector<uint8_t> meshUsed(world.meshes.size(), 0u);
    for (const auto& inst : world.instances) {
        if (inst.meshIndex < meshUsed.size()) meshUsed[inst.meshIndex] = 1u;
    }
    struct Candidate {
        uint32_t meshIndex{};
        world::DistantFxKind kind{world::DistantFxKind::None};
    };
    std::vector<Candidate> candidates;
    for (uint32_t i = 0; i < world.meshes.size(); ++i) {
        const auto kind = world::ClassifyDistantFxPath(world.meshes[i].path);
        if (!meshUsed[i] && kind != world::DistantFxKind::Window) continue;
        if (kind != world::DistantFxKind::None)
            candidates.push_back({i, kind});
    }
    stats.candidateMeshes = static_cast<uint32_t>(candidates.size());
    if (candidates.empty()) {
        if (outStats) *outStats = stats;
        return catalog;
    }

    // 2. Parse candidate NIFs in parallel.
    std::vector<ExtractedMesh> results(candidates.size());
    std::atomic<size_t> cursor{0};
    const uint32_t workerCount = std::max(1u, std::min<uint32_t>(threads ? threads : std::thread::hardware_concurrency(),
                                                                 static_cast<uint32_t>(candidates.size())));
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (uint32_t w = 0; w < workerCount; ++w) {
        workers.emplace_back([&]() {
            std::vector<uint8_t> bytes;
            for (;;) {
                const size_t idx = cursor.fetch_add(1, std::memory_order_relaxed);
                if (idx >= candidates.size()) break;
                const auto& cand = candidates[idx];
                const auto& meshPath = world.meshes[cand.meshIndex].path;
                bytes.clear();
                if (!vfs.ReadFile(meshPath, bytes) && (!fallback || !fallback->ReadFile(meshPath, bytes)))
                    continue;
                if (bytes.size() < 24) continue;
                try {
                    std::ispanstream stream(std::span<const char>(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
                    NifFile nif;
                    if (nif.Load(stream) != 0) continue;
                    ExtractedMesh em;
                    em.swldMeshIndex = cand.meshIndex;
                    em.kind = cand.kind;
                    std::unordered_set<NiObject*> seen;
                    for (uint32_t rootId : nif.GetHeader().GetRootBlockIds()) {
                        walkFxNode(nif, nif.GetHeader().GetBlock<NiObject>(rootId), MatTransform{},
                                   cand.kind, false, Vector3{}, seen, em.submeshes, em.skippedSubmeshes);
                    }
                    results[idx] = std::move(em);
                } catch (...) {
                    // Corrupt or unsupported FX NIF: skip gracefully without breaking the world cook.
                }
            }
        });
    }
    for (auto& t : workers) t.join();

    // 3. Collect unique FX texture paths in deterministic sorted order.
    std::unordered_set<std::string> texSet;
    for (const auto& em : results) {
        stats.skippedSubmeshes += em.skippedSubmeshes;
        if (em.submeshes.empty()) continue;
        if (outSourcePaths) outSourcePaths->push_back(world.meshes[em.swldMeshIndex].path);
        for (const auto& sm : em.submeshes) {
            if (!sm.sourceTexPath.empty()) texSet.insert(sm.sourceTexPath);
            if (!sm.greyscaleTexPath.empty()) texSet.insert(sm.greyscaleTexPath);
        }
    }
    std::vector<std::string> sortedTex(texSet.begin(), texSet.end());
    std::ranges::sort(sortedTex);
    if (sortedTex.size() > 255u) sortedTex.resize(255u);
    if (outSourcePaths) {
        for (const auto& p : sortedTex) outSourcePaths->push_back(p);
    }

    // 4. Decode and resample all FX textures cleanly via BakeDistantTextureAtlas (128x128 RGBA8,
    //    empty diffuseTests -> plain linear mip resampling with ZERO preserveCutout distortion!).
    AtlasOptions atlasOpts;
    atlasOpts.sliceSize = catalog.textureSize;
    atlasOpts.maxSlices = 256u;
    atlasOpts.kind = AtlasKind::Diffuse;
    atlasOpts.format = AtlasFormat::RGBA8;
    const auto baked = sortedTex.empty() ? SnanTextureAtlas{} : BakeDistantTextureAtlas(vfs, sortedTex, atlasOpts, fallback);

    // Compute slice stride of SnanTextureAtlas (RGBA8 mip pyramid: 128..1).
    size_t sliceStride = 0;
    for (uint32_t s = catalog.textureSize; s > 0; s /= 2u)
        sliceStride += size_t(s) * s * 4u;
    const size_t mip0Bytes = size_t(catalog.textureSize) * catalog.textureSize * 4u;

    std::unordered_map<std::string, uint32_t> texSliceMap;
    texSliceMap.reserve(baked.paths.size());
    for (size_t i = 1; i < baked.paths.size(); ++i) {
        const size_t off = i * sliceStride;
        if (off + mip0Bytes > baked.pixels.size()) break;
        world::FxTextureSlice slice;
        slice.path = baked.paths[i];
        slice.rgba.assign(baked.pixels.data() + off, baked.pixels.data() + off + mip0Bytes);
        catalog.textures.push_back(std::move(slice));
        texSliceMap.emplace(baked.paths[i], static_cast<uint32_t>(catalog.textures.size()));
    }
    stats.uniqueTextures = static_cast<uint32_t>(catalog.textures.size());

    // 5. Pack assets, submeshes, materials, vertices, indices.
    for (auto& em : results) {
        if (em.submeshes.empty()) continue;
        world::FxAsset asset{};
        asset.swldMeshIndex = em.swldMeshIndex;
        asset.kind = static_cast<uint32_t>(em.kind);
        asset.firstSubmesh = static_cast<uint32_t>(catalog.submeshes.size());

        float minB[3]{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
        float maxB[3]{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest()};

        for (auto& sm : em.submeshes) {
            const auto srcIt = texSliceMap.find(sm.sourceTexPath);
            if (srcIt != texSliceMap.end())
                sm.material.sourceSlice = srcIt->second;
            else if (!sm.sourceTexPath.empty() || !(sm.material.flags & world::kFxFlagExternalWindow))
                continue;
            if (!sm.greyscaleTexPath.empty()) {
                if (const auto greyIt = texSliceMap.find(sm.greyscaleTexPath); greyIt != texSliceMap.end()) {
                    sm.material.greyscaleSlice = greyIt->second;
                } else {
                    if (sm.material.flags & world::kFxFlagLampGlow) continue;
                    sm.material.flags &= ~(world::kFxFlagGreyscaleColor | world::kFxFlagGreyscaleAlpha | world::kFxFlagGlowMap);
                }
            }
            const uint32_t matIdx = static_cast<uint32_t>(catalog.materials.size());
            catalog.materials.push_back(sm.material);

            world::FxSubmesh fsub{};
            fsub.materialIndex = matIdx;
            fsub.vertexOffset = static_cast<uint32_t>(catalog.vertices.size());
            fsub.vertexCount = static_cast<uint32_t>(sm.vertices.size());
            fsub.indexOffset = static_cast<uint32_t>(catalog.indices.size());
            fsub.indexCount = static_cast<uint32_t>(sm.indices.size());
            std::memcpy(fsub.pivot, sm.pivot, sizeof(fsub.pivot));
            std::memcpy(fsub.aabbMin, sm.aabbMin, sizeof(fsub.aabbMin));
            std::memcpy(fsub.aabbMax, sm.aabbMax, sizeof(fsub.aabbMax));

            for (int k = 0; k < 3; ++k) {
                minB[k] = std::min(minB[k], sm.aabbMin[k]);
                maxB[k] = std::max(maxB[k], sm.aabbMax[k]);
            }
            catalog.vertices.insert(catalog.vertices.end(), sm.vertices.begin(), sm.vertices.end());
            catalog.indices.insert(catalog.indices.end(), sm.indices.begin(), sm.indices.end());
            catalog.submeshes.push_back(fsub);
            ++asset.submeshCount;
        }
        if (asset.submeshCount == 0u) continue;
        for (int k = 0; k < 3; ++k)
            asset.boundsCenter[k] = 0.5f * (minB[k] + maxB[k]);
        const float dx = 0.5f * (maxB[0] - minB[0]);
        const float dy = 0.5f * (maxB[1] - minB[1]);
        const float dz = 0.5f * (maxB[2] - minB[2]);
        asset.boundsRadius = std::max(1.f, std::sqrt(dx * dx + dy * dy + dz * dz));

        catalog.assets.push_back(asset);
    }
    stats.extractedAssets = static_cast<uint32_t>(catalog.assets.size());
    if (outStats) *outStats = stats;
    return catalog;
}

void BindWorldFxInstances(world::FxCatalog& catalog, const world::ScannedWorldspace& world,
                          WorldFxExtractStats& stats) {
    catalog.instances.clear();
    stats.waterfallInstances = stats.rapidsInstances = stats.fireInstances = stats.windowInstances = stats.lampInstances = 0;
    if (catalog.assets.empty()) return;
    std::unordered_map<uint32_t, uint32_t> meshToFxAsset;
    for (uint32_t i = 0; i < catalog.assets.size(); ++i)
        meshToFxAsset.emplace(catalog.assets[i].swldMeshIndex, i);
    for (const auto& inst : world.instances) {
        const auto it = meshToFxAsset.find(inst.meshIndex);
        if (it == meshToFxAsset.end()) continue;
        if (!std::isfinite(inst.scale) || inst.scale <= 0.f) continue;
        world::FxInstance fi{};
        fi.formId = inst.formId;
        fi.fxAssetIndex = it->second;
        for (int k = 0; k < 3; ++k) {
            fi.pos[k] = inst.pos[k];
            fi.rot[k] = inst.rot[k];
        }
        fi.scale = inst.scale;
        fi.cellX = inst.cellX;
        fi.cellY = inst.cellY;
        fi.enableParentFormId = inst.enableParentFormId;
        fi.enableParentFlags = inst.enableParentFlags;
        catalog.instances.push_back(fi);
        const auto kind = static_cast<world::DistantFxKind>(catalog.assets[it->second].kind);
        if (kind == world::DistantFxKind::Waterfall) ++stats.waterfallInstances;
        else if (kind == world::DistantFxKind::Rapids) ++stats.rapidsInstances;
        else if (kind == world::DistantFxKind::Fire || kind == world::DistantFxKind::FireGlow) ++stats.fireInstances;
        else if (kind == world::DistantFxKind::Window) ++stats.windowInstances;
        else if (kind == world::DistantFxKind::Lamp) ++stats.lampInstances;
    }
}

} // namespace snan::pipeline
