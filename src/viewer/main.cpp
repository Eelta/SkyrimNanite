// SkyrimNanite Stage 1 viewer.
//
//   SkyrimNaniteViewer.exe [file.snan | folder ...]
//       Interactive Win32 + ImGui free-cam viewer.
//   SkyrimNaniteViewer.exe --benchmark [--instances 100000] [--width 2560] [--height 1440] [--snan-dir <dir>]
//                          [--frames 30] [--warmup 30] [--threshold 1.0] [--standard-z] [--no-hiz] [--no-cone]
//       Headless GPU benchmark on the Tamriel-scale scene; prints per-pass GPU timings and exits with 0.
//   SkyrimNaniteViewer.exe [--benchmark] --tamriel-swld <world.swld> --tamriel-manifest <world.sman>
//                          [--tamriel-atlas <diffuse.satl>] [--cam-pos x,y,z] [--cam-target x,y,z]
//       Real cooked Skyrim world (Stage 2a placements + Stage 2c .snan cache + GPU diffuse atlas).
//                          [--tamriel-grass <grass.sgrs>] [--grass-distance 24000] [--no-grass]
//       Real cooked Skyrim world (Stage 2a placements + Stage 2c .snan cache + GPU diffuse atlas + NGIO distant grass).
//   Any mode: [--pool-mb N] [--stream-mb N] [--in-ram-streaming]
//       GPU paged cluster geometry streaming: pinned root groups + a fixed N MB LRU pool (0 = static full upload),
//       uploading at most --stream-mb MB per frame (default 8). Real worlds stream non-root groups straight from the
//       .snan files on disk (background DiskPageLoader); --in-ram-streaming keeps the Stage 2d-B CPU backing store.

#include "pipeline/DistantTextureAtlas.h"
#include "viewer/BenchmarkSamples.h"
#include "viewer/D3D11NaniteRenderer.h"
#include "viewer/SceneBuilder.h"
#include "viewer/StandaloneD3D11.h"
#include "viewer/TerrainBenchmarkViews.h"
#include "viewer/TerrainProof.h"

#include <xxhash.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <windows.h>
#include <windowsx.h>
#include <psapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

using namespace DirectX;
using namespace snan::viewer;

namespace
{
    struct Options
    {
        bool benchmark = false;
        std::filesystem::path rasterBenchmark;
        bool profileRaster = false;
        bool rasterMatrix = false;
        bool pipelineRaster = false;
        bool visibilityOnly = false;
        bool doubleTriangleCapacity = false;
        bool softwareRaster = false;
        bool forceSm5Raster = false;
        std::uint32_t instances = 100000;
        std::uint32_t width = 2560;
        std::uint32_t height = 1440;
        std::uint32_t frames = 30;
        std::uint32_t warmup = 30;
        float threshold = 1.0f;
        bool reverseZ = true;
        bool hiz = true;
        bool cone = true;
        bool widthSet = false;
        bool heightSet = false;
        std::string sceneName = "tamriel";
        std::string view = "ground";
        std::uint32_t poolMB = 0;
        std::uint32_t streamMB = 8;
        std::string screenshot;
        std::string depthDump;
        std::filesystem::path captureRoute, captureRgba;
        bool tamrielLand = false;
        std::filesystem::path virtualTerrain;
        TerrainView terrainView;
        bool warp = false;
        std::filesystem::path terrainList, terrainOutput;
        std::vector<benchmark::TerrainPose> terrainPoses;
        bool verifyTerrain = false;
        bool terrainTurns = false;
        bool terrainTravel = false;
        bool frameCountsSet = false;
        bool d3dDebug = false;
        DebugMode debugMode = DebugMode::Lit;
        std::vector<std::filesystem::path> snanPaths;
        std::filesystem::path tamrielSwld;
        std::filesystem::path tamrielManifest;
        std::filesystem::path tamrielAtlas;
        std::filesystem::path normalAtlas;
        bool snow = true;
        float snowStrength = 1.f;
        float canopyFadeDistance = 0.f;
        std::filesystem::path tamrielGrass;
        float grassDistance = 24000.0f;
        bool grass = true;
        bool inRamStreaming = false;
        bool camPosSet = false;
        bool camTargetSet = false;
        XMFLOAT3 camPos{};
        XMFLOAT3 camTarget{};
        [[nodiscard]] bool RealTamriel() const { return !tamrielSwld.empty() && !tamrielManifest.empty(); }
    };

    bool ParseVec3(const char* text, XMFLOAT3& out)
    {
        float v[3];
        if (sscanf_s(text, "%f,%f,%f", &v[0], &v[1], &v[2]) != 3) {
            std::fprintf(stderr, "Expected x,y,z but got '%s'\n", text);
            return false;
        }
        out = { v[0], v[1], v[2] };
        return true;
    }

