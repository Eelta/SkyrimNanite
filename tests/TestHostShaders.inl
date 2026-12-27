#pragma once
#include <filesystem>
#include <fstream>
#include <string>

// The parts of an installed Community Shaders that our resolve includes, with fixed lighting.
static void WriteTestHostShaders(const std::filesystem::path& common)
{
    std::filesystem::create_directory(common);
    for (const auto* file : {"GBuffer", "MotionBlur", "Permutation", "ShadowSampling", "Color"})
        std::ofstream(common / (std::string(file) + ".hlsli")) << '\n';
    std::ofstream(common / "SharedData.hlsli") << R"(
namespace SharedData {
    struct LODBlendingSettings {
        float LODTerrainBrightness;
        float LODObjectBrightness;
        float LODObjectSnowBrightness;
        bool DisableTerrainVertexColors;
        float LODTerrainGamma;
        float LODObjectGamma;
        float LODObjectSnowGamma;
        float pad0;
    };
    cbuffer Shared : register(b5) { float3 DirLightDirection; float MipBias; LODBlendingSettings lodBlendingSettings; };
    struct Grass { bool OverrideComplexGrassSettings; float BasicGrassBrightness; };
    static const Grass grassLightingSettings = {false, 0.8};
    float3 GetAmbient(float3 n) { return 1 + MipBias; }
}
namespace FrameBuffer {
    static const float3 CameraPosAdjust = 0, CameraPreviousPosAdjust = 0;
    static const float3x3 CameraView = float3x3(1,0,0, 0,1,0, 0,0,1);
}
namespace Color {
    float3 Diffuse(float3 v) { return v; }
    float VanillaNormalization() { return 1; }
    float3 Ambient(float3 v) { return v; }
    float3 RGBToYCoCg(float3 v) { return v; }
    float3 Albedo(float3 v) { return v; }
    static const float BRDFScale = 1;
}
namespace ColorManagement {
    float3 DiffuseToWorking(float3 v) { return saturate(v) * saturate(v); }
    float3 SRGBToWorking(float3 v) { return v * v; }
}
namespace ShadowSampling {
    float3 GetDirectionalLighting() { return 0; }
    float GetWorldShadow(float3 pos, float3 offset) { return 1; }
}
namespace MotionBlur { float2 GetSSMotionVector(float4 a, float4 b) { return 0; } }
namespace GBuffer { float2 EncodeNormal(float3 n) { return n.xy; } }
)";
}
