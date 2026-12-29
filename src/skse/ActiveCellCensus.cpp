#include "PCH.h"
#include "ActiveCellCensus.h"
#include "ActiveCellLookup.h"
#include "ActiveCellMask.h"
#include "NaniteRuntimeBackend.h"
#include "autocook/AutoCook.h"
#include "viewer/ReplayFrame.h"
#include "world/BsaReader.h"
#include <RE/B/bhkNiCollisionObject.h>
#include <RE/B/bhkRigidBody.h>
#include <RE/H/hkpRigidBody.h>
#include <RE/T/TESObjectSTAT.h>
#include <cmath>
#include <fstream>
#include <format>
#include <unordered_map>
#include <unordered_set>
#include <type_traits>
#include <utility>

namespace snan::skse::census {
namespace {
// The cell owns the only NiPointers we consult. Record values while its
// references are protected, then use scene addresses solely as lookup keys.
// Never increment/decrement a TESObjectREFR or keep a borrowed object.
template<class T> std::uintptr_t Key(T* p) { return reinterpret_cast<std::uintptr_t>(p); }
struct Owner {
    std::uintptr_t root{};
    unsigned form{}, base{}, radius{};
    bool actor{}, tree{}, movable{}, persistent{}, parent{}, alternate{}, excluded{};
    std::string model;
};

bool Excluded(RE::TESObjectREFR& ref) {
    return ref.IsDynamicForm() || ref.IsDisabled() || ref.IsDeleted() || ref.IsDestroyed() ||
        ref.IsMarkedForDeletion() || ref.extraList.HasType(RE::ExtraDataType::kRefrPath) ||
        ref.extraList.HasType(RE::ExtraDataType::kAnimGraphManager) ||
        ref.extraList.HasType(RE::ExtraDataType::kAttachRef);
}

Owner ReadOwner(RE::TESObjectREFR& ref, unsigned radius) {
    Owner result{};
    result.form = ref.GetFormID();
    result.radius = radius;
    auto* base = ref.GetBaseObject();
    result.actor = ref.IsActor();
    result.tree = base && base->Is(RE::FormType::Tree);
    result.movable = base && base->Is(RE::FormType::MovableStatic);
    auto* object = base ? base->As<RE::TESObjectSTAT>() : nullptr;
    if (!object) return result;
    result.base = object->GetFormID();
    if (auto* data = ref.loadedData) result.root = Key(data->data3D.get());
    if (!result.root) return result;
    result.alternate = object->numAlternateTextures != 0;
    result.persistent = ref.IsPersistent();
    result.parent = ref.extraList.HasType(RE::ExtraDataType::kEnableStateParent);
    result.excluded = Excluded(ref);
    if (const auto* path = object->GetModel()) result.model = path;
    return result;
}
struct Sample {
    std::uint64_t frame{}, generation{};
    unsigned world{}, cells{};
    int x{}, y{};
    ActiveCellMask mask;
    unsigned request{};
    unsigned depthTarget{};
    activecell::Owner observed{};
    std::unordered_map<std::uintptr_t, Owner> owners;
    std::unordered_set<std::uintptr_t> unique;
    std::unordered_set<unsigned> forms;
    unsigned normal{}, shadowMask{}, shadow{}, other{}, matched{}, actors{}, trees{}, movableBases{}, allSkin{}, allAlpha{},
        stat{}, skin{}, alpha{}, decal{}, control{}, pbrBit{}, environment{}, ownEmit{}, opaqueRing{}, opaqueRocks{},
        movable{}, unknown{}, parallax{}, projected{}, multiLight{}, maxLights{}, alt{}, rigid{}, simple{}, family{},
        ring{}, ringFewLights{}, rock{}, rockFewLights{}, parents{}, caster{}, receiver{}, ringUnverified{};
};
thread_local Sample sample;
thread_local unsigned lastRequest{};

struct Inspection {
    bool skin{}, alpha{}, decal{}, animated{}, moving{}, unknown{}, rigid{};
};

Inspection Inspect(RE::BSRenderPass& pass, std::uintptr_t root, bool alphaTest) {
    using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
    const auto* prop = pass.shaderProperty;
    const auto& data = pass.geometry->GetGeometryRuntimeData();
    const bool skin = data.skinInstance || (prop && prop->flags.any(Flag::kSkinned));
    const bool alpha = alphaTest || (data.alphaProperty &&
        (data.alphaProperty->GetAlphaTesting() || data.alphaProperty->GetAlphaBlending()));
    const bool decal = prop && prop->flags.any(Flag::kDecal, Flag::kDynamicDecal);
    bool animated = (prop && prop->GetControllers()) ||
        (data.alphaProperty && data.alphaProperty->GetControllers());
    bool moving = false, unknown = false, rooted = false;
    auto* node = static_cast<RE::NiAVObject*>(pass.geometry);
    for (unsigned n = 0; node && n < 64; ++n, node = node->parent) {
        animated |= node->GetControllers() || node->AsSwitchNode();
        if (node->collisionObject) {
            auto* collision = node->collisionObject->AsBhkNiCollisionObject();
            auto* body = collision && collision->body ? collision->body->AsBhkRigidBody() : nullptr;
            auto* rigid = body ? body->GetRigidBody() : nullptr;
            if (!rigid || rigid->motion.type.get() == RE::hkpMotion::MotionType::kInvalid) unknown = true;
            else if (rigid->motion.type.get() != RE::hkpMotion::MotionType::kFixed) moving = true;
        }
        if (Key(node) == root) { rooted = true; break; }
    }
    const bool rigid = root && rooted && !animated && !moving && !skin && !pass.geometry->AsDynamicTriShape() &&
        pass.geometry->GetType().get() == RE::BSGeometry::Type::kTriShape;
    return {skin, alpha, decal, animated, moving, unknown, rigid};
}

bool CanShade(RE::BSRenderPass& pass) {
    using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
    const auto* prop = pass.shaderProperty;
    return prop && prop->material && !prop->flags.any(Flag::kProjectedUV, Flag::kSnow, Flag::kMultiIndexSnow,
        Flag::kTreeAnim, Flag::kBillboard, Flag::kTwoSided, Flag::kRefraction, Flag::kTempRefraction,
        Flag::kLODObjects, Flag::kHDLODObjects, Flag::kLODLandscape);
}

void CountStatic(RE::BSRenderPass& pass, const Owner& value,
                 bool alphaTest, unsigned radius) {
    using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
    using Feature = RE::BSShaderMaterial::Feature;
    auto& s = sample;
    const bool outer = radius == 2;
    ++s.stat;
    const auto* prop = pass.shaderProperty;
    const auto [skin, alpha, decal, animated, moving, unknown, rigid] = Inspect(pass, value.root, alphaTest);
    const auto feature = prop && prop->material ? prop->material->GetFeature() : Feature::kNone;
    const bool para = feature == Feature::kParallax || feature == Feature::kParallaxOcc ||
        feature == Feature::kMultilayerParallax || (prop && prop->flags.any(
            Flag::kParallax, Flag::kParallaxOcclusion, Flag::kMultiLayerParallax));
    const bool snow = prop && prop->flags.any(Flag::kProjectedUV, Flag::kSnow, Flag::kMultiIndexSnow);
    // SLSF2_UNUSED01 (bit 23) is repurposed by True PBR. This is a hint, not a material identity.
    const bool pbr = prop && prop->flags.any(Flag::kMenuScreen);
    s.pbrBit += pbr;
    s.environment += feature == Feature::kEnvironmentMap || (prop && prop->flags.any(Flag::kEnvMap));
    s.ownEmit += prop && prop->flags.any(Flag::kOwnEmit);
    const bool parent = value.parent;
    s.skin += skin;
    s.alpha += alpha;
    s.decal += decal;
    s.control += animated;
    s.movable += moving;
    s.unknown += unknown;
    s.parallax += para;
    s.projected += snow;
    s.multiLight += pass.numLights > 1;
    s.maxLights = std::max<unsigned>(s.maxLights, pass.numLights);
    s.alt += value.alternate;
    s.parents += parent;
    s.caster += prop && prop->flags.any(Flag::kCastShadows);
    s.receiver += prop && prop->flags.any(Flag::kReceiveShadows);
    if (!rigid || value.excluded) return;
    s.rigid += !unknown;
    if (alpha || decal) return;
    const auto name = world::NormalizeVirtualPath(value.model);
    const bool rock = name.starts_with("landscape\\") || name.starts_with("meshes\\landscape\\")
                        ? name.contains("rock") || name.contains("cliff") : false;
    const bool architecture = name.starts_with("architecture\\") || name.starts_with("meshes\\architecture\\");
    if ((rock || architecture) && prop && pass.shader &&
        pass.shader->shaderType.get() == RE::BSShader::Type::Lighting) {
        // The original material stays bound. A black OwnEmit value or an
        // environment slot need not disqualify a binding survey.
        const bool eligible = !unknown && !parent && !value.persistent && !value.alternate && CanShade(pass);
        s.observed = {value.form, value.base, radius, rock, eligible, 0, false, value.model};
    }
    if (outer && !unknown && (rock || architecture)) {
        ++s.opaqueRing;
        s.opaqueRocks += rock;
    }
    if (!prop || !pass.shader || pass.shader->shaderType.get() != RE::BSShader::Type::Lighting ||
        feature != Feature::kDefault || para || snow || pbr || parent || value.alternate ||
        prop->flags.any(Flag::kTreeAnim, Flag::kBillboard, Flag::kTwoSided, Flag::kRefraction, Flag::kTempRefraction,
            Flag::kGlowMap, Flag::kOwnEmit, Flag::kExternalEmittance, Flag::kEnvMap, Flag::kLODObjects,
            Flag::kHDLODObjects, Flag::kLODLandscape, Flag::kVertexAlpha)) return;
    if (unknown) {
        s.ringUnverified += outer && (rock || architecture);
        return;
    }
    ++s.simple;
    if (!rock && !architecture) return;
    ++s.family;
    if (!outer) return;
    ++s.ring;
    s.unique.insert(Key(pass.geometry));
    s.forms.insert(value.form);
    s.rock += rock;
    if (pass.numLights <= 1 && !pass.numShadowLights) {
        ++s.ringFewLights;
        s.rockFewLights += rock;
    }
}
} // namespace

namespace {
activecell::Placement PlacementOf(RE::TESObjectREFR& ref, const activecell::GridIdentity::Cell& cell,
                                  unsigned slot, bool propsOnly) {
    using namespace activecell;
    if (!ref.loadedData) return {};
    const auto root = Key(ref.loadedData->data3D.get());
    if (!root) return {};
    auto* base = ref.GetBaseObject();
    if (!base || !base->Is(RE::FormType::Static)) return {};
    auto* object = base->As<RE::TESObjectSTAT>();
    if (!object || object->numAlternateTextures) return {};
    const auto* path = object->GetModel();
    const auto family = path ? Classify(path, propsOnly) : Family::Unknown;
    if (family == Family::Unknown || ref.IsPersistent() || ref.extraList.HasType(RE::ExtraDataType::kEnableStateParent) ||
        Excluded(ref)) return {};
    return {Key(&ref), root, ref.GetFormID(), object->GetFormID(), cell.form, cell.radius, family, slot};
}
} // namespace

// The grid and the owner index must describe the same attachment. Both
// arms check the grid, but only the active arm can build an owner index.
bool GridSnapshot(activecell::OwnerIndex& owners, RE::TESWorldSpace& world, RE::GridCellArray& grid,
                  const activecell::Plan& plan, activecell::Counts& counts, bool active) {
    using namespace activecell;
    if (grid.length != 5 || !grid.cells) return false;
    auto* center = grid.GetCell(2, 2);
    if (!center) return false;
    GridIdentity live;
    live.attachment = Attachment();
    {
        RE::BSSpinLockGuard lock(center->GetRuntimeData().spinLock);
        auto* pos = center->GetCoordinates();
        if (!pos) return false;
        live.x = counts.cellX = pos->cellX;
        live.y = counts.cellY = pos->cellY;
    }
    if (plan.route == Route::Stationary && (counts.cellX != plan.x || counts.cellY != plan.y)) return false;
    unsigned cells{};
    for (unsigned slot = 0; slot < 25; ++slot) {
        auto* cell = grid.GetCell(slot / 5, slot % 5);
        if (!cell) continue;
        auto& d = cell->GetRuntimeData();
        RE::BSSpinLockGuard lock(d.spinLock);
        auto* pos = cell->GetCoordinates();
        if (!pos || d.worldSpace != &world || !cell->IsAttached() || !d.loadedData ||
            !d.loadedData->refsFullyLoaded) continue;
        const int dx = pos->cellX - counts.cellX, dy = pos->cellY - counts.cellY;
        const auto radius = unsigned(std::max(std::abs(dx), std::abs(dy)));
        if (radius > 2) continue;
        const unsigned bit = 1u << ((dy + 2) * 5 + dx + 2);
        if (cells & bit) return false;
        cells |= bit;
        live.cells[slot] = {Key(cell), Key(d.loadedData), cell->GetFormID(), radius};
        ++counts.gridCount;
    }
    if (cells != (1u << 25) - 1 || live.attachment != Attachment()) return false;
    if (!active || owners.Matches(live)) return true;
    owners.Invalidate();
    owners.lookup.Reset();
    ++counts.rebuilds;
    for (unsigned slot = 0; slot < 25; ++slot) {
        const auto& id = live.cells[slot];
        if (id.radius < plan.ring) continue;
        auto* cell = grid.GetCell(slot / 5, slot % 5);
        if (!cell || id.cell != Key(cell)) return false;
        auto& d = cell->GetRuntimeData();
        RE::BSSpinLockGuard lock(d.spinLock);
        if (!cell->IsAttached() || Key(d.loadedData) != id.loaded || !d.loadedData->refsFullyLoaded) return false;
        static_assert(std::is_lvalue_reference_v<decltype(*d.references.begin())>);
        for (const auto& ref : d.references) {
            if (!ref) continue;
            const auto value = PlacementOf(*ref, id, slot, plan.propsOnly);
            if (!value.key || (plan.rocksOnly && value.family != Family::Rock)) continue;
            if (!owners.lookup.Add(value)) ++counts.overflow;
        }
    }
    if (live.attachment != Attachment() || counts.generation != Generation()) return false;
    owners.published = live;
    owners.ready = true;
    return true;
}

// A cached numeric match only nominates a draw. Immediately before
// substituting a proven cut, confirm ownership under the live cell lock.
// Use the shape's current user data only as a search key. The result from
// the locked cell is the sole source of a reference to inspect.
bool StillAttached(const activecell::GridIdentity& identity, const activecell::Placement& value,
                   RE::TESObjectREFR* current) {
    if (!current || Key(current) != value.key) return false;
    auto* tes = RE::TES::GetSingleton();
    auto* grid = tes ? tes->gridCells : nullptr;
    if (!grid || grid->length != 5 || !grid->cells || value.slot >= 25 ||
        identity.attachment != activecell::Attachment()) return false;
    auto* cell = grid->GetCell(value.slot / 5, value.slot % 5);
    const auto& id = identity.cells[value.slot];
    if (!cell || id.cell != Key(cell)) return false;
    auto& d = cell->GetRuntimeData();
    RE::BSSpinLockGuard lock(d.spinLock);
    if (!cell->IsAttached() || cell->GetFormID() != id.form || !d.loadedData ||
        Key(d.loadedData) != id.loaded || !d.loadedData->refsFullyLoaded) return false;
    using Pointer = RE::NiPointer<RE::TESObjectREFR>;
    static_assert(std::is_same_v<decltype(d.references), RE::BSTSet<Pointer>>);
    const auto& refs = d.references;
    const auto found = activecell::FindCellReference(refs, current);
    return found != refs.end() && found->get() == current &&
           PlacementOf(**found, id, value.slot, value.family == activecell::Family::Prop) == value;
}

activecell::Owner CheckStatic(RE::BSRenderPass& pass, const activecell::Placement& value) noexcept {
    if (!pass.geometry || !pass.shader || !pass.shaderProperty ||
        pass.shader->shaderType.get() != RE::BSShader::Type::Lighting) return {};
    const auto check = Inspect(pass, value.root, false);
    if (!check.rigid || check.unknown || check.alpha || check.decal || !CanShade(pass)) return {};
    if (value.family == activecell::Family::Prop) {
        using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
        if (pass.shaderProperty->flags.any(Flag::kGlowMap, Flag::kOwnEmit, Flag::kExternalEmittance,
                                          Flag::kVertexAlpha, Flag::kParallax, Flag::kMultiLayerParallax,
                                          Flag::kParallaxOcclusion)) return {};
    }
    return {value.form, value.base, value.radius, value.family == activecell::Family::Rock, true};
}

void Begin(RE::TESWorldSpace& world, RE::GridCellArray& grid, std::uint64_t frame,
           ID3D11DeviceContext* context, bool reference) try {
    const auto generation = activecell::Generation();
    if (grid.length != 5 || !grid.cells) return;
    activecell::Target target{};
    unsigned request{};
    try {
        std::ifstream input(autocook::UserFolder() / L"ActiveCell.request");
        unsigned id{};
        if (input >> id && id > lastRequest && id <= 9999) request = id;
    } catch (const std::exception& e) {
        spdlog::warn("[ActiveCapture] {}", e.what());
    }
    if (!reference && !request) {
        try {
            std::ifstream input(autocook::UserFolder() / L"ActiveCell.run");
            if (!(input >> target.id >> std::hex >> target.form >> std::dec >> target.triangles >> target.cull) ||
                !target.id || target.id > 9999 || activecell::Completed(target.id) || !target.form ||
                !target.triangles || target.triangles > UINT16_MAX || target.cull > 15) return;
            input >> std::ws;
            if (!input.eof()) {
                std::string action;
                if (!(input >> action >> target.maxPixels)) return;
                if (!target.SetPairedMode(action) || !(input >> std::ws).eof()) return;
            }
        } catch (...) { return; }
    }
    auto* center = grid.GetCell(2, 2);
    if (!center) return;
    auto& s = sample;
    s = {};
    s.frame = frame;
    s.generation = generation;
    s.depthTarget = target.paired ? target.form : 0;
    s.world = world.GetFormID();
    s.mask.Reset(s.world);
    {
        RE::BSSpinLockGuard lock(center->GetRuntimeData().spinLock);
        auto* pos = center->GetCoordinates();
        if (!pos) return;
        s.x = pos->cellX;
        s.y = pos->cellY;
    }
    for (unsigned x = 0; x < 5; ++x) {
        for (unsigned y = 0; y < 5; ++y) {
            auto* cell = grid.GetCell(x, y);
            if (!cell) continue;
            auto& d = cell->GetRuntimeData();
            int radius;
            {
                RE::BSSpinLockGuard lock(d.spinLock);
                auto* pos = cell->GetCoordinates();
                if (!pos || d.worldSpace != &world || !cell->IsAttached() || !d.loadedData ||
                    !d.loadedData->refsFullyLoaded) continue;
                radius = std::max(std::abs(pos->cellX - s.x), std::abs(pos->cellY - s.y));
                if (radius > 2) continue;
                s.mask.Exclude(pos->cellX, pos->cellY);
                static_assert(std::is_lvalue_reference_v<decltype(*d.references.begin())>);
                for (const auto& ref : d.references) {
                    if (!ref || (target.id && ref->GetFormID() != target.form)) continue;
                    s.owners.try_emplace(Key(ref.get()), ReadOwner(*ref, unsigned(radius)));
                }
            }
            ++s.cells;
        }
    }
    if (s.generation != activecell::Generation()) {
        s = {};
        return;
    }
    if (s.mask.excludedCount == 25) s.request = request;
    if (s.mask.excludedCount == 25 || reference)
        activecell::Begin(context, frame, s.request, target, generation);
    sampling = true;
} catch (...) {
    // An allocation failure or stale diagnostic must leave the game on
    // the ordinary draw path and must not retain a partial owner table.
    sampling = false;
    sample = {};
    activecell::Reset();
}

bool CaptureRequested() { return sampling && sample.request != 0 && sample.generation == activecell::Generation(); }

void Capture(SkyrimFrameSnapshot& f) {
    auto& s = sample;
    if (!CaptureRequested() || f.worldspaceFormId != s.world || f.parentLod || f.isWaterReflectionPass) return;
    const auto id = std::exchange(s.request, 0u);
    lastRequest = id;
    try {
        f.activeCells = &s.mask;
        auto params = NaniteRuntimeBackend::MakeRenderParams(f, false);
        params.viewport.MinDepth = 0.f;
        params.viewport.MaxDepth = 1.f;
        auto file = autocook::UserFolder() / std::format(L"ActiveCell-{}.snview", id);
        viewer::CaptureReplay(file, *f.context, params, s.world, f.settings.grassMaxDistance);
        viewer::CaptureSceneColor(file.replace_extension(".rgba16f"), *f.context, params);
        spdlog::info("[ActiveCapture] id={} frame={} center={},{} native depth and HDR saved", id, s.frame, s.x, s.y);
    } catch (const std::exception& e) {
        spdlog::warn("[ActiveCapture] id={} {}", id, e.what());
    }
}

activecell::Owner Observe(RE::BSRenderPass& pass, bool alphaTest, unsigned mode) try {
    auto& s = sample;
    if (s.generation != activecell::Generation()) return {};
    using Mode = RE::BSShaderAccumulator::RENDER_MODE;
    switch (static_cast<Mode>(mode)) {
    case Mode::kNormal: break;
    case Mode::kShadowMask: ++s.shadowMask; break;
    case Mode::kShadowMapPlain:
    case Mode::kShadowMapClamped:
    case Mode::kShadowMapCube:
    case Mode::kShadowMapPb: ++s.shadow; return {};
    default: ++s.other; break;
    }
    if (static_cast<Mode>(mode) != Mode::kNormal) {
        if ((!s.request && (!s.depthTarget || static_cast<Mode>(mode) != Mode::kShadowMask)) ||
            pass.geometry->GetType().get() != RE::BSGeometry::Type::kTriShape) return {};
        const auto it = s.owners.find(Key(pass.geometry->GetUserData()));
        if (it == s.owners.end() || !it->second.base) return {};
        const auto& v = it->second;
        if (s.depthTarget && (v.form != s.depthTarget || alphaTest || v.excluded ||
                                  !v.root || v.parent || v.persistent || v.alternate)) return {};
        return {v.form, v.base, v.radius, false, false, mode, false, v.model};
    }
    ++s.normal;
    const auto it = s.owners.find(Key(pass.geometry->GetUserData()));
    if (it == s.owners.end()) return {};
    ++s.matched;
    const auto& v = it->second;
    const auto& data = pass.geometry->GetGeometryRuntimeData();
    s.allSkin += data.skinInstance || (pass.shaderProperty &&
        pass.shaderProperty->flags.any(RE::BSShaderProperty::EShaderPropertyFlag::kSkinned));
    s.allAlpha += alphaTest || (data.alphaProperty &&
        (data.alphaProperty->GetAlphaTesting() || data.alphaProperty->GetAlphaBlending()));
    s.actors += v.actor;
    s.trees += v.tree;
    s.movableBases += v.movable;
    s.observed = {};
    if (v.base) CountStatic(pass, v, alphaTest, v.radius);
    if (s.request && v.base && !s.observed.ref &&
        pass.geometry->GetType().get() == RE::BSGeometry::Type::kTriShape)
        return {v.form, v.base, v.radius, false, false, mode, true, v.model};
    return s.observed;
} catch (...) {
    return {};
}

void End() {
    if (!sampling) return;
    sampling = false;
    activecell::End();
    auto& s = sample;
    spdlog::info("[ActiveCell] frame={} world={:08X} x={} y={} cells={} refs={} normal={} shadowMask={} shadow={} "
        "other={} matched={} stat={} skin={} alpha={} decal={} controlled={} moving={} unknown={} parallax={} "
        "projected={} multiLight={} maxLights={} alt={} parents={} caster={} receiver={} rigid={} simple={} "
        "family={} ring={} unique={} forms={} ringFewLights={} rock={} rockFewLights={} ringUnverified={} "
        "actors={} trees={} mstt={} allSkin={} allAlpha={} pbrBit={} env={} ownEmit={} opaqueRing={} opaqueRocks={}",
        s.frame, s.world, s.x, s.y, s.cells, s.owners.size(), s.normal, s.shadowMask, s.shadow, s.other, s.matched,
        s.stat, s.skin, s.alpha, s.decal, s.control, s.movable, s.unknown, s.parallax, s.projected, s.multiLight,
        s.maxLights, s.alt, s.parents, s.caster, s.receiver, s.rigid, s.simple, s.family, s.ring, s.unique.size(),
        s.forms.size(), s.ringFewLights, s.rock, s.rockFewLights, s.ringUnverified,
        s.actors, s.trees, s.movableBases, s.allSkin, s.allAlpha, s.pbrBit,
        s.environment, s.ownEmit, s.opaqueRing, s.opaqueRocks);
    s = {};
}
} // namespace snan::skse::census