    bool ParseArgs(int argc, char** argv, Options& o)
    {
        for (int i = 1; i < argc; ++i) {
            const std::string a = argv[i];
            auto next = [&](const char* name) -> const char* {
                if (i + 1 >= argc) {
                    std::fprintf(stderr, "Missing value for %s\n", name);
                    return nullptr;
                }
                return argv[++i];
            };
            if (a == "--benchmark") {
                o.benchmark = true;
            } else if (a == "--raster-benchmark") {
                const char* dir = next("--raster-benchmark");
                if (!dir || !*dir) return false;
                o.rasterBenchmark = dir;
                o.benchmark = true;
            } else if (a == "--raster-matrix") {
                o.rasterMatrix = true;
            } else if (a == "--profile-raster") {
                o.profileRaster = true;
            } else if (a == "--pipeline-raster") {
                o.pipelineRaster = true;
            } else if (a == "--visibility-only") {
                o.visibilityOnly = true;
            } else if (a == "--double-triangle-capacity") {
                o.doubleTriangleCapacity = true;
            } else if (a == "--sw-raster" || a == "--sw-raster-sm5") {
                o.softwareRaster = true;
                o.forceSm5Raster = a == "--sw-raster-sm5";
            } else if (a == "--capture-route") {
                const char* route = next("--capture-route");
                if (!route) return false;
                const char* output = next("--capture-route");
                if (!output) return false;
                o.captureRoute = route;
                o.captureRgba = output;
                o.benchmark = true;
            } else if (a == "--tamriel-land") {
                o.tamrielLand = true;
            } else if (a == "--virtual-terrain") {
                const char* v = next("--virtual-terrain");
                if (!v) return false;
                o.virtualTerrain = v;
            } else if (a == "--warp") {
                o.warp = true;
            } else if (a == "--terrain-views") {
                const char* list = next("--terrain-views");
                const char* output = next("--terrain-views");
                if (!list || !*list || !output || !*output || !o.terrainList.empty()) return false;
                o.benchmark = true;
                o.terrainList = list;
                o.terrainOutput = output;
            } else if (a == "--terrain-travel") {
                o.terrainTravel = true;
            } else if (a == "--terrain-grid") {
                const char* v = next("--terrain-grid");
                int x{}, y{};
                char trailing{};
                if (!v || sscanf_s(v, "%d,%d%c", &x, &y, &trailing, 1u) != 2 || x < -128 || x >= 128 || y < -128 || y >= 128)
                    return false;
                o.terrainView.grid.emplace(x, y);
            } else if (a == "--verify-terrain" || a == "--verify-terrain-turns") {
                o.verifyTerrain = o.benchmark = true;
                o.terrainTurns |= a == "--verify-terrain-turns";
            } else if (a == "--terrain-albedo") {
                o.terrainView.albedoOnly = true;
            } else if (a == "--terrain-enb-material") {
                o.terrainView.enbMaterial = true;
            } else if (a == "--instances") {
                const char* v = next("--instances");
                if (!v) return false;
                o.instances = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
            } else if (a == "--width") {
                const char* v = next("--width");
                if (!v) return false;
                o.width = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
                o.widthSet = true;
            } else if (a == "--height") {
                const char* v = next("--height");
                if (!v) return false;
                o.height = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
                o.heightSet = true;
            } else if (a == "--frames") {
                o.frameCountsSet = true;
                const char* v = next("--frames");
                if (!v) return false;
                o.frames = std::max(1u, static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)));
            } else if (a == "--warmup") {
                o.frameCountsSet = true;
                const char* v = next("--warmup");
                if (!v) return false;
                o.warmup = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
            } else if (a == "--threshold") {
                const char* v = next("--threshold");
                if (!v) return false;
                o.threshold = static_cast<float>(std::atof(v));
            } else if (a == "--snan-dir") {
                const char* v = next("--snan-dir");
                if (!v) return false;
                o.snanPaths.emplace_back(v);
            } else if (a == "--scene") {
                const char* v = next("--scene");
                if (!v) return false;
                o.sceneName = v;
            } else if (a == "--pool-mb") {
                const char* v = next("--pool-mb");
                if (!v) return false;
                o.poolMB = static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10));
            } else if (a == "--stream-mb") {
                const char* v = next("--stream-mb");
                if (!v) return false;
                o.streamMB = std::max<std::uint32_t>(static_cast<std::uint32_t>(std::strtoul(v, nullptr, 10)), 1u);
            } else if (a == "--d3d-debug") {
                std::fprintf(stderr, "Standalone D3D11 debug devices are disabled.\n");
                return false;
            } else if (a == "--view") {
                const char* v = next("--view");
                if (!v) return false;
                o.view = v;
            } else if (a == "--depth-dump") {
                const char* v = next("--depth-dump");
                if (!v) return false;
                o.depthDump = v;
            } else if (a == "--screenshot") {
                const char* v = next("--screenshot");
                if (!v) return false;
                o.screenshot = v;
            } else if (a == "--debug-mode") {
                const char* v = next("--debug-mode");
                if (!v) return false;
                const std::string m = v;
                const char* names[] = { "lit", "clusterid", "lodlevel", "normals", "overdraw", "wireframe", "raster", "triangles" };
                bool found = false;
                for (int k = 0; k < IM_ARRAYSIZE(names); ++k) {
                    if (m == names[k]) {
                        o.debugMode = static_cast<DebugMode>(k);
                        found = true;
                    }
                }
                if (!found) {
                    std::fprintf(stderr, "Unknown debug mode: %s\n", v);
                    return false;
                }
            } else if (a == "--tamriel-swld") {
                const char* v = next("--tamriel-swld");
                if (!v) return false;
                o.tamrielSwld = v;
            } else if (a == "--tamriel-manifest") {
                const char* v = next("--tamriel-manifest");
                if (!v) return false;
                o.tamrielManifest = v;
            } else if (a == "--tamriel-atlas") {
                const char* v = next("--tamriel-atlas");
                if (!v) return false;
                o.tamrielAtlas = v;
            } else if (a == "--tamriel-normal") {
                const char* v = next("--tamriel-normal");
                if (!v) return false;
                o.normalAtlas = v;
            } else if (a == "--no-snow") {
                o.snow = false;
            } else if (a == "--snow-strength" || a == "--tree-canopy-fade-distance") {
                const char* v = next(a.c_str());
                if (!v) return false;
                char* end = nullptr;
                const float amount = std::strtof(v, &end);
                if (end == v || *end || !std::isfinite(amount)) return false;
                if (a == "--snow-strength") {
                    if (amount < 0.f || amount > 1.f) return false;
                    o.snowStrength = amount;
                } else {
                    if (amount != 0.f && (amount < 1.f || amount > 200000.f)) return false;
                    o.canopyFadeDistance = amount;
                }
            } else if (a == "--tamriel-grass") {
                const char* v = next("--tamriel-grass");
                if (!v) return false;
                o.tamrielGrass = v;
            } else if (a == "--grass-distance") {
                const char* v = next("--grass-distance");
                if (!v) return false;
                o.grassDistance = static_cast<float>(std::atof(v));
            } else if (a == "--no-grass") {
                o.grass = false;
            } else if (a == "--in-ram-streaming") {
                o.inRamStreaming = true;
            } else if (a == "--cam-pos") {
                const char* v = next("--cam-pos");
                if (!v || !ParseVec3(v, o.camPos)) return false;
                o.camPosSet = true;
            } else if (a == "--cam-target") {
                const char* v = next("--cam-target");
                if (!v || !ParseVec3(v, o.camTarget)) return false;
                o.camTargetSet = true;
            } else if (a == "--standard-z") {
                o.reverseZ = false;
            } else if (a == "--no-hiz") {
                o.hiz = false;
            } else if (a == "--no-cone") {
                o.cone = false;
            } else if (a == "--help" || a == "-h") {
                std::printf("Usage: SkyrimNaniteViewer [--benchmark [--instances N] [--width W] [--height H] [--snan-dir DIR]\n"
                            "                           [--frames N] [--warmup N] [--threshold PX] [--standard-z] [--no-hiz] [--no-cone]\n"
                            "                           [--scene tamriel|wall|hero|micro] [--view ground|vista] [--sw-raster|--sw-raster-sm5] [--debug-mode lit|clusterid|lodlevel|normals|overdraw|wireframe|raster|triangles]\n"
                            "                           [--capture-route camera.txt out.rgba] [--tamriel-land]\n"
                            "                           [--double-triangle-capacity] (two index windows for large raster comparisons)\n"
                            "                           [--raster-benchmark DIR [--profile-raster] [--pipeline-raster] [--visibility-only]] (3 rotated runs, 2 and 1 px, static residency)\n"
                            "                           [--raster-matrix] (benchmark 1080p, 1440p and 3840x1080 on one device, add micro after real Tamriel)\n"
                            "                           [--virtual-terrain world.svt [--terrain-grid cellX,cellY | --terrain-views LIST NEW_DIR]\n"
                            "                            [--verify-terrain | --verify-terrain-turns | --terrain-travel] [--terrain-albedo] [--terrain-enb-material] [--warp]]\n"
                            "                           [--screenshot out.bmp] [--depth-dump out.f32] [--d3d-debug]] [--pool-mb N] [--stream-mb N]\n"
                            "                          [--tamriel-swld W.swld --tamriel-manifest W.sman [--tamriel-atlas D.satl] [--tamriel-normal N.satl] [--no-snow]\n"
                            "                           [--snow-strength N] [--tree-canopy-fade-distance N]\n"
                            "                           [--tamriel-grass grass.sgrs] [--grass-distance U] [--no-grass] [--in-ram-streaming]\n"
                            "                           [--cam-pos x,y,z] [--cam-target x,y,z]]\n"
                            "                          [file.snan | folder ...]\n");
                std::exit(0);
            } else if (!a.empty() && a[0] == '-') {
                std::fprintf(stderr, "Unknown option: %s\n", a.c_str());
                return false;
            } else {
                o.snanPaths.emplace_back(a);
            }
        }
        if (o.rasterMatrix) {
            if (o.rasterBenchmark.empty() || o.d3dDebug || o.visibilityOnly || o.widthSet || o.heightSet) {
                std::fprintf(stderr, "Use --raster-matrix with --raster-benchmark DIR. The matrix selects sizes and visibility modes on one non-debug device.\n");
                return false;
            }
            o.width = 1920;
            o.height = 1080;
            o.doubleTriangleCapacity = true;
            o.profileRaster = true;
            o.pipelineRaster = true;
        }
        if ((!o.rasterBenchmark.empty() && (o.poolMB || !o.captureRoute.empty() || !o.reverseZ ||
            !o.screenshot.empty() || !o.depthDump.empty() || o.softwareRaster)) ||
            ((o.profileRaster || o.pipelineRaster || o.visibilityOnly || o.doubleTriangleCapacity) && o.rasterBenchmark.empty())) {
            std::fprintf(stderr, "Raster comparison runs all modes with static residency and reverse Z. Use --raster-benchmark DIR alone for captures.\n");
            return false;
        }
        if (!o.captureRoute.empty() && (!o.RealTamriel() || o.poolMB || o.captureRgba.empty() || o.captureRoute == o.captureRgba)) {
            std::fprintf(stderr, "Route capture requires a cooked Tamriel scene, static geometry and a distinct output file.\n");
            return false;
        }
        if ((!o.virtualTerrain.empty() && (o.tamrielLand || !o.reverseZ || (o.RealTamriel() && o.verifyTerrain))) ||
            ((o.verifyTerrain || o.terrainView.grid || o.terrainView.albedoOnly || o.terrainView.enbMaterial) &&
             o.virtualTerrain.empty())) {
            std::fprintf(stderr, "Use --virtual-terrain FILE with reverse Z. Verification requires a terrain-only scene.\n");
            return false;
        }
        if ((o.warp || !o.terrainList.empty()) &&
            (!o.benchmark || o.virtualTerrain.empty() || !o.tamrielSwld.empty() || !o.tamrielManifest.empty() ||
             !o.snanPaths.empty() || !o.width || !o.height || !(o.threshold > 0 && std::isfinite(o.threshold)))) {
            std::fprintf(stderr, "Use --warp or --terrain-views only with a terrain-only benchmark.\n");
            return false;
        }
        if (o.terrainTravel) {
            if (!o.warp || o.terrainList.empty() || o.verifyTerrain || o.frameCountsSet || o.debugMode != DebugMode::Lit) {
                std::fprintf(stderr, "--terrain-travel needs --warp and --terrain-views without warmup, frame counts, debug or verification draws.\n");
                return false;
            }
            o.warmup = 0;
            o.frames = 1;
        }
        if (!o.terrainList.empty()) {
            if (o.camPosSet || o.camTargetSet || o.terrainView.grid || !o.screenshot.empty() || !o.depthDump.empty()) {
                std::fprintf(stderr, "--terrain-views supplies the cameras, grids and output paths.\n");
                return false;
            }
            // Validate the complete route before creating a D3D11 device or writing a capture.
            try {
                std::ifstream input(o.terrainList);
                const auto* replay = o.warp && !o.terrainTravel ? &o.terrainList : nullptr;
                o.terrainPoses = benchmark::ReadTerrainViews(input, replay, o.width, o.height);
                if (o.terrainTravel && o.terrainPoses.size() < 2)
                    throw std::runtime_error("Terrain travel requires at least two ordinary views");
                if (!std::filesystem::create_directory(o.terrainOutput))
                    throw std::runtime_error("Terrain capture requires a new output directory");
            } catch (const std::exception& e) {
                std::fprintf(stderr, "%s\n", e.what());
                return false;
            }
        }
        return true;
    }

    Scene TerrainScene(const Options& o)
    {
        Scene scene;
        scene.name = "Virtual terrain";
        scene.cameraPosition = {30208, -16400, 7800};
        scene.cameraTarget = {-18000, -27500, 1200};
        if (o.camPosSet) scene.cameraPosition = o.camPos;
        if (o.camTargetSet) scene.cameraTarget = o.camTarget;
        return scene;
    }

    VirtualTerrainPass* LoadTerrain(const Options& o, D3D11NaniteRenderer& renderer, const Scene& scene)
    {
        auto pass = VirtualTerrainPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR), o.virtualTerrain,
                                            o.RealTamriel() ? 0x3cu : 0u, scene.loadOrderHash);
        pass->SetView(o.terrainView);
        if ((o.terrainView.albedoOnly || o.terrainView.enbMaterial) && !pass->HasMaterials())
            throw std::runtime_error("This view requires a virtual terrain material cache");
        const auto horizon = o.virtualTerrain.parent_path() / "terrain.sthf";
        if (std::filesystem::exists(horizon) &&
            !renderer.SetTerrain(snan::world::LoadTerrain(horizon, pass->Data().world, pass->Data().order), true))
            throw std::runtime_error("Unable to load virtual terrain shadow grid");
        auto* result = pass.get();
        renderer.SetVirtualTerrain(std::move(pass));
        return result;
    }

    bool LoadViewerLand(const Options& o, D3D11NaniteRenderer& renderer, const Scene& scene)
    {
        try {
            if (!o.virtualTerrain.empty()) return LoadTerrain(o, renderer, scene) != nullptr;
            if (!o.tamrielLand) return true;
            renderer.SetLandSurface(LandPass::Load(renderer.Device(), StandaloneShaders(SNAN_SHADER_DIR),
                o.tamrielSwld.parent_path(), 0x3cu, scene.loadOrderHash, true));
            return true;
        } catch (const std::exception& e) {
            std::fprintf(stderr, "Tamriel LAND load failed: %s\n", e.what());
            return false;
        }
    }

    Camera CameraFromScene(const Scene& scene)
    {
        Camera cam;
        cam.position = scene.cameraPosition;
        const XMVECTOR fwd = XMVector3Normalize(XMLoadFloat3(&scene.cameraTarget) - XMLoadFloat3(&scene.cameraPosition));
        XMStoreFloat3(&cam.forward, fwd);
        cam.zFar = scene.zFar;
        return cam;
    }

    struct ProcessMemory
    {
        double privateMB = 0.0;
        double workingSetMB = 0.0;
        double peakWorkingSetMB = 0.0;
        double peakPrivateMB = 0.0;
    };

    ProcessMemory QueryProcessMemory()
    {
        PROCESS_MEMORY_COUNTERS_EX pmc{};
        pmc.cb = sizeof(pmc);
        ProcessMemory m;
        if (GetProcessMemoryInfo(GetCurrentProcess(), reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&pmc), sizeof(pmc))) {
            m.privateMB = static_cast<double>(pmc.PrivateUsage) / 1048576.0;
            m.workingSetMB = static_cast<double>(pmc.WorkingSetSize) / 1048576.0;
            m.peakWorkingSetMB = static_cast<double>(pmc.PeakWorkingSetSize) / 1048576.0;
            m.peakPrivateMB = static_cast<double>(pmc.PeakPagefileUsage) / 1048576.0;
        }
        return m;
    }

    bool UseDiskBackedGeometry(const Options& o)
    {
        return o.poolMB > 0 && !o.inRamStreaming;
    }

    // Loads the real cooked world (if requested) and applies --cam-pos / --cam-target overrides.
    bool BuildRequestedScene(const Options& o, D3D11NaniteRenderer& renderer, Scene& scene,
        std::uint64_t& atlasBytes, std::string& err)
    {
        if (!o.RealTamriel()) {
            return false;
        }
        snan::pipeline::SnanTextureAtlas atlas;
        RealTamrielLoadOptions loadOptions;
        loadOptions.diskBackedGeometry = UseDiskBackedGeometry(o);
        if (!BuildRealTamrielScene(o.tamrielSwld, o.tamrielManifest, o.tamrielAtlas, scene, &atlas, &err, loadOptions)) {
            return false;
        }
        renderer.ClearGrass();
        renderer.SetDistantGrass(o.grass, o.grassDistance);
        snan::SgrsGrassCache grass;
        std::string grassErr;
        std::vector<std::uint32_t> slices;
        snan::pipeline::GrassLod lod;
        bool useGrass = false;
        if (o.grass && !o.tamrielGrass.empty()) {
            if (!snan::LoadSgrsFile(o.tamrielGrass, grass, &grassErr)) {
                std::fprintf(stderr, "Grass cache %s not loaded: %s\n", o.tamrielGrass.string().c_str(), grassErr.c_str());
            } else {
                slices = ResolveGrassDiffuseSlices(grass, atlas);
                useGrass = true;
                const auto lodFile = o.tamrielGrass.parent_path() / "grass.slod";
                std::error_code ec;
                if (std::filesystem::exists(lodFile, ec)) {
                    try {
                        lod = snan::pipeline::LoadGrassLod(lodFile, grass, atlas, slices);
                    } catch (const std::exception& e) {
                        std::fprintf(stderr, "Ignoring optional grass LOD: %s\n", e.what());
                    }
                }
            }
        }
        const auto atlasCount = atlas.paths.size();
        atlasBytes = atlas.pixels.size();
        snan::pipeline::AtlasViews views{};
        if (atlasCount) {
            try {
                auto upload = PrepareDiffuseUpload(std::move(atlas), scene, slices, lod);
                views = upload.Upload(renderer.Device());
                atlasBytes -= upload.BytesSaved();
            } catch (const std::exception& e) {
                err = std::string("Atlas upload failed: ") + e.what();
                return false;
            }
        }
        renderer.SetDiffuseAtlas(views[0].Get(), views[1].Get());
        if (useGrass) {
            const auto textured = static_cast<std::size_t>(std::count_if(slices.begin(), slices.end(), [](std::uint32_t v) { return v != 0u; }));
            if (!renderer.UploadGrassCache(std::move(grass), slices, &grassErr, &lod)) {
                std::fprintf(stderr, "Grass upload failed: %s\n", grassErr.c_str());
            } else {
                const auto& gi = renderer.GrassInfo();
                std::printf("  distant grass      : %u meshes (%zu textured), %u cells, %llu instances, %.1f MB CPU, max distance %.0f\n",
                    gi.meshCount, textured, gi.cellCount, static_cast<unsigned long long>(gi.instanceCount), gi.cpuMB, gi.maxDistance);
            }
        }
        renderer.SetNormalAtlas(nullptr);
        renderer.SetMaterialDetail(!o.normalAtlas.empty(), o.snow, 0, o.snowStrength, o.canopyFadeDistance);
        if (!o.normalAtlas.empty()) {
            try {
                auto normals = snan::pipeline::SnanTextureAtlas::Load(o.normalAtlas);
                ResolveNormalAtlas(scene, normals);
                const auto bytes = normals.pixels.size();
                const snan::pipeline::AtlasUpload upload(std::move(normals));
                const auto normalViews = upload.Upload(renderer.Device());
                renderer.SetNormalAtlas(normalViews[0].Get(), normalViews[1].Get());
                std::printf("  normal atlas       : %.1f MiB, %u mapped materials\n", (bytes - upload.BytesSaved()) / 1048576.0, scene.normalMaterials);
            } catch (const std::exception& e) {
                err = std::string("Normal atlas failed: ") + e.what();
                return false;
            }
        }
        std::printf("  directional snow   : %u eligible placements (%s)\n", scene.snowInstances, o.snow ? "enabled" : "disabled");
        std::printf("  real world         : %zu placements (%u uncooked/non-renderable skipped, %u markers/FX filtered)\n"
                    "                       %zu unique meshes, %u/%u materials textured, atlas %zu slices\n"
                    "                       alpha-blend FX filter: %u submeshes removed (%u meshes entirely FX)\n"
                    "                       geometry loaded into RAM %.1f MiB, left on disk %.1f MiB (%s), %.1f MiB read\n",
            scene.instances.size(), scene.skippedInstances, scene.filteredInstances, scene.assets.size(), scene.texturedMaterials,
            scene.totalMaterials, atlasCount, scene.fxFilteredSubmeshes, scene.fxFilteredMeshes,
            static_cast<double>(scene.residentGeometryBytes) / 1048576.0, static_cast<double>(scene.onDiskGeometryBytes) / 1048576.0,
            scene.diskStore ? "disk-backed streaming: metadata + roots only" : "full in-RAM load", static_cast<double>(scene.diskBytes) / 1048576.0);
        return true;
    }

    void ApplyCameraOverrides(const Options& o, Scene& scene)
    {
        if (o.camPosSet) {
            scene.cameraPosition = o.camPos;
        }
        if (o.camTargetSet) {
            scene.cameraTarget = o.camTarget;
        }
    }

    XMFLOAT3 RotateYaw(const XMFLOAT3& f, float yaw)
    {
        const float c = std::cos(yaw), s = std::sin(yaw);
        return { f.x * c - f.y * s, f.x * s + f.y * c, f.z };
    }

    bool SaveBmp(const std::string& path, const std::vector<std::uint32_t>& rgba, std::uint32_t w, std::uint32_t h)
    {
        FILE* f = nullptr;
        if (fopen_s(&f, path.c_str(), "wb") != 0 || !f) {
            return false;
        }
        const std::uint32_t rowBytes = w * 3u;
        const std::uint32_t pad = (4u - rowBytes % 4u) % 4u;
        const std::uint32_t dataSize = (rowBytes + pad) * h;
        std::uint8_t header[54] = { 'B', 'M' };
        auto put32 = [&](int off, std::uint32_t v) { std::memcpy(header + off, &v, 4); };
        put32(2, 54u + dataSize);
        put32(10, 54u);
        put32(14, 40u);
        put32(18, w);
        put32(22, h);
        header[26] = 1;
        header[28] = 24;
        put32(34, dataSize);
        bool ok = std::fwrite(header, 1, sizeof(header), f) == sizeof(header);
        std::vector<std::uint8_t> row(rowBytes + pad, 0u);
        for (std::uint32_t y = 0; ok && y < h; ++y) {
            const std::uint32_t* src = rgba.data() + static_cast<std::size_t>(h - 1u - y) * w;
            for (std::uint32_t x = 0; x < w; ++x) {
                row[x * 3u + 0u] = static_cast<std::uint8_t>((src[x] >> 16) & 0xFFu);
                row[x * 3u + 1u] = static_cast<std::uint8_t>((src[x] >> 8) & 0xFFu);
                row[x * 3u + 2u] = static_cast<std::uint8_t>(src[x] & 0xFFu);
            }
            ok = std::fwrite(row.data(), 1, row.size(), f) == row.size();
        }
        return std::fclose(f) == 0 && ok;
    }

    // =========================================================================================
    // Headless benchmark
    // =========================================================================================
    // Load the scene once. Rotate the path order so warm clocks and slow
    // drift do not systematically favour the last backend. Reset history
    // and run precisely the normal benchmark's yaw sequence for each path.
    int CompareRaster(const Options& o, D3D11NaniteRenderer& renderer, RenderSettings settings, const Camera& base)
    {
        std::error_code ec;
        std::filesystem::create_directories(o.rasterBenchmark, ec);
        if (ec) {
            std::fprintf(stderr, "Could not create the raster benchmark directory.\n");
            return 4;
        }
        constexpr const char* modes[] = { "hw", "sm5", "nvapi" };
        auto available = [&](const std::filesystem::path& name) {
            const auto path = o.rasterBenchmark / name;
            if (!std::filesystem::exists(path, ec) && !ec) return true;
            std::fprintf(stderr, "Use a fresh output directory. Cannot create %s.\n", path.string().c_str());
            return false;
        };
        if (!available("frames.csv")) return 4;
        for (unsigned cut : { 2u, 1u }) {
            for (auto mode : modes) {
                const auto file = std::to_string(cut) + "px-" + mode;
                if (!available(file + ".bmp") || !available(file + ".f32")) return 4;
            }
        }
        std::ofstream csv(o.rasterBenchmark / "frames.csv");
        if (!csv) return 4;
        csv.precision(12);
        csv << "px,repeat,requested,actual,frame,valid,overflow,clusters,triangles,sw_clusters,sw_triangles,"
               "total,phase1_cull,phase1_draw,hiz1,phase2_cull,phase2_draw,hiz2,land,grass,composite";
        if (o.profileRaster)
            csv << ",clear,cull1,hw1,sw1,hw2,sw2,replay,resolve,empty_control";
        csv << '\n';
        std::uint64_t submitted = renderer.NextFrameIndex();
        for (unsigned cut : { 2u, 1u }) {
            // The first HW run can remain at idle clocks through an entire
            // short capture. Prime all three paths once before measuring.
            // Keep every valid sample from the three rotated comparisons.
            for (unsigned run = o.warmup ? 0u : 1u; run <= 3; ++run) {
                if (run == 0) std::printf("  %u px priming all raster paths (untimed)\n", cut);
                for (unsigned step = 0; step < 3; ++step) {
                    const unsigned mode = (step + (run ? run - 1 : 0)) % 3;
                    settings.errorThresholdPx = float(cut);
                    settings.softwareRaster = mode != 0;
                    settings.forceSm5Raster = mode == 1;
                    renderer.InvalidateHiZHistory();
                    benchmark::Samples total;
                    auto invalidFrame = [&](const GpuFrameStats& s, std::uint64_t expected) {
                        std::fprintf(stderr, "Raster benchmark invalid at %u px, run %u, %s, frame %llu "
                            "(read %llu, valid %u, overflow 0x%x, clusters %u, triangles %u).\n",
                            cut, run, modes[mode], static_cast<unsigned long long>(expected),
                            static_cast<unsigned long long>(s.frameIndex), unsigned(s.valid), s.OverflowFlags(),
                            s.DrawnClusters(), s.VisibleTriangles());
                        return 4;
                    };
                    auto draw = [&](unsigned frame) {
                        Camera camera = base;
                        camera.forward = RotateYaw(base.forward, 0.0015f * float(frame));
                        renderer.RenderFrame(camera, settings);
                        // Headless rendering has no Present to submit work.
                        // Keep the GPU fed between delayed query reads.
                        if (o.pipelineRaster) renderer.Context()->Flush();
                        ++submitted;
                    };
                    for (unsigned i = 0; i < o.warmup; ++i) {
                        draw(i);
                        if (i == 0 || i + 1 == o.warmup) {
                            const auto s = renderer.ReadbackLastFrameStats();
                            if (!s.valid || s.frameIndex != submitted - 1 || s.OverflowFlags())
                                return invalidFrame(s, submitted - 1);
                        }
                    }
                    // Read the oldest slot before wrapping the ring. Both modes
                    // use exactly the same camera sequence, cut and last capture.
                    const auto first = submitted;
                    const unsigned inFlight = o.pipelineRaster ? kQueryRingSize : 1u;
                    unsigned next = 0;
                    for (unsigned i = 0; i < o.frames; ++i) {
                        while (next < o.frames && next - i < inFlight) draw(o.warmup + next++);
                        GpuFrameStats s;
                        GpuPassTimings t;
                        if (!renderer.ReadbackFrame(first + i, s, t) || s.OverflowFlags())
                            return invalidFrame(s, first + i);
                        if (run == 0) continue;
                        const bool valid = t.valid && t.frameIndex == s.frameIndex;
                        if (valid) total.Add(t.totalMs);
                        const char* actual = RasterBackendName(s.rasterBackend);
                        csv << cut << ',' << run << ',' << modes[mode] << ',' << actual << ',' << i << ','
                            << valid << ',' << s.OverflowFlags() << ',' << s.DrawnClusters() << ',' << s.VisibleTriangles()
                            << ',' << s.raw[kStatSoftwareClusters] << ',' << s.raw[kStatSoftwareTriangles] << ','
                            << t.totalMs << ',' << t.phase1CullMs << ',' << t.phase1DrawMs << ',' << t.hizBuild1Ms
                            << ',' << t.phase2CullMs << ',' << t.phase2DrawMs << ',' << t.hizBuild2Ms
                            << ',' << t.landMs << ',' << t.grassMs << ',' << t.compositeMs;
                        if (o.profileRaster) {
                            const auto& p = t.raster;
                            csv << ',' << p.clearMs << ',' << t.phase1CullMs - p.clearMs << ',' << p.hardware1Ms
                                << ',' << p.software1Ms << ',' << p.hardware2Ms << ',' << p.software2Ms
                                << ',' << p.replayMs << ',' << p.resolveMs << ',' << p.emptyMs;
                        }
                        csv << '\n';
                    }
                    if (run == 0) continue;
                    if (!total.count || !csv.flush()) {
                        std::fprintf(stderr, "Raster benchmark could not record valid samples for %u px, run %u, %s.\n",
                            cut, run, modes[mode]);
                        return 4;
                    }
                    std::printf("  %u px run %u %s: %.6f ms (%u valid)\n", cut, run, modes[mode], total.Mean(), total.count);
                    if (run == 1) {
                        const auto file = o.rasterBenchmark / (std::to_string(cut) + "px-" + modes[mode]);
                        std::vector<std::uint32_t> pixels;
                        std::vector<float> depth;
                        if (!renderer.ReadbackColorRgba8(pixels) || !SaveBmp(file.string() + ".bmp", pixels, o.width, o.height) ||
                            !renderer.ReadbackDepth(depth) || !std::ofstream(file.string() + ".f32", std::ios::binary)
                                .write(reinterpret_cast<const char*>(depth.data()), std::streamsize(depth.size() * sizeof(float)))) return 4;
                    }
                }
            }
        }
        if (o.d3dDebug) {
            const auto messages = renderer.DrainDebugMessages();
            for (const auto& message : messages) std::fprintf(stderr, "%s\n", message.c_str());
            if (!messages.empty()) return 4;
        }
        return 0;
    }

    // ClearScene keeps the FX catalog and grass for geometry changes in
    // the same world. Procedural presets must not inherit those passes.
    void ClearViewerWorld(D3D11NaniteRenderer& renderer)
    {
        renderer.ClearGrass();
        renderer.ClearFxCatalog();
        renderer.SetDiffuseAtlas(nullptr);
        renderer.SetNormalAtlas(nullptr);
        renderer.SetMaterialDetail(false, false);
    }

    int CompareRasterMatrix(const Options& o, D3D11NaniteRenderer& renderer, const RenderSettings& settings,
                            const Camera& camera, const char* scene)
    {
        std::printf("  matrix scene       : %s, %u FX instances, grass %u, land %u\n", scene, renderer.FxInstanceCount(),
            unsigned(renderer.HasGrass()), unsigned(renderer.LandSurfaceReady()));
        if (std::strcmp(scene, "micro") == 0 && (renderer.FxInstanceCount() || renderer.HasGrass() || renderer.LandSurfaceReady())) {
            std::fprintf(stderr, "Unexpected world data in the micro benchmark.\n");
            return 4;
        }
        struct Size { unsigned w, h; };
        constexpr Size sizes[] = { {1920, 1080}, {2560, 1440}, {3840, 1080} };
        struct Pass { const char* name; bool profile, visibility; };
        constexpr Pass passes[] = { {"adaptive", true, false}, {"basic", false, false}, {"visibility", true, true} };
        for (const auto& size : sizes) {
            std::string error;
            if (!renderer.Resize(size.w, size.h, &error)) {
                std::fprintf(stderr, "Matrix resize failed: %s\n", error.c_str());
                return 4;
            }
            const std::string res = std::to_string(size.w) + "x" + std::to_string(size.h);
            for (const auto& pass : passes) {
                Options batch = o;
                batch.width = size.w;
                batch.height = size.h;
                batch.rasterBenchmark = o.rasterBenchmark / pass.name / res / scene;
                batch.profileRaster = pass.profile;
                if (!renderer.SetRasterBenchmarkMode(pass.profile, pass.visibility)) return 4;
                std::printf("  matrix %s %s %s, first frame %llu\n", scene, res.c_str(), pass.name,
                    static_cast<unsigned long long>(renderer.NextFrameIndex()));
                const int result = CompareRaster(batch, renderer, settings, camera);
                if (result) return result;
            }
        }
        return 0;
    }

    int RunTerrainView(const Options& o, D3D11NaniteRenderer& renderer, VirtualTerrainPass* pass,
                       const std::optional<Camera>& capture = std::nullopt)
    {
        const auto camera = capture ? *capture : CameraFromScene(TerrainScene(o));
        pass->SetView(o.terrainView);
        float perimeterError = 0;
        std::uint64_t seamHash = 0;
        if (capture || (o.terrainTravel && o.terrainView.grid)) {
            if ((capture && pass->Data().world != 0x3cu) || !o.terrainView.grid)
                throw std::runtime_error("Missing terrain or incompatible native perimeter");
            const auto boundary = benchmark::ReplayBoundary(pass->Data().pages, pass->NativeEdges(), *o.terrainView.grid);
            if (!pass->PrepareBoundary(boundary, perimeterError))
                throw std::runtime_error("Incompatible native perimeter");
            if (o.terrainTravel) {
                const auto samples = boundary.EdgeSamples();
                seamHash = XXH64(samples.data(), samples.size_bytes(), 0);
            }
        }
        const auto firstFrame = renderer.NextFrameIndex();
        // Travel consumes the preceding capture's actual pyramid. Independent
        // views deliberately start cold and include their own validation draws.
        if (!o.terrainTravel || !firstFrame) renderer.InvalidateHiZHistory();
        RenderSettings settings;
        settings.enableHiZ = o.hiz;
        settings.enableGrass = false;
        settings.errorThresholdPx = o.threshold;
        settings.debugMode = o.debugMode;
        const auto& data = pass->Data();
        std::printf("SVT world=%08X cells=%zu nodes=%zu threshold=%.3f eye=%.1f,%.1f,%.1f\n",
            data.world, data.pages.size(), data.clusterCount, o.threshold,
            camera.position.x, camera.position.y, camera.position.z);
        VirtualTerrainPass::Uploads arrival;
        for (unsigned i = 0; i < o.warmup; ++i) {
            renderer.RenderFrame(camera, settings);
            if (!i && o.verifyTerrain) arrival = pass->LastUploads();
        }
        std::vector<double> samples;
        benchmark::Samples total, first, pyramid, rescue, cpu;
        for (unsigned i = 0; i < o.frames; ++i) {
            const auto start = std::chrono::steady_clock::now();
            renderer.RenderFrame(camera, settings);
            const auto end = std::chrono::steady_clock::now();
            if (!o.warmup && !i && o.verifyTerrain) arrival = pass->LastUploads();
            const auto t = renderer.ReadbackLastFrameTimings();
            if (!t.valid || t.disjoint || t.frameIndex != firstFrame + o.warmup + i) continue;
            total.Add(t.totalMs);
            first.Add(t.phase1DrawMs);
            pyramid.Add(t.hizBuild1Ms);
            rescue.Add(t.phase2DrawMs);
            cpu.Add(std::chrono::duration<double, std::milli>(end - start).count());
            samples.push_back(t.totalMs);
        }
        const auto stats = pass->Readback(renderer.Context());
        if (o.warp) {
            std::printf("SVT software frames=%u (WARP, GPU timing disabled)\n", o.frames);
        } else {
            if (samples.empty()) throw std::runtime_error("Terrain GPU timestamps unavailable");
            std::sort(samples.begin(), samples.end());
            std::printf("SVT timing samples=%u/%u gpuMeanMs=%.5f gpuMedianMs=%.5f gpuP95Ms=%.5f phase1Ms=%.5f "
                        "hizMs=%.5f rescueMs=%.5f cpuSubmitMs=%.5f\n", total.count, o.frames, total.Mean(),
                        samples[samples.size()/2], samples[(samples.size()-1)*95/100], first.Mean(), pyramid.Mean(), rescue.Mean(), cpu.Mean());
        }
        std::printf("SVT draw first=%u deferred=%u rescued=%u tris=%u gpuBytes=%llu resident=%u uploaded=%u firstSplit=%.3f\n",
                    stats.first, stats.deferred, stats.rescued, stats.triangles(), stats.gpuBytes, stats.resident,
                    stats.uploaded, stats.firstSplit);
        if (pass->HasMaterials())
            std::printf("SVT paintResident=%u paintUploaded=%u\n", stats.paintResident, stats.paintUploaded);
        if (capture)
            std::printf("SVT replay projectedJoins=%u maxHeightDelta=%.1f projY=%.8g\n",
                        stats.stitches, perimeterError, camera.recorded->projY);
        if (!stats.triangles()) throw std::runtime_error("No terrain in the requested view");
        const bool verifySaved = (o.verifyTerrain || o.terrainTravel) && !o.terrainPoses.empty();
        std::uint64_t colorHash = 0;
        if (!o.screenshot.empty()) {
            std::vector<std::uint32_t> pixels;
            if (!renderer.ReadbackColorRgba8(pixels) || !SaveBmp(o.screenshot, pixels, o.width, o.height))
                throw std::runtime_error("Terrain screenshot failed");
            if (verifySaved) {
                // BMP stores no alpha. Hash its decoded, top-down RGBA pixels.
                for (auto& pixel : pixels) pixel |= 0xFF000000u;
                colorHash = XXH64(pixels.data(), pixels.size() * sizeof(pixels[0]), 0);
            }
        }
        const auto depth = [&] {
            std::vector<float> values;
            if (!renderer.ReadbackDepth(values)) throw std::runtime_error("Terrain depth readback failed");
            return values;
        };
        std::vector<float> saved;
        if (!o.depthDump.empty()) {
            auto values = depth();
            std::ofstream file(o.depthDump, std::ios::binary);
            file.write(reinterpret_cast<const char*>(values.data()), std::streamsize(values.size() * sizeof(float)));
            file.close();
            if (!file) throw std::runtime_error("Terrain depth dump failed");
            if (verifySaved) saved = std::move(values);
        }
        if (o.terrainTravel) {
            // An additional reference draw here would warm pages and overwrite the
            // history under test. Pair against a fresh --no-hiz process in reverse.
            const auto history = renderer.FrameHasHiZHistory();
            if (renderer.NextFrameIndex() != firstFrame + 1 || history != (o.hiz && firstFrame != 0) ||
                (!history && stats.deferred) || saved.size() != std::size_t(o.width) * o.height)
                throw std::runtime_error("Discontinuous terrain travel frame");
            std::size_t covered = 0;
            for (const float z : saved) {
                if (!(z >= 0 && z <= 1)) throw std::runtime_error("Invalid terrain travel depth");
                covered += z > 0;
            }
            if (!covered) throw std::runtime_error("Empty terrain travel frame");
            // Bind the unmerged source heights to the uploaded, ordered join rows.
            const auto rows = pass->ReadStitches(renderer.Context());
            if (!rows.empty()) seamHash = XXH64(rows.data(), rows.size() * sizeof(rows[0]), seamHash);
            std::printf("SVT travel views=%zu order=%016llX hiz=%d history=%d albedo=%d enb=%d "
                        "position=%.9g,%.9g,%.9g threshold=%.9g joins=%u maxHeightDelta=%.9g "
                        "seam=%016llX covered=%zu rgba=%016llX d32=%016llX\n",
                        o.terrainPoses.size(), data.order, o.hiz, history, o.terrainView.albedoOnly,
                        o.terrainView.enbMaterial, camera.position.x, camera.position.y, camera.position.z,
                        o.threshold, stats.stitches, perimeterError, seamHash, covered, colorHash,
                        XXH64(saved.data(), saved.size() * sizeof(float), 0));
            return 0;
        }
        if (!o.verifyTerrain) return 0;

        // The two-phase result must also hold after an unrelated history,
        // not just at a stationary camera. Compare all D32 samples exactly.
        settings.enableHiZ = false;
        renderer.RenderFrame(camera, settings);
        const auto reference = depth();
        const auto baseline = pass->Readback(renderer.Context());
        settings.enableHiZ = true;
        bool ok = true;
        if (verifySaved) {
            // Check the exact benchmark frame written to disk. The later history
            // trials can recover a previously missing page before reaching it.
            if (saved.size() != reference.size()) throw std::runtime_error("Incomplete terrain dump");
            size_t changed = 0, missing = 0;
            for (size_t i = 0; i < saved.size(); ++i) {
                changed += saved[i] != reference[i];
                missing += reference[i] > 0 && saved[i] == 0;
            }
            std::printf("SVT saved views=%zu rgba=%016llX d32=%016llX compared=%zu mismatches=%zu holes=%zu\n",
                        o.terrainPoses.size(), colorHash, XXH64(saved.data(), saved.size() * sizeof(float), 0),
                        saved.size(), changed, missing);
            ok = !changed;
        }
        size_t mismatches = 0, holes = 0;
        unsigned rescues = 0;
        VirtualTerrainPass::Uploads travel;
        const auto moves = o.terrainTurns ? std::array{5, -60, 165} : std::array{0, 4200, -71000};
        for (const int move : moves) {
            auto history = camera;
            if (o.terrainTurns) {
                history = benchmark::TurnCamera(camera, float(move));
            } else {
                const float shift = float(move);
                history.position.x += shift;
                history.position.y -= 0.5f * shift;
                if (history.recorded) {
                    history.recorded->posAdjust.x += shift;
                    history.recorded->posAdjust.y -= 0.5f * shift;
                }
            }
            renderer.RenderFrame(history, settings);
            const auto away = pass->LastUploads();
            renderer.RenderFrame(camera, settings);
            const auto back = pass->Readback(renderer.Context());
            // Count both passes. A different history can move a patch
            // between them without changing the number of triangles drawn.
            std::printf("SVT history %s=%d first=%u deferred=%u rescued=%u tris=%u\n",
                        o.terrainTurns ? "yawDeg" : "shiftX", move,
                        back.first, back.deferred, back.rescued, back.triangles());
            ok &= back.first + back.deferred == baseline.first + baseline.deferred &&
                  back.rescued <= back.deferred && back.stitches == baseline.stitches;
            rescues += back.rescued;
            travel.fine += away.fine + back.uploaded;
            travel.paint += away.paint + back.paintUploaded;
            const auto actual = depth();
            for (size_t i = 0; i < actual.size(); ++i) {
                mismatches += reference[i] != actual[i];
                holes += reference[i] > 0 && actual[i] == 0;
            }
        }
        std::printf("SVT stream arrivalFine=%u arrivalPaint=%u travelFine=%u travelPaint=%u\n",
                    arrival.fine, arrival.paint, travel.fine, travel.paint);
        std::printf("SVT depth compared=%zu mismatches=%zu holes=%zu rescued=%u noHiZTris=%u\n",
                    reference.size() * 3, mismatches, holes, rescues, baseline.triangles());
        settings.enableHiZ = false;
        ok &= !mismatches;
        if (o.terrainTurns) ok &= !travel.fine && !travel.paint;
        for (int scale : {1024, 64}) {
            auto view = o.terrainView;
            view.auditHalfWidth = float(o.width) * 0.5f * float(scale);
            if (scale == 64) view.auditCenter = {std::round(camera.position.x / 4096) * 4096,
                                                std::round(camera.position.y / 4096) * 4096};
            // Keep pixel centers off CELL edges on odd-sized targets.
            if (o.width & 1) view.auditCenter.x += 0.5f * float(scale);
            if (o.height & 1) view.auditCenter.y += 0.5f * float(scale);
            pass->SetView(view);
            renderer.RenderFrame(camera, settings);
            std::vector<snan::world::TerrainCluster> cut;
            pass->Readback(renderer.Context(), &cut);
            const auto edges = pass->ReadEdges(renderer.Context());
            const auto proof = CheckTerrainCoverage(data, view, cut, edges, depth(), o.width, o.height);
            std::printf("SVT proof unitsPerPixel=%d cut=%zu mixedEdges=%llu matched=%llu nativeSamples=%llu "
                        "seams=%llu badCoverage=%llu covered=%llu holes=%llu extras=%llu\n",
                        scale, cut.size(), proof.mixed, proof.matched, proof.gridSamples, proof.seams,
                        proof.badCoverage, proof.covered, proof.holes, proof.extras);
            ok &= proof.passed();
        }
        return ok ? 0 : 4;
    }

    int RunTerrainBenchmark(const Options& o, D3D11NaniteRenderer& renderer) try
    {
        auto* pass = LoadTerrain(o, renderer, TerrainScene(o));
        if (o.terrainPoses.empty()) return RunTerrainView(o, renderer, pass);

        // Keep the device, cooked world and streaming pool alive across all
        // views. Only the camera, grid and visibility history change.
        Options view = o;
        view.camPosSet = view.camTargetSet = true;
        for (const auto& pose : o.terrainPoses) {
            view.camPos = pose.eye;
            view.camTarget = pose.target;
            view.terrainView.grid = pose.grid;
            const auto grid = pose.grid ? std::to_string(pose.grid->first) + "," + std::to_string(pose.grid->second) : "none";
            view.screenshot = (o.terrainOutput / (pose.name + ".bmp")).string();
            view.depthDump = (o.terrainOutput / (pose.name + ".f32")).string();
            std::printf("SVT begin %s target=%.9g,%.9g,%.9g grid=%s frame=%llu\n", pose.name.c_str(),
                pose.target.x, pose.target.y, pose.target.z, grid.c_str(), renderer.NextFrameIndex());
            std::fflush(stdout);
            const int result = RunTerrainView(view, renderer, pass, pose.capture);
            std::printf("SVT end %s frame=%llu result=%d\n", pose.name.c_str(), renderer.NextFrameIndex(), result);
            std::fflush(stdout);
            if (result) return result;
        }
        return 0;
    }
    catch (const std::exception& e) {
        std::fprintf(stderr, "Virtual terrain benchmark failed: %s\n", e.what());
        return 3;
    }

    int RunBenchmark(const Options& o)
    {
        if (o.warp) standaloneWarpOnly = true;
        D3D11NaniteRenderer renderer;
        RendererConfig cfg;
        cfg.width = o.width;
        cfg.height = o.height;
        cfg.enableDebugLayer = o.d3dDebug;
        cfg.profileRaster = o.profileRaster;
        // A cold ultrawide view can exceed 32M triangles before there
        // is an occlusion history. Mirror the runtime's two index windows.
        if (o.doubleTriangleCapacity) {
            cfg.compactWorkBuffers = true;
            cfg.visibleTriangleCapacity *= 2u;
        }
        // Explicit single-backend captures must exercise their requested
        // visibility path. Paired runs can also measure adaptive routing.
        cfg.visibilityOnly = o.softwareRaster || o.visibilityOnly;
        cfg.geometryPoolMB = o.poolMB;
        cfg.streamBudgetMBPerFrame = o.streamMB;
        const bool terrainOnly = !o.virtualTerrain.empty() && !o.RealTamriel();
        if (terrainOnly) {
            // Do not allocate the unrelated 32M-triangle object stream.
            cfg.chunkCapacity = cfg.candidateCapacity = cfg.survivorCapacity = 1024;
            cfg.visibleTriangleCapacity = 4096;
        }
        std::string err;
        if (!renderer.Initialize(cfg, &err)) {
            std::fprintf(stderr, "Renderer init failed: %s\n", err.c_str());
            return 2;
        }
        std::printf("SkyrimNanite Stage 1 benchmark\n");
        std::printf("  adapter            : %s\n", renderer.AdapterName().c_str());
        std::printf("  resolution         : %u x %u\n", o.width, o.height);
        if (!o.rasterBenchmark.empty()) {
            std::printf("  triangle budget    : %u logical, %u per index window\n",
                renderer.VisibleTriangleCapacity(), cfg.PhysicalTriangleCapacity());
        }
        if (terrainOnly) return RunTerrainBenchmark(o, renderer);
        const ProcessMemory memInit = QueryProcessMemory();

        const auto t0 = std::chrono::steady_clock::now();
        Scene scene;
        std::uint64_t atlasBytes = 0;
        if (o.RealTamriel()) {
            if (!BuildRequestedScene(o, renderer, scene, atlasBytes, err)) {
                std::fprintf(stderr, "Real Tamriel load failed: %s\n", err.c_str());
                return 3;
            }
        } else if (o.sceneName == "micro") {
            scene = BuildMicroTriangleScene();
        } else if (o.sceneName == "wall") {
            scene = BuildOcclusionWallScene();
        } else if (o.sceneName == "hero") {
            scene = BuildSingleHeroFlyInScene();
        } else {
            scene = BuildTamrielScaleBenchmarkScene(o.instances, o.snanPaths);
        }
        ApplyCameraOverrides(o, scene);
        const auto t1 = std::chrono::steady_clock::now();
        const ProcessMemory memLoaded = QueryProcessMemory();
        // Real worlds follow the live plugin path: assets move into the renderer, its pending copies are released after
        // the commit, and only the placements stay (fast-travel tour). Procedural presets keep the copying upload.
        const bool moveScene = o.RealTamriel();
        if (!(moveScene ? UploadSceneMove(renderer, scene, &err) : UploadScene(renderer, scene, &err))) {
            std::fprintf(stderr, "Scene upload failed: %s\n", err.c_str());
            return 3;
        }
        if (moveScene) {
            renderer.ReleaseSceneSourceData();
        }
        const auto t2 = std::chrono::steady_clock::now();
        const ProcessMemory memCommitted = QueryProcessMemory();
        const auto& sum = renderer.Summary();
        std::printf("  scene              : %s\n", scene.name.c_str());
        std::printf("  instances          : %u (assets %u, materials %u, buckets %u)\n", sum.instanceCount, sum.assetCount, sum.materialCount, sum.bucketCount);
        std::printf("  unique geometry    : %u clusters, %u groups, %u triangles, %u vertices\n", sum.clusterCount, sum.groupCount, sum.triangleCount, sum.vertexCount);
        std::printf("  scene GPU bytes    : %.1f MiB geometry+work buffers, %.1f MiB diffuse atlas\n",
            static_cast<double>(sum.gpuBytes) / 1048576.0, static_cast<double>(atlasBytes) / 1048576.0);
        std::printf("  scene build/upload : %.1f ms / %.1f ms\n",
            std::chrono::duration<double, std::milli>(t1 - t0).count(), std::chrono::duration<double, std::milli>(t2 - t1).count());
        std::printf("  process RAM        : init %.1f MB private | after load %.1f MB private / %.1f MB working set | after GPU commit %.1f / %.1f MB\n",
            memInit.privateMB, memLoaded.privateMB, memLoaded.workingSetMB, memCommitted.privateMB, memCommitted.workingSetMB);
        std::printf("  geometry VRAM      : %.1f MiB vertex+triangle buffers (static full upload: %.1f MiB)\n",
            static_cast<double>(sum.geometryBytes) / 1048576.0, static_cast<double>(sum.staticGeometryBytes) / 1048576.0);
        const auto& ss0 = renderer.StreamingStats();
        if (ss0.enabled) {
            std::printf("  geometry streaming : pool %.1f MiB (%u slots x %u verts + %u tris), pinned roots %.1f MiB (%u / %u groups), %u MiB/frame\n",
                ss0.poolBudgetMB, ss0.poolSlotsTotal, ss0.slotVertices, ss0.slotTriangles, ss0.pinnedMB, ss0.pinnedRootGroups, ss0.totalGroups, o.streamMB);
            std::printf("  streaming source   : %s (%u disk-backed assets), CPU backing store %.1f MiB\n",
                ss0.diskBacked ? "DISK (.snan, background DiskPageLoader)" : "in-RAM CPU backing store", ss0.diskBackedAssets, ss0.cpuBackingStoreMB);
        } else {
            std::printf("  geometry streaming : off (--pool-mb 0, static full upload)\n");
        }
        std::printf("  settings           : %s, Hi-Z %s, cone cull %s, threshold %.2f px\n", o.reverseZ ? "Reverse-Z D32" : "Standard-Z D24",
            o.hiz ? "2-phase" : "off", o.cone ? "on" : "off", o.threshold);

        RenderSettings settings;
        settings.softwareRaster = o.softwareRaster;
        settings.forceSm5Raster = o.forceSm5Raster;
        settings.reverseZ = o.reverseZ;
        settings.enableHiZ = o.hiz;
        settings.enableBackfaceCone = o.cone;
        settings.errorThresholdPx = o.threshold;
        settings.debugMode = o.debugMode;

        if (o.RealTamriel() && !LoadViewerLand(o, renderer, scene)) return 3;

        Camera base = CameraFromScene(scene);
        if (!o.captureRoute.empty()) {
            // Fixed-step, offscreen capture. One camera per record, no UI
            // or wall clock. Read back only completed, non-overflow frames.
            std::ifstream route(o.captureRoute);
            if (!route) return 3;
            std::ofstream output(o.captureRgba, std::ios::binary);
            std::vector<std::uint32_t> pixels;
            std::uint64_t frame = 0;
            while (route >> std::ws && !route.eof()) {
                auto& p = scene.cameraPosition;
                auto& t = scene.cameraTarget;
                float fov = 0;
                if (!(route >> p.x >> p.y >> p.z >> t.x >> t.y >> t.z >> fov) || !(fov > 0 && fov < 180) ||
                    (p.x == t.x && p.y == t.y)) {
                    std::fprintf(stderr, "Invalid camera at frame %llu\n", frame);
                    return 3;
                }
                auto camera = CameraFromScene(scene);
                camera.fovYRadians = XMConvertToRadians(fov);
                settings.animationTimeSeconds = static_cast<float>(frame) / 60.f;
                renderer.RenderFrame(camera, settings);
                const auto stats = renderer.ReadbackLastFrameStats();
                if (!stats.valid || stats.frameIndex != frame || stats.OverflowFlags() ||
                    !renderer.ReadbackColorRgba8(pixels) ||
                    !output.write(reinterpret_cast<const char*>(pixels.data()), std::streamsize(pixels.size() * 4))) {
                    std::fprintf(stderr, "Capture failed at frame %llu (overflow 0x%x)\n", frame, stats.OverflowFlags());
                    return 4;
                }
                ++frame;
            }
            std::printf("Captured %llu frames, NVAPI single pass %s\n", frame, renderer.UsingNvapiRaster() ? "on" : "off");
            return frame && route.eof() && output.flush() ? 0 : 4;
        }
        if (o.view == "vista") {
            // Elevated overview: 9,000 units above the landscape, looking 8 degrees down across the world.
            base.position.z += 9000.0f;
            const float horiz = std::sqrt(base.forward.x * base.forward.x + base.forward.y * base.forward.y);
            const float pitch = -0.14f;
            base.forward = { base.forward.x / horiz * std::cos(pitch), base.forward.y / horiz * std::cos(pitch), std::sin(pitch) };
        }
        std::printf("  camera view        : %s  pos (%.0f, %.0f, %.0f) -> target (%.0f, %.0f, %.0f)\n", o.view.c_str(),
            scene.cameraPosition.x, scene.cameraPosition.y, scene.cameraPosition.z, scene.cameraTarget.x, scene.cameraTarget.y, scene.cameraTarget.z);
        if (o.rasterMatrix) {
            const char* name = o.RealTamriel() ? "tamriel" : o.sceneName == "micro" ? "micro" :
                               o.sceneName == "wall" ? "wall" : o.sceneName == "hero" ? "hero" : "synthetic";
            const int result = CompareRasterMatrix(o, renderer, settings, base, name);
            if (result || !o.RealTamriel()) return result;
            // Release the world before switching scenes. Keep the device,
            // shader objects, work buffers and query slots alive.
            ClearViewerWorld(renderer);
            renderer.ReleaseSceneBuffers();
            scene = BuildMicroTriangleScene();
            if (!UploadScene(renderer, scene, &err)) {
                std::fprintf(stderr, "Micro scene upload failed: %s\n", err.c_str());
                return 3;
            }
            return CompareRasterMatrix(o, renderer, settings, CameraFromScene(scene), "micro");
        }
        if (!o.rasterBenchmark.empty()) return CompareRaster(o, renderer, settings, base);
        auto cameraAt = [&](std::uint32_t frame) {
            Camera c = base;
            c.forward = RotateYaw(base.forward, 0.0015f * static_cast<float>(frame));
            return c;
        };

        // A failed RenderFrame can leave the previous slot readable. Count actual
        // submissions independently from the camera index (held still during streaming).
        std::uint64_t submitted = 0;
        auto submit = [&](const Camera& camera, const RenderSettings& options) {
            renderer.RenderFrame(camera, options);
            ++submitted;
        };
        auto readStats = [&](const char* phase, GpuFrameStats& stats) {
            stats = renderer.ReadbackLastFrameStats();
            if (!stats.valid || stats.frameIndex != submitted - 1) {
                std::fprintf(stderr, "Missing or stale GPU statistics during %s at submission %llu. Benchmark invalid.\n",
                    phase, static_cast<unsigned long long>(submitted));
                return false;
            }
            return true;
        };
        std::uint32_t frame = 0;
        std::uint32_t convergedAt = 0;
        std::uint32_t streamFrames = 0, quietFrames = 0;
        double peakUploadMB = 0.0, peakStreamCpuMs = 0.0, peakStreamWaitMs = 0.0, firstFrameTris = 0.0;
        const auto warmStart = std::chrono::steady_clock::now();
        for (std::uint32_t i = 0; i < o.warmup; ++i, ++frame) {
            submit(cameraAt(frame), settings);
            if (i == 0) {
                GpuFrameStats first;
                if (!readStats("warmup", first)) return 4;
                firstFrameTris = first.VisibleTriangles();
            }
        }
        if (renderer.IsStreamingGeometry()) {
            // Non-stalling streaming (per-frame upload budget, 4-frame feedback ring): keep rendering the first measured
            // view until the pool settles.
            for (; streamFrames < 2000 && quietFrames < 8; ++streamFrames) {
                submit(cameraAt(frame), settings);
                if (submitted == 1) {
                    GpuFrameStats first;
                    if (!readStats("initial streaming", first)) return 4;
                    firstFrameTris = first.VisibleTriangles();
                }
                const auto& ss = renderer.StreamingStats();
                peakUploadMB = std::max(peakUploadMB, ss.uploadedMBThisFrame);
                peakStreamCpuMs = std::max(peakStreamCpuMs, ss.cpuMsThisFrame - ss.cpuWaitMsThisFrame);
                peakStreamWaitMs = std::max(peakStreamWaitMs, ss.cpuWaitMsThisFrame);
                // Settled: nothing uploaded, evicted or read from disk (pending may stay > 0 when the pool is saturated).
                quietFrames = (ss.streamedInThisFrame == 0 && ss.evictedThisFrame == 0 && ss.feedbackReadbacks > 0 && ss.diskReadsInFlight == 0 &&
                               ss.diskReadsThisFrame == 0) ? quietFrames + 1 : 0;
            }
            convergedAt = o.warmup + streamFrames - quietFrames;
        }
        const double warmMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - warmStart).count();
        GpuFrameStats warmStats;
        if (submitted && !readStats("end of warmup", warmStats)) return 4;
        const GeometryStreamingStats streamAfterWarmup = renderer.StreamingStats();
        const ProcessMemory memConverged = QueryProcessMemory();

        benchmark::GpuSamples gpu;
        benchmark::Samples cpu, streamCpu, streamWait;
        GrassFrameStats grassStats;
        const bool measureGrass = renderer.HasGrass() && settings.debugMode != DebugMode::Overdraw;
        const std::uint32_t cmpFrames = o.hiz ? std::min(o.frames, 10u) : 0u;
        double drawnHiz = 0, trisHiz = 0, swClusters = 0, swTriangles = 0;
        std::uint32_t cmpOverflow = 0;
        double visInst = 0, dag = 0, drawn = 0, tris = 0, hizCl = 0, hizInst = 0, rescued = 0, cone = 0, frus = 0, cand = 0;
        double streamedIn = 0, evicted = 0;
        std::uint32_t overflow = 0;
        std::uint32_t drawCalls = 0, dispatches = 0;
        for (std::uint32_t i = 0; i < o.frames; ++i, ++frame) {
            const auto c0 = std::chrono::steady_clock::now();
            submit(cameraAt(frame), settings);
            const auto c1 = std::chrono::steady_clock::now();
            const GpuPassTimings t = renderer.ReadbackLastFrameTimings();
            GpuFrameStats s;
            if (!readStats("measurement", s)) return 4;
            drawCalls = renderer.IndirectDrawCallsLastFrame();
            dispatches = renderer.ComputeDispatchesLastFrame();
            cpu.Add(std::chrono::duration<double, std::milli>(c1 - c0).count());
            gpu.Add(t, s.frameIndex);
            if (measureGrass) {
                grassStats = renderer.ReadbackGrassStats();
                if (!grassStats.valid) {
                    std::fprintf(stderr, "Missing GPU grass statistics on measured frame %u. Benchmark invalid.\n", i);
                    return 4;
                }
            }
            if (i < cmpFrames) {
                drawnHiz += s.DrawnClusters();
                trisHiz += s.VisibleTriangles();
                cmpOverflow |= s.OverflowFlags();
            }
            visInst += s.VisibleInstances();
            dag += s.DagSelectedClusters();
            drawn += s.DrawnClusters();
            swClusters += s.raw[kStatSoftwareClusters];
            swTriangles += s.raw[kStatSoftwareTriangles];
            tris += s.VisibleTriangles();
            hizCl += s.HiZCulledClusters();
            hizInst += s.HiZCulledInstances();
            rescued += s.Phase2RescuedClusters();
            cone += s.ConeCulledClusters();
            frus += s.FrustumCulledClusters();
            cand += s.raw[kStatCandidateClusters];
            overflow |= s.OverflowFlags();
            const auto& ss = renderer.StreamingStats();
            streamCpu.Add(ss.cpuMsThisFrame - ss.cpuWaitMsThisFrame);
            streamWait.Add(ss.cpuWaitMsThisFrame);
            streamedIn += ss.streamedInThisFrame;
            evicted += ss.evictedThisFrame;
        }
        std::printf("  GPU timing samples       : %u valid, %u rejected (%u unavailable or stale, %u malformed)\n",
            gpu.total.count, gpu.Rejected(), gpu.unavailable, gpu.malformed);
        if (!gpu.total.count) {
            std::fprintf(stderr, "No valid GPU timing samples in %u measured frames. Benchmark invalid.\n", o.frames);
            return 4;
        }
        const GeometryStreamingStats streamAfterMeasure = renderer.StreamingStats();
        const double n = static_cast<double>(o.frames);
        if (!o.screenshot.empty()) {
            std::vector<std::uint32_t> pixels;
            if (renderer.ReadbackColorRgba8(pixels) && SaveBmp(o.screenshot, pixels, renderer.Width(), renderer.Height())) {
                std::printf("  screenshot         : %s\n", o.screenshot.c_str());
            } else {
                std::fprintf(stderr, "Failed to write screenshot %s\n", o.screenshot.c_str());
            }
        }

        std::printf("  raster backend           : %s\n", renderer.UsingNvapiRaster() ? "nvapi" : swClusters ? "sm5" : "hw");
        if (!o.depthDump.empty()) {
            std::vector<float> depth;
            if (!renderer.ReadbackDepth(depth) ||
                !std::ofstream(o.depthDump, std::ios::binary).write(reinterpret_cast<const char*>(depth.data()),
                    static_cast<std::streamsize>(depth.size() * sizeof(float)))) {
                std::fprintf(stderr, "Failed to write depth %s\n", o.depthDump.c_str());
                return 4;
            }
        }

        // Same frames with Hi-Z disabled for the occlusion-culling reduction.
        RenderSettings noHiz = settings;
        noHiz.enableHiZ = false;
        double drawnNoHiz = 0, trisNoHiz = 0;
        for (std::uint32_t i = 0; i < cmpFrames; ++i) {
            submit(cameraAt(o.warmup + i), noHiz);
            GpuFrameStats s;
            if (!readStats("Hi-Z off comparison", s)) return 4;
            cmpOverflow |= s.OverflowFlags();
            drawnNoHiz += s.DrawnClusters();
            trisNoHiz += s.VisibleTriangles();
        }
        const bool validCmp = cmpFrames && !cmpOverflow && drawnNoHiz > 0 && trisNoHiz > 0;
        const double hizPct = validCmp ? 100.0 * (1.0 - drawnHiz / drawnNoHiz) : 0.0;

        // Fast-travel tour: teleport (camera cut) to four far-apart placements, then back to the start view.
        // Streaming: the first frame must already show the pinned coarse world, then the pool settles (LRU eviction).
        struct TourResult
        {
            std::string name;
            double firstTris = 0, settledTris = 0;
            std::uint32_t frames = 0;
            std::uint64_t streamed = 0, evicted = 0;
            double poolUsedMB = 0;
            std::uint32_t overflow = 0;
            std::uint32_t pending = 0;
            std::string invariant;
        };
        std::vector<TourResult> tourResults;
        {
            std::vector<XMFLOAT3> pts;
            pts.reserve(scene.instances.size());
            XMFLOAT3 centroid{};
            for (const auto& inst : scene.instances) {
                pts.push_back({ inst.world._41, inst.world._42, inst.world._43 });
                centroid.x += inst.world._41 / static_cast<float>(scene.instances.size());
                centroid.y += inst.world._42 / static_cast<float>(scene.instances.size());
            }
            std::vector<std::pair<std::string, Camera>> stops;
            if (pts.size() >= 16) {
                auto makeStop = [&](const char* name, XMFLOAT3 p) {
                    Camera c = base;
                    c.position = { p.x, p.y, p.z + 2500.0f };
                    float dx = centroid.x - p.x, dy = centroid.y - p.y;
                    float len = std::sqrt(dx * dx + dy * dy);
                    if (len < 1.0f) {
                        dx = 0.0f;
                        dy = 1.0f;
                        len = 1.0f;
                    }
                    const float pitch = -0.12f;
                    c.forward = { dx / len * std::cos(pitch), dy / len * std::cos(pitch), std::sin(pitch) };
                    std::printf("  tour stop %-6s     : --cam-pos %.0f,%.0f,%.0f --cam-target %.0f,%.0f,%.0f\n", name, c.position.x, c.position.y,
                        c.position.z, c.position.x + c.forward.x * 10000.0f, c.position.y + c.forward.y * 10000.0f, c.position.z + c.forward.z * 10000.0f);
                    stops.emplace_back(name, c);
                };
                const std::size_t lo = pts.size() / 10, hi = pts.size() - 1 - pts.size() / 10;
                std::sort(pts.begin(), pts.end(), [](const XMFLOAT3& a, const XMFLOAT3& b) { return a.x < b.x; });
                const XMFLOAT3 west = pts[lo], east = pts[hi];
                std::sort(pts.begin(), pts.end(), [](const XMFLOAT3& a, const XMFLOAT3& b) { return a.y < b.y; });
                const XMFLOAT3 south = pts[lo], north = pts[hi];
                makeStop("west", west);
                makeStop("east", east);
                makeStop("north", north);
                makeStop("south", south);
                stops.emplace_back("start view", cameraAt(frame));
            }
            for (const auto& [name, cam] : stops) {
                TourResult tr;
                tr.name = name;
                const GeometryStreamingStats before = renderer.StreamingStats();
                renderer.InvalidateHiZHistory();
                submit(cam, settings);
                GpuFrameStats firstStats;
                if (!readStats("tour arrival", firstStats)) return 4;
                tr.firstTris = firstStats.VisibleTriangles();
                std::uint32_t quiet = 0;
                for (tr.frames = 1; tr.frames < 600 && quiet < 8; ++tr.frames) {
                    submit(cam, settings);
                    const auto& ss = renderer.StreamingStats();
                    quiet = (!ss.enabled || (ss.streamedInThisFrame == 0 && ss.evictedThisFrame == 0 && ss.feedbackReadbacks > 0 &&
                                                ss.diskReadsInFlight == 0 && ss.diskReadsThisFrame == 0))
                                ? quiet + 1
                                : 0;
                }
                GpuFrameStats settledStats;
                if (!readStats("tour settlement", settledStats)) return 4;
                tr.settledTris = settledStats.VisibleTriangles();
                tr.overflow = firstStats.OverflowFlags() | settledStats.OverflowFlags();
                tr.pending = renderer.StreamingStats().pendingRequests;
                if (!o.screenshot.empty()) {
                    // <screenshot stem>_tour_<stop>.bmp next to the main screenshot.
                    std::filesystem::path shot(o.screenshot);
                    std::string stopName = name;
                    std::replace(stopName.begin(), stopName.end(), ' ', '_');
                    shot.replace_filename(shot.stem().string() + "_tour_" + stopName + shot.extension().string());
                    std::vector<std::uint32_t> pixels;
                    if (renderer.ReadbackColorRgba8(pixels)) {
                        (void)SaveBmp(shot.string(), pixels, renderer.Width(), renderer.Height());
                    }
                }
                const GeometryStreamingStats& after = renderer.StreamingStats();
                tr.frames -= quiet;
                tr.streamed = after.totalStreamedIn - before.totalStreamedIn;
                tr.evicted = after.totalEvicted - before.totalEvicted;
                tr.poolUsedMB = after.poolUsedMB;
                tr.invariant = renderer.ValidateStreamingInvariants();
                tourResults.push_back(tr);
            }
        }

        std::printf("\nGPU timings over %u frames (avg / min / max ms):\n", gpu.total.count);
        auto line = [](const char* name, const benchmark::Samples& a) { std::printf("  %-22s %8.3f %8.3f %8.3f\n", name, a.Mean(), a.mn, a.mx); };
        line("Phase 1 cull", gpu.p1c);
        line("Phase 1 draw", gpu.p1d);
        line("Hi-Z build (phase 1)", gpu.h1);
        line("Phase 2 cull", gpu.p2c);
        line("Phase 2 draw", gpu.p2d);
        line("Hi-Z build (final)", gpu.h2);
        if (measureGrass) {
            line("Distant grass", gpu.grass);
        }
        line("TOTAL GPU", gpu.total);
        if (gpu.Rejected()) {
            std::printf("  CPU and geometry use all %u measured frames.\n", o.frames);
        }
        line("CPU submit", cpu);

        std::printf("\nPer-frame averages:\n");
        std::printf("  indirect draw calls      : %u (one per material bucket and index window per phase)\n", drawCalls);
        std::printf("  compute dispatches       : %u\n", dispatches);
        std::printf("  visible instances        : %.0f / %u\n", visInst / n, sum.instanceCount);
        std::printf("  candidate clusters       : %.0f\n", cand / n);
        std::printf("  DAG-selected clusters    : %.0f\n", dag / n);
        std::printf("  frustum-culled clusters  : %.0f\n", frus / n);
        std::printf("  cone-culled clusters     : %.0f\n", cone / n);
        std::printf("  Hi-Z culled clusters     : %.0f\n", hizCl / n);
        std::printf("  Hi-Z culled instances    : %.0f\n", hizInst / n);
        std::printf("  phase-2 rescued clusters : %.0f\n", rescued / n);
        std::printf("  drawn clusters           : %.0f\n", drawn / n);
        std::printf("  software clusters        : %.0f\n", swClusters / n);
        std::printf("  software triangles       : %.0f\n", swTriangles / n);
        std::printf("  visible triangles        : %.0f\n", tris / n);
        std::printf("  overflow flags           : 0x%X\n", overflow);
        if (validCmp) {
            const double triPct = 100.0 * (1.0 - trisHiz / trisNoHiz);
            std::printf("  Hi-Z cull (vs Hi-Z off)  : %.1f%% fewer clusters (%.0f -> %.0f), %.1f%% fewer triangles (%.0f -> %.0f), first %u views\n",
                hizPct, drawnNoHiz / cmpFrames, drawnHiz / cmpFrames, triPct, trisNoHiz / cmpFrames, trisHiz / cmpFrames, cmpFrames);
        } else if (o.hiz) {
            std::printf("  Hi-Z cull (vs Hi-Z off)  : unavailable (overflow 0x%X or empty baseline)\n", cmpOverflow);
        }
        const std::uint64_t vram = renderer.QueryProcessVideoMemoryBytes();
        std::printf("  process VRAM in use      : %.1f MB\n", static_cast<double>(vram) / 1048576.0);
        std::printf("  geometry VRAM            : %.1f MiB (static %.1f MiB), scene+work buffers %.1f MiB\n",
            static_cast<double>(sum.geometryBytes) / 1048576.0, static_cast<double>(sum.staticGeometryBytes) / 1048576.0,
            static_cast<double>(sum.gpuBytes) / 1048576.0);
        if (streamAfterMeasure.enabled) {
            const auto& ss = streamAfterMeasure;
            std::printf("\nGeometry streaming:\n");
            std::printf("  first frame              : %.0f visible triangles from pinned roots only\n", firstFrameTris);
            std::printf("  converged after          : %u frames (%.0f ms wall incl. %u warmup), peak upload %.2f MiB/frame, peak streaming CPU %.3f ms"
                        " (+ %.3f ms ring-full GPU wait)\n",
                convergedAt, warmMs, o.warmup, peakUploadMB, peakStreamCpuMs, peakStreamWaitMs);
            std::printf("  resident groups          : %u / %u (pinned roots %u), after warmup %u\n", ss.residentGroups, ss.totalGroups,
                ss.pinnedRootGroups, streamAfterWarmup.residentGroups);
            std::printf("  pool used / budget       : %.1f / %.1f MiB (%u / %u slots), pinned roots %.1f MiB\n", ss.poolUsedMB, ss.poolBudgetMB,
                ss.poolSlotsUsed, ss.poolSlotsTotal, ss.pinnedMB);
            std::printf("  streamed / evicted       : %llu / %llu groups total, %.1f / %.1f per measured frame, pending %u\n",
                static_cast<unsigned long long>(ss.totalStreamedIn), static_cast<unsigned long long>(ss.totalEvicted), streamedIn / n, evicted / n,
                ss.pendingRequests);
            std::printf("  streaming CPU            : %.3f ms avg / %.3f ms max per frame, GPU wait %.3f ms avg (%u readback drops)\n",
                streamCpu.Mean(), streamCpu.mx, streamWait.Mean(), ss.feedbackDropped);
            const std::string inv = renderer.ValidateStreamingInvariants();
            std::printf("  residency invariant      : %s\n", inv.empty() ? "OK (every resident group's parents resident, pool accounting exact)" : inv.c_str());
            if (ss.diskBacked) {
                std::printf("  disk streaming           : %llu reads, %.1f MiB read in %.1f ms worker I/O (%.1f MB/s), %llu errors, %u open handles,"
                            " payload cache %.2f MiB, CPU backing store %.1f MiB\n",
                    static_cast<unsigned long long>(ss.diskReadsTotal), ss.diskReadMBTotal, ss.diskReadMsTotal,
                    ss.diskReadMsTotal > 0.0 ? ss.diskReadMBTotal / (ss.diskReadMsTotal / 1000.0) : 0.0, static_cast<unsigned long long>(ss.diskReadErrors),
                    ss.openFileHandles, ss.diskReadyMB, ss.cpuBackingStoreMB);
            } else {
                std::printf("  in-RAM streaming         : CPU backing store %.1f MiB\n", ss.cpuBackingStoreMB);
            }
        }
        if (measureGrass) {
            const auto& gi = renderer.GrassInfo();
            std::printf("\nDistant grass:\n");
            std::printf("  window                   : %u cells, %u instances (%.2f MiB), rebuilt %u times, last rebuild %.3f ms CPU\n", gi.windowCells,
                gi.windowInstances, gi.windowMB, gi.windowUpdates, gi.lastWindowUpdateMs);
            std::printf("  last frame               : tested %u, active-cell culled %u, distance culled %u, frustum culled %u, Hi-Z culled %u,"
                        " visible %u, chunks %u (overflow %u)\n",
                grassStats.Tested(), grassStats.ActiveCellCulled(), grassStats.DistanceCulled(), grassStats.FrustumCulled(), grassStats.HiZCulled(),
                grassStats.Visible(), grassStats.Chunks(), grassStats.Overflow());
            std::printf("  GPU / CPU memory         : %.1f MiB GPU, %.1f MiB CPU cache\n", static_cast<double>(gi.gpuBytes) / 1048576.0, gi.cpuMB);
        }
        const ProcessMemory memEnd = QueryProcessMemory();
        std::printf("\nProcess RAM (PROCESS_MEMORY_COUNTERS_EX):\n");
        std::printf("  after scene load (CPU)   : %.1f MB private, %.1f MB working set\n", memLoaded.privateMB, memLoaded.workingSetMB);
        std::printf("  after GPU commit         : %.1f MB private, %.1f MB working set\n", memCommitted.privateMB, memCommitted.workingSetMB);
        std::printf("  after convergence        : %.1f MB private, %.1f MB working set\n", memConverged.privateMB, memConverged.workingSetMB);
        std::printf("  end of benchmark         : %.1f MB private, %.1f MB working set (peak %.1f MB private, %.1f MB working set)\n", memEnd.privateMB,
            memEnd.workingSetMB, memEnd.peakPrivateMB, memEnd.peakWorkingSetMB);
        if (!tourResults.empty()) {
            std::printf("\nFast-travel tour (camera cut, Hi-Z history invalidated; settled = 8 quiet streaming frames):\n");
            std::printf("  %-11s %14s %14s %7s %9s %8s %9s %8s %8s  %s\n", "stop", "frame-1 tris", "settled tris", "frames", "streamed", "evicted",
                "pool MiB", "overflow", "pending", "invariant");
            for (const auto& tr : tourResults) {
                std::printf("  %-11s %14.0f %14.0f %7u %9llu %8llu %9.1f %8X %8u  %s\n", tr.name.c_str(), tr.firstTris, tr.settledTris, tr.frames,
                    static_cast<unsigned long long>(tr.streamed), static_cast<unsigned long long>(tr.evicted), tr.poolUsedMB, tr.overflow, tr.pending,
                    tr.invariant.empty() ? "OK" : tr.invariant.c_str());
            }
        }
        std::printf("  front-face winding       : %s (projection-derived)\n", renderer.LastFrontCounterClockwise() ? "CCW" : "CW");
        std::printf("\nRESULT total_gpu_ms=%.3f cpu_submit_ms=%.3f draw_calls=%u visible_tris=%.0f drawn_clusters=%.0f hiz_cluster_reduction_pct=%.1f vram_mb=%.1f d3d_debug_layer=0"
                    " pool_mb=%u geometry_mb=%.1f scene_gpu_mb=%.1f resident_groups=%u total_groups=%u pool_used_mb=%.1f"
                    " disk_backed=%d load_ms=%.1f upload_ms=%.1f converged_frames=%u ram_private_mb=%.1f ram_ws_mb=%.1f ram_peak_private_mb=%.1f"
                    " grass_ms=%.3f grass_visible=%u gpu_valid_frames=%u gpu_rejected_frames=%u gpu_unavailable_frames=%u gpu_malformed_frames=%u"
                    " gpu_disjoint_frames=%u hiz_comparison_valid=%d hiz_comparison_frames=%u\n",
            gpu.total.Mean(), cpu.Mean(), drawCalls, tris / n, drawn / n, hizPct, static_cast<double>(vram) / 1048576.0,
            o.poolMB, static_cast<double>(sum.geometryBytes) / 1048576.0, static_cast<double>(sum.gpuBytes) / 1048576.0,
            streamAfterMeasure.enabled ? streamAfterMeasure.residentGroups : sum.groupCount, sum.groupCount, streamAfterMeasure.poolUsedMB,
            streamAfterMeasure.diskBacked ? 1 : 0, std::chrono::duration<double, std::milli>(t1 - t0).count(),
            std::chrono::duration<double, std::milli>(t2 - t1).count(), convergedAt, memConverged.privateMB, memConverged.workingSetMB,
            memEnd.peakPrivateMB, gpu.grass.Mean(), grassStats.Visible(), gpu.total.count, gpu.Rejected(), gpu.unavailable, gpu.malformed,
            gpu.disjoint, validCmp ? 1 : 0, cmpFrames);
        return 0;
    }

    // =========================================================================================
    // Interactive viewer
    // =========================================================================================
    struct ViewerState
    {
        D3D11NaniteRenderer* renderer = nullptr;
        bool resizePending = false;
        std::uint32_t newWidth = 0, newHeight = 0;
        bool rmbDown = false;
        POINT lastMouse{};
        float yaw = 0.0f, pitch = 0.0f;
        bool keys[256] = {};
    };
    ViewerState g_viewer;

    LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam)
    {
        if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wParam, lParam)) {
            return 1;
        }
        const bool imguiMouse = ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureMouse;
        const bool imguiKeys = ImGui::GetCurrentContext() && ImGui::GetIO().WantCaptureKeyboard;
        switch (msg) {
        case WM_SIZE:
            if (wParam != SIZE_MINIMIZED) {
                g_viewer.resizePending = true;
                g_viewer.newWidth = LOWORD(lParam);
                g_viewer.newHeight = HIWORD(lParam);
            }
            return 0;
        case WM_RBUTTONDOWN:
            if (!imguiMouse) {
                g_viewer.rmbDown = true;
                g_viewer.lastMouse = { GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                SetCapture(hwnd);
            }
            return 0;
        case WM_RBUTTONUP:
            g_viewer.rmbDown = false;
            ReleaseCapture();
            return 0;
        case WM_MOUSEMOVE:
            if (g_viewer.rmbDown) {
                const POINT p{ GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam) };
                g_viewer.yaw -= static_cast<float>(p.x - g_viewer.lastMouse.x) * 0.0035f;
                g_viewer.pitch -= static_cast<float>(p.y - g_viewer.lastMouse.y) * 0.0035f;
                g_viewer.pitch = std::clamp(g_viewer.pitch, -1.55f, 1.55f);
                g_viewer.lastMouse = p;
            }
            return 0;
        case WM_KEYDOWN:
            if (!imguiKeys && wParam < 256) {
                g_viewer.keys[wParam] = true;
            }
            return 0;
        case WM_KEYUP:
            if (wParam < 256) {
                g_viewer.keys[wParam] = false;
            }
            return 0;
        case WM_KILLFOCUS:
            std::fill(std::begin(g_viewer.keys), std::end(g_viewer.keys), false);
            g_viewer.rmbDown = false;
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
        }
        return DefWindowProcW(hwnd, msg, wParam, lParam);
    }

    enum class Preset : int
    {
        Tamriel100k = 0,
        Tamriel20k,
        OcclusionWall,
        HeroFlyIn,
        Micro,
        SnanGallery,
        RealTamriel, VirtualTerrain
    };

    int RunViewer(const Options& o)
    {
        const HINSTANCE hinst = GetModuleHandleW(nullptr);
        WNDCLASSEXW wc{ sizeof(WNDCLASSEXW) };
        wc.style = CS_HREDRAW | CS_VREDRAW;
        wc.lpfnWndProc = WndProc;
        wc.hInstance = hinst;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.lpszClassName = L"SkyrimNaniteViewer";
        RegisterClassExW(&wc);

        const std::uint32_t initW = o.widthSet ? o.width : 1600u;
        const std::uint32_t initH = o.widthSet ? o.height : 900u;
        RECT rc{ 0, 0, static_cast<LONG>(initW), static_cast<LONG>(initH) };
        AdjustWindowRect(&rc, WS_OVERLAPPEDWINDOW, FALSE);
        HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"SkyrimNanite - Stage 1 GPU-Driven Nanite Viewer", WS_OVERLAPPEDWINDOW,
            CW_USEDEFAULT, CW_USEDEFAULT, rc.right - rc.left, rc.bottom - rc.top, nullptr, nullptr, hinst, nullptr);
        if (!hwnd) {
            std::fprintf(stderr, "CreateWindow failed\n");
            return 1;
        }

        D3D11NaniteRenderer renderer;
        RendererConfig cfg;
        cfg.width = initW;
        cfg.height = initH;
        cfg.hwnd = hwnd;
        cfg.geometryPoolMB = o.poolMB;
        cfg.streamBudgetMBPerFrame = o.streamMB;
        std::string err;
        if (!renderer.Initialize(cfg, &err)) {
            MessageBoxA(hwnd, err.c_str(), "SkyrimNanite renderer init failed", MB_ICONERROR);
            return 2;
        }
        g_viewer.renderer = &renderer;
        ShowWindow(hwnd, SW_SHOWDEFAULT);
        UpdateWindow(hwnd);

        IMGUI_CHECKVERSION();
        ImGui::CreateContext();
        ImGui::GetIO().IniFilename = nullptr;   // don't drop imgui.ini into the working directory
        ImGui::StyleColorsDark();
        ImGui_ImplWin32_Init(hwnd);
        ImGui_ImplDX11_Init(renderer.Device(), renderer.Context());

        std::vector<snan::SnanAsset> loaded;
        std::vector<std::string> loadedNames;
        std::string loadReport;
        if (!o.snanPaths.empty()) {
            LoadSnanAssets(o.snanPaths, loaded, loadedNames, &loadReport);
        }

        Preset preset = o.RealTamriel() ? Preset::RealTamriel : !o.virtualTerrain.empty() ? Preset::VirtualTerrain :
            o.sceneName == "micro" ? Preset::Micro :
            (loaded.empty() ? Preset::Tamriel100k : Preset::SnanGallery);
        Scene scene;
        Camera camera;
        float moveSpeed = 2000.0f;
        RenderSettings settings;
        settings.softwareRaster = o.softwareRaster;
        settings.forceSm5Raster = o.forceSm5Raster;
        settings.debugMode = o.debugMode;
        bool vsync = true;
        bool autoFly = false;
        float flyT = 0.0f;
        std::string status;

        auto loadPreset = [&](Preset p) {
            switch (p) {
            case Preset::VirtualTerrain: scene = TerrainScene(o); renderer.ClearScene(); break;
            case Preset::Tamriel100k: scene = BuildTamrielScaleBenchmarkScene(100000, o.snanPaths); break;
            case Preset::Tamriel20k: scene = BuildTamrielScaleBenchmarkScene(20000, o.snanPaths); break;
            case Preset::OcclusionWall: scene = BuildOcclusionWallScene(); break;
            case Preset::HeroFlyIn: scene = BuildSingleHeroFlyInScene(); break;
            case Preset::Micro: scene = BuildMicroTriangleScene(); break;
            case Preset::SnanGallery: scene = BuildAssetGalleryScene(loaded, loadedNames); break;
            case Preset::RealTamriel: {
                std::uint64_t atlasBytes = 0;
                std::string loadError;
                if (!BuildRequestedScene(o, renderer, scene, atlasBytes, loadError)) {
                    status = "Real Tamriel load failed: " + loadError;
                    scene = Scene{};
                }
                break;
            }
            }
            if (p != Preset::RealTamriel) ClearViewerWorld(renderer);
            ApplyCameraOverrides(o, scene);
            std::string e;
            const bool uploaded = p == Preset::VirtualTerrain ? LoadViewerLand(o, renderer, scene) :
                p == Preset::RealTamriel ? UploadSceneMove(renderer, scene, &e) : UploadScene(renderer, scene, &e);
            if (p == Preset::RealTamriel) {
                renderer.ReleaseSceneSourceData();
                if (uploaded && !LoadViewerLand(o, renderer, scene)) loadReport += " LAND unavailable.";
            }
            status = uploaded ? ("Loaded: " + scene.name) : ("Upload failed: " + e);
            camera = CameraFromScene(scene);
            g_viewer.yaw = std::atan2(camera.forward.y, camera.forward.x);
            g_viewer.pitch = std::asin(std::clamp(camera.forward.z, -1.0f, 1.0f));
            moveSpeed = p == Preset::HeroFlyIn ? 400.0f : (p == Preset::OcclusionWall ? 1500.0f : (p == Preset::RealTamriel ? 6000.0f : 4000.0f));
            autoFly = false;
        };
        loadPreset(preset);

        auto last = std::chrono::steady_clock::now();
        bool running = true;
        while (running) {
            MSG msg;
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
                if (msg.message == WM_QUIT) {
                    running = false;
                }
            }
            if (!running) {
                break;
            }
            if (g_viewer.resizePending && g_viewer.newWidth > 0 && g_viewer.newHeight > 0) {
                g_viewer.resizePending = false;
                ImGui_ImplDX11_InvalidateDeviceObjects();
                std::string resizeError;
                if (!renderer.Resize(g_viewer.newWidth, g_viewer.newHeight, &resizeError)) {
                    status = "Resize failed: " + resizeError;
                }
                ImGui_ImplDX11_CreateDeviceObjects();
            }

            const auto now = std::chrono::steady_clock::now();
            const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.1f);
            last = now;

            // Free camera.
            const XMFLOAT3 fwd{ std::cos(g_viewer.pitch) * std::cos(g_viewer.yaw), std::cos(g_viewer.pitch) * std::sin(g_viewer.yaw), std::sin(g_viewer.pitch) };
            camera.forward = fwd;
            const XMFLOAT3 right{ std::sin(g_viewer.yaw), -std::cos(g_viewer.yaw), 0.0f };
            const float speed = moveSpeed * dt * (g_viewer.keys[VK_SHIFT] ? 5.0f : 1.0f) * (g_viewer.keys[VK_CONTROL] ? 0.2f : 1.0f);
            auto move = [&](const XMFLOAT3& d, float s) {
                camera.position.x += d.x * s;
                camera.position.y += d.y * s;
                camera.position.z += d.z * s;
            };
            if (g_viewer.keys['W']) move(fwd, speed);
            if (g_viewer.keys['S']) move(fwd, -speed);
            if (g_viewer.keys['D']) move(right, speed);
            if (g_viewer.keys['A']) move(right, -speed);
            if (g_viewer.keys['E']) move({ 0.0f, 0.0f, 1.0f }, speed);
            if (g_viewer.keys['Q']) move({ 0.0f, 0.0f, 1.0f }, -speed);
            if (g_viewer.keys[VK_ESCAPE]) {
                running = false;
            }
            if (autoFly && preset == Preset::HeroFlyIn) {
                flyT = std::fmod(flyT + dt * 0.08f, 1.0f);
                const float dist = 200000.0f * std::pow(500.0f / 200000.0f, flyT);
                camera.position = { 0.0f, -dist, 0.0f };
                g_viewer.yaw = 1.5707963f;
                g_viewer.pitch = 0.0f;
            }

            renderer.RenderFrame(camera, settings);

            ImGui_ImplDX11_NewFrame();
            ImGui_ImplWin32_NewFrame();
            ImGui::NewFrame();
            ImGui::SetNextWindowPos(ImVec2(10, 10), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(400, 0), ImGuiCond_FirstUseEver);
            ImGui::Begin("SkyrimNanite Stage 1");
            ImGui::TextUnformatted(renderer.AdapterName().c_str());
            ImGui::Text("%u x %u  |  %s", renderer.Width(), renderer.Height(), status.c_str());

            const char* presets[] = { "Tamriel 100k instances", "Tamriel 20k instances", "Occlusion wall (2-phase Hi-Z)", "Hero fly-in",
                                      "Micro triangles", "Loaded .snan gallery", "Real Tamriel (cooked cache)", "Virtual terrain" };
            int presetIdx = static_cast<int>(preset);
            if (ImGui::Combo("Scene", &presetIdx, presets, !o.virtualTerrain.empty() && !o.RealTamriel() ? 8 :
                    o.RealTamriel() ? 7 : (loaded.empty() ? 5 : 6)) &&
                (presetIdx != static_cast<int>(Preset::SnanGallery) || !loaded.empty()) &&
                (presetIdx != static_cast<int>(Preset::RealTamriel) || o.RealTamriel())) {
                preset = static_cast<Preset>(presetIdx);
                loadPreset(preset);
            }
            ImGui::SliderFloat("Speed", &moveSpeed, 50.0f, 50000.0f, "%.0f", ImGuiSliderFlags_Logarithmic);
            ImGui::SliderFloat("Pixel error", &settings.errorThresholdPx, 0.5f, 8.0f, "%.2f px");
            ImGui::Checkbox("Reverse-Z (D32)", &settings.reverseZ);
            ImGui::SameLine();
            ImGui::Checkbox("2-phase Hi-Z", &settings.enableHiZ);
            ImGui::Checkbox("Backface cone cull", &settings.enableBackfaceCone);
            ImGui::SameLine();
            ImGui::Checkbox("VSync", &vsync);
            ImGui::Checkbox("Software micro-triangles", &settings.softwareRaster);
            if (settings.softwareRaster) {
                ImGui::Checkbox("Force SM5 replay", &settings.forceSm5Raster);
                ImGui::Text("Raster backend: %s", renderer.ActiveRasterMode());
            }
            const char* modes[] = { "Lit", "ClusterID", "LodLevel", "Normals", "Overdraw", "Wireframe", "Raster (HW blue / SW orange)", "Triangles" };
            int mode = static_cast<int>(settings.debugMode);
            if (ImGui::Combo("Debug view", &mode, modes, IM_ARRAYSIZE(modes))) {
                settings.debugMode = static_cast<DebugMode>(mode);
            }
            if (preset == Preset::HeroFlyIn) {
                ImGui::Checkbox("Auto fly-in 200k -> 500 units", &autoFly);
            }
            if (preset == Preset::OcclusionWall) {
                bool wallOn = renderer.IsCellVisible(scene.occluderCell);
                if (ImGui::Checkbox("Occluder wall cell visible", &wallOn)) {
                    renderer.SetCellVisible(scene.occluderCell, wallOn);
                }
            }
            ImGui::Text("Camera %.0f %.0f %.0f", camera.position.x, camera.position.y, camera.position.z);

            const GpuPassTimings& t = renderer.LatestTimings();
            const GpuFrameStats& s = renderer.LatestStats();
            ImGui::Separator();
            ImGui::Text("GPU total %.3f ms", t.totalMs);
            ImGui::Text("  P1 cull %.3f  draw %.3f  HiZ %.3f", t.phase1CullMs, t.phase1DrawMs, t.hizBuild1Ms);
            ImGui::Text("  P2 cull %.3f  draw %.3f  HiZ %.3f", t.phase2CullMs, t.phase2DrawMs, t.hizBuild2Ms);
            ImGui::Text("CPU draw calls      %u (indirect)", renderer.IndirectDrawCallsLastFrame());
            ImGui::Text("Instances visible   %u / %u", s.VisibleInstances(), renderer.Summary().instanceCount);
            ImGui::Text("DAG-selected        %u", s.DagSelectedClusters());
            ImGui::Text("Drawn clusters      %u (avg LOD %.2f)", s.DrawnClusters(), s.AverageLodLevel());
            const double hizDen = static_cast<double>(s.DrawnClusters()) + s.HiZCulledClusters();
            ImGui::Text("Hi-Z culled         %u clusters (%.1f%%), %u inst", s.HiZCulledClusters(),
                hizDen > 0 ? 100.0 * s.HiZCulledClusters() / hizDen : 0.0, s.HiZCulledInstances());
            ImGui::Text("Cone / frustum      %u / %u", s.ConeCulledClusters(), s.FrustumCulledClusters());
            ImGui::Text("Phase-2 rescued     %u", s.Phase2RescuedClusters());
            ImGui::Text("Visible triangles   %u", s.VisibleTriangles());
            const GeometryStreamingStats& gs = renderer.StreamingStats();
            ImGui::Separator();
            if (gs.enabled) {
                ImGui::Text("Geometry streaming  pool %.1f / %.1f MB", gs.poolUsedMB, gs.poolBudgetMB);
                ImGui::Text("  resident groups   %u / %u (pinned %u, %.1f MB)", gs.residentGroups, gs.totalGroups, gs.pinnedRootGroups, gs.pinnedMB);
                ImGui::Text("  in / out / pend   %u / %u / %u  (%.2f MB, %.3f ms CPU)", gs.streamedInThisFrame, gs.evictedThisFrame,
                    gs.pendingRequests, gs.uploadedMBThisFrame, gs.cpuMsThisFrame);
            } else {
                ImGui::Text("Geometry streaming  off (static %.1f MB)", static_cast<double>(renderer.Summary().geometryBytes) / 1048576.0);
            }
            if (s.OverflowFlags()) {
                ImGui::TextColored(ImVec4(1, 0.3f, 0.3f, 1), "Overflow flags 0x%X", s.OverflowFlags());
            }
            if (!loadReport.empty()) {
                ImGui::TextWrapped("%s", loadReport.c_str());
            }
            ImGui::TextDisabled("RMB drag: look  WASD/QE: move  Shift: fast");
            ImGui::End();
            ImGui::Render();

            ID3D11RenderTargetView* rtv = renderer.BackBufferRtv();
            renderer.Context()->OMSetRenderTargets(1, &rtv, nullptr);
            D3D11_VIEWPORT vp{ 0, 0, static_cast<float>(renderer.Width()), static_cast<float>(renderer.Height()), 0, 1 };
            renderer.Context()->RSSetViewports(1, &vp);
            ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
            renderer.Present(vsync);
        }

        ImGui_ImplDX11_Shutdown();
        ImGui_ImplWin32_Shutdown();
        ImGui::DestroyContext();
        renderer.Shutdown();
        DestroyWindow(hwnd);
        return 0;
    }
}

int main(int argc, char** argv)
{
    Options o;
    if (!ParseArgs(argc, argv, o)) {
        return 1;
    }
    return o.benchmark ? RunBenchmark(o) : RunViewer(o);
}
