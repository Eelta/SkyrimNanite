cmake_minimum_required(VERSION 3.24)
project(SkyrimNaniteWorld LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(third_party "${CMAKE_CURRENT_SOURCE_DIR}/../../third_party")
set(lz4 "${third_party}/lz4/lib")
set(miniz "${third_party}/miniz")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/miniz_export.h" "#pragma once\n#define MINIZ_EXPORT\n")

add_library(SkyrimNaniteWorldCodecs STATIC
    "${lz4}/lz4.c" "${lz4}/lz4frame.c" "${lz4}/lz4hc.c" "${lz4}/xxhash.c"
    "${miniz}/miniz.c" "${miniz}/miniz_tinfl.c" "${miniz}/miniz_tdef.c" "${miniz}/miniz_zip.c")
target_include_directories(SkyrimNaniteWorldCodecs SYSTEM PUBLIC "${lz4}" "${miniz}" "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(SkyrimNaniteWorldCodecs PUBLIC MINIZ_NO_ZLIB_COMPATIBLE_NAMES)

add_library(SkyrimNaniteWorldLib STATIC
    AnimationCatalog.cpp AnimationCatalog.h
    BaseSwaps.cpp BaseSwaps.h
    EmittanceCatalog.cpp EmittanceCatalog.h
    EnableParents.cpp EnableParents.h
    TerrainShadow.cpp TerrainShadow.h
    LandSurface.cpp LandSurface.h
    VirtualTerrain.cpp VirtualTerrain.h
    CgidGrassLoader.cpp CgidGrassLoader.h Mo2Profile.cpp Mo2Profile.h BsaReader.cpp BsaReader.h EsmWorldScanner.cpp EsmWorldScanner.h WorldCacheFormat.cpp WorldCacheFormat.h)
target_include_directories(SkyrimNaniteWorldLib PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}")
target_link_libraries(SkyrimNaniteWorldLib PRIVATE SkyrimNaniteWorldCodecs)
add_executable(snan_scan_world snan_scan_world.cpp)
target_link_libraries(snan_scan_world PRIVATE SkyrimNaniteWorldLib)
if(MSVC)
    target_compile_options(SkyrimNaniteWorldCodecs PRIVATE /W0)
    target_compile_options(SkyrimNaniteWorldLib PRIVATE /W4 /MP)
    target_compile_options(snan_scan_world PRIVATE /W4)
endif()

option(SNAN_BUILD_TESTS "Build SkyrimNanite tests" ON)
if(SNAN_BUILD_TESTS)
    enable_testing()
    find_package(Catch2 3 CONFIG REQUIRED)
    add_executable(SkyrimNaniteWorldTests WorldScannerTests.cpp)
    target_link_libraries(SkyrimNaniteWorldTests PRIVATE SkyrimNaniteWorldLib SkyrimNaniteWorldCodecs Catch2::Catch2WithMain)
    if(MSVC)
        target_compile_options(SkyrimNaniteWorldTests PRIVATE /W4)
    endif()
    add_test(NAME WorldSynthetic COMMAND SkyrimNaniteWorldTests "[synthetic]")
    add_test(NAME WorldTamriel COMMAND SkyrimNaniteWorldTests "[corpus]")
endif()

