/* Resolve our private surface into the installed renderer's opaque G-buffer.
   Host includes come from Data/Shaders, never from a bundled shader cache. */
#include "NativeSurface.hlsli"
#include "Common/SharedData.hlsli"
#include "Common/GBuffer.hlsli"
#include "Common/MotionBlur.hlsli"
#include "Common/Permutation.hlsli"
#ifdef SNAN_COLOR_MANAGEMENT
#include "Common/ColorManagement.hlsli"
#else
#include "Common/Color.hlsli"
#endif
SamplerState LinearSampler : register(s0);
#define SampColorSampler LinearSampler
#ifdef EXP_HEIGHT_FOG
#include "ExponentialHeightFog/ExponentialHeightFog.hlsli"
#endif
#ifdef PHYSICAL_SKY
#include "PhysicalSky/Common.hlsli"
#endif
#include "Common/ShadowSampling.hlsli"
#ifdef GRASS_LIGHTING
#include "GrassLighting/GrassLighting.hlsli"
#endif

struct OpaqueSurface
{
    float4 diffuse : SV_Target0;
    float4 motion : SV_Target1;
    float4 normal : SV_Target2;
    float4 albedo : SV_Target3;
    float4 specular : SV_Target4;
    float4 reflectance : SV_Target5;
    float4 masks : SV_Target6;
    float4 masks2 : SV_Target7;
    float depth : SV_Depth;
};

OpaqueSurface Resolve(float4 position : SV_Position)
{
    const NaniteSurface p = NaniteLoadSurface(position);
    const bool grass = p.albedo.a < 0.9;
    float3 n = p.shading;
    float3 tint = p.vertexColor.rgb;
#ifdef GRASS_LIGHTING
    if (grass)
    {
        if (SharedData::lodBlendingSettings.DisableTerrainVertexColors) tint = 1;
        // The sphere-normal grass class opts out of clump normal bending.
        if (p.albedo.a < 0.6) n = GrassLighting::GetClumpBlendedNormal(n, p.surface);
    }
#endif
#ifdef SNAN_EYE_ARRAY
    const float3 offset = FrameBuffer::CameraPosAdjust[0].xyz;
    const float3 previousOffset = FrameBuffer::CameraPreviousPosAdjust[0].xyz;
    const float3 viewNormal = mul((float3x3)FrameBuffer::CameraView[0], n);
#else
    const float3 offset = FrameBuffer::CameraPosAdjust.xyz;
    const float3 previousOffset = FrameBuffer::CameraPreviousPosAdjust.xyz;
    const float3 viewNormal = mul((float3x3)FrameBuffer::CameraView, n);
#endif
    float vertexAO = max(tint.r, max(tint.g, tint.b));
#if defined(SNAN_DYNAMIC_LL)
    // Open Shaders selects linear lighting inside these functions, per frame. Like its RunGrass.hlsl, keep the
    // occlusion of Masks2 as authored and convert only the tint that is left.
    float3 albedo = Color::Diffuse(p.albedo.rgb);
    float normalization = Color::VanillaNormalization();
    if (grass) tint /= max(vertexAO, EPSILON_DIVISION);
    tint = Color::AuthoredColor(tint);
#elif defined(SNAN_COLOR_MANAGEMENT)
    // On CS 2.x the same installation can render in Vanilla, Effects 11 or
    // Post Processing mode. Only the last uses linear materials and a 1/pi BRDF.
#if !defined(ENABLE_LL)
    const bool linearLighting = false;
#elif defined(SNAN_TONEMAP_OWNER)
    const bool linearLighting = SharedData::TonemapOwner == SharedData::TonemapOwnerPostProcessing ||
                                SharedData::TonemapOwner == SharedData::TonemapOwnerPostProcessingFallback;
#else
    const bool linearLighting = true;
#endif
    float3 albedo = Color::Albedo(linearLighting ? ColorManagement::DiffuseToWorking(p.albedo.rgb) : p.albedo.rgb);
    float normalization = linearLighting ? Color::BRDFScale : 1.0;
    if (linearLighting)
    {
        tint = ColorManagement::SRGBToWorking(tint);
#ifdef SNAN_TONEMAP_OWNER
        // AO is the brightest authored channel, before any ACEScg gamut transform.
        vertexAO = ColorManagement::SRGBToWorking(vertexAO);
#else
        vertexAO = max(tint.r, max(tint.g, tint.b));
#endif
    }
#ifdef GRASS_LIGHTING
    // RunGrass separates the clump's tint from the occlusion stored in Masks2.
    if (grass) tint /= max(vertexAO, EPSILON_DIVISION);
#endif
#else
    float3 albedo = Color::Diffuse(p.albedo.rgb);
    float normalization = Color::VanillaNormalization();
#ifdef SNAN_LEGACY_GRASS_TINT
    // CS 1.x selects the vertex colour gamma at runtime, independently
    // of the diffuse texture multiplier. Keep occlusion in Masks2.
    if (grass)
    {
        tint = SharedData::lodBlendingSettings.DisableTerrainVertexColors ? 1 : Color::ColorToLinear(tint);
        vertexAO = max(tint.r, max(tint.g, tint.b));
        tint /= max(vertexAO, EPSILON_DIVISION);
    }
#endif
#endif
#ifdef SNAN_LOD_OBJECT
    // As in the installed Lighting.hlsl: after the colour conversion and before the vertex colour. Its separate
    // values for projected snow cannot apply here, because the private surface has the snow blended in.
    if (!grass)
        albedo = pow(abs(albedo), SharedData::lodBlendingSettings.LODObjectGamma) * SharedData::lodBlendingSettings.LODObjectBrightness;
#endif
    if (grass && (abs(p.albedo.a - 0.5) > 0.1 || SharedData::grassLightingSettings.OverrideComplexGrassSettings))
        albedo *= SharedData::grassLightingSettings.BasicGrassBrightness;
    albedo *= tint;
    // The private albedo is UNORM. Scale in the host's working space to preserve highlights.
    if (grass) albedo *= GrassBrightnessScale;

    float3 sun = ShadowSampling::GetDirectionalLighting() * normalization;
#ifdef EXP_HEIGHT_FOG
    if (SharedData::exponentialHeightFogSettings.enabled)
        sun *= ExponentialHeightFog::GetSunlightFogAttenuation(p.rel, offset);
#endif
#ifdef PHYSICAL_SKY
    if (SharedData::physSkyData.enabled)
    {
#ifdef SNAN_EYE_ARRAY
        sun *= PhysSky::SampleTr(normalize(SharedData::DirLightDirection.xyz), LinearSampler);
#else
        sun *= PhysSky::SampleDirLightTr(LinearSampler);
        sun *= PhysSky::GetDirlightTransmittance(p.rel + offset, LinearSampler, true);
#endif
    }
#endif
#ifdef SNAN_EYE_ARRAY
    sun *= ShadowSampling::GetWorldShadow(p.rel, offset, 0);
#else
    sun *= ShadowSampling::GetWorldShadow(p.rel, offset);
#endif
    float3 ambient = Color::Ambient(max(0, SharedData::GetAmbient(n)));
#ifdef IBL
    if (SharedData::iblSettings.EnableIBL)
#ifdef SNAN_COLOR_MANAGEMENT
        ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -n, p.rel);
