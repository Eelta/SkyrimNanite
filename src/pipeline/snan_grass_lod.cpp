#include "pipeline/DistantTextureAtlas.h"
#include "pipeline/GrassLod.h"
#include <chrono>
#include <iostream>
#include <string_view>

int wmain(int argc, wchar_t **argv)
try
{
    using namespace snan;
    using namespace snan::pipeline;
    uint32_t layers = 4;
    if (argc == 4 && std::wstring_view(argv[2]) == L"--layers" &&
        (std::wstring_view(argv[3]) == L"2" || std::wstring_view(argv[3]) == L"4"))
        layers = std::wstring_view(argv[3]) == L"2" ? 2u : 4u;
    else if (argc != 2)
        throw std::runtime_error("Usage: snan_grass_lod <cache directory> [--layers 2|4]");
    const std::filesystem::path dir(argv[1]);
    const auto start = std::chrono::steady_clock::now();
    SgrsGrassCache grass;
    std::string error;
    if (!LoadSgrsFile(dir / "grass.sgrs", grass, &error))
        throw std::runtime_error(error);
    const auto atlas = SnanTextureAtlas::Load(dir / "diffuse.satl");
    const auto lod = BakeGrassLod(grass, atlas, layers);
    SaveGrassLod(dir / "grass.slod", grass, atlas, lod);
    std::cout << "grass.slod meshes=" << lod.entries.size() << "/" << grass.meshes.size() << " bytes=" << lod.rgba.size()
              << " layers=" << lod.layerCount << " seconds=" << std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count() << '\n';
    for (const auto &entry : lod.entries)
        std::cout << "  " << entry.mesh << " " << grass.meshes[entry.mesh].nifPath << '\n';
    return 0;
}
catch (const std::exception &e)
{
    std::cerr << e.what() << '\n';
    return 1;
}
