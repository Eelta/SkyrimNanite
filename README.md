# Skyrim Nanite

GPU-driven clustered distant geometry and LOD renderer for Skyrim Special Edition (`1.5.97`) and Anniversary Edition (`1.6.1170`), built on Direct3D 11 and Shader Model 5.0.

Skyrim Nanite builds clustered meshlet DAGs and distant texture atlases straight from your installed mods on first launch, then renders distant trees, buildings, rocks, and grass with per-frame screen-space error selection and two-phase Hi-Z occlusion culling.

- **Download:** [Nexus Mods](https://www.nexusmods.com/skyrimspecialedition/mods/204993)
- **License:** [GNU General Public License v3](LICENSE). Third-party dependency notices are in [docs/THIRD_PARTY.md](docs/THIRD_PARTY.md) and `docs/third_party/`.

## Components

- **`src/core/` (`SkyrimNaniteFormat`, `SkyrimNaniteCore`)**: NIF mesh loading, meshlet clustering and simplification DAG builder, quantized binary `.snan`, `.sgrs`, and shadow batch formats.
- **`src/world/`**: Multi-plugin ESM, ESP, and ESL worldspace scanner, BSA v104 and v105 reader with loose-file VFS overlay, Base Object Swapper, grass cache, animation, emittance, and FX catalogs.
- **`src/pipeline/` (`SkyrimNanitePipelineLib`, `snan_cook_world`, `snan_grass_lod`, `snan_add_season`, `SkyrimNaniteBuilder`)**: Multi-threaded incremental world cooker, GPU BC3 distant diffuse and normal atlas baker, seasonal variant builder, and the automatic first-launch builder UI.
- **`src/viewer/` (`SkyrimNaniteViewerLib`, `SkyrimNaniteViewer`)**: Direct3D 11 SM5.0 compute DAG traversal, two-phase Reverse-Z Hi-Z occlusion culling, GPU triangle compaction, `DrawInstancedIndirect` rendering, opt-in hybrid compute micro-triangle software rasterizer and visibility buffer (with runtime-probed NVAPI 64-bit single-pass and pure SM5 fallback), distant shadows, ENB and Community Shaders (1.x and 2.x) lighting resolve, and standalone sandbox viewer.
- **`src/skse/` (`SkyrimNanite.dll`)**: SKSE64 plugin for SE `1.5.97` and AE `1.6.1170` via CommonLibSSE-NG and Detours, per-pass vanilla `.bto` and `.btt` suppression, walled-city parent-world LOD with instant exterior handoff, live cell transition blending, and in-game ImGui overlay (`Shift+Home` panel, `Ctrl+Shift+F9` live toggle).
- **`tests/`**: Catch2 unit and D3D11 GPU integration test suites.

## Building from source

Requires Windows x64, Visual Studio 2022, CMake 3.24+, `VCPKG_ROOT` (`spdlog`, `simpleini`, `directxmath`, `directxtk`, `imgui`, `catch2`), and `TRP_DEPENDENCY_ROOT` (`CommonLibSSE-NG`, `detours`, `vcpkg_installed`).

```powershell
# 1. Fetch third-party C++ libraries (meshoptimizer, nifly, lz4, miniz)
.\scripts\fetch_deps.ps1

# 2. Configure and build all tools, viewer, SKSE plugin, and tests
cmake --preset default
cmake --build --preset release

# 3. Run unit and D3D11 GPU tests
ctest --test-dir out/build/default -C Release --output-on-failure

# 4. Package the installable mod archive
python -B scripts\package_mod.py
```

## Runtime defaults

Default settings ship in `package/SKSE/Plugins/SkyrimNanite.ini`. By default, `Worlds=auto` cooks `Tamriel`, `DLC2SolstheimWorld`, `DLC01FalmerValley`, and up to three large standalone modded exterior worlds (skipping missing DLC and walled cities), `AutoCookVisitedWorlds=true` adds other visited exterior worlds on the next launch, and the five walled cities (`WhiterunWorld`, `SolitudeWorld`, `WindhelmWorld`, `RiftenWorld`, `MarkarthWorld`) reuse Tamriel's resident cache automatically. Base Object Swapper 2.6 through 3.5+ deterministic rules are supported.