#else
        ambient = ImageBasedLighting::GetDiffuseIBL(ambient, -n);
#endif
#endif
#ifdef SNAN_SSGI
    if (SharedData::ssgiSettings.ReplaceAmbient) ambient = 0;
#endif
#ifdef GRASS_LIGHTING
    if (grass)
    {
        const float canopy = GrassLighting::GetCanopyVisibility(p.vertexColor.a);
        const float clump = p.albedo.a < 0.4 ? GrassLighting::GetClumpLightVisibility(p.surface, SharedData::DirLightDirection.xyz) : 1;
        ambient *= canopy;
        sun *= canopy * clump;
    }
#endif
    float cosine = dot(n, SharedData::DirLightDirection.xyz);
    float direct = grass ? abs(cosine) : saturate(cosine);
    float3 radiance = albedo * (ambient + sun * direct) + NaniteEmission.Load(int3(position.xy, 0)).rgb;
#ifdef SNAN_PREEXPOSURE
    radiance = PreExposure::Encode(radiance);
#endif
    // The deferred composite adds aerial perspective. The later image pass
    // applies height fog to the synchronized scene depth, once.
    OpaqueSurface o = (OpaqueSurface)0;
    o.diffuse = float4(radiance, 1);
    const float3 previous = p.rel + offset - previousOffset;
    o.motion = float4(MotionBlur::GetSSMotionVector(float4(p.rel, 1), float4(previous, 1)), 0, 1);
    o.normal = float4(GBuffer::EncodeNormal(viewNormal), grass ? 0 : p.vertexColor.a, 1);
    o.albedo = float4(albedo, 1);
    o.masks = float4(0, 0, Color::RGBToYCoCg(ambient * albedo).x, 1);
    o.masks2 = float4(1 - vertexAO, 0, 0, 1);
    o.depth = clamp(p.clip.z / p.clip.w, MinDepth, MaxDepth);
    return o;
}
