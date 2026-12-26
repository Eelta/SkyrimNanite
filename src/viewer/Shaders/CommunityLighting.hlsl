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
    const float3 n = p.shading;
#ifdef SNAN_EYE_ARRAY
    const float3 offset = FrameBuffer::CameraPosAdjust[0].xyz;
    const float3 previousOffset = FrameBuffer::CameraPreviousPosAdjust[0].xyz;
    const float3 viewNormal = mul((float3x3)FrameBuffer::CameraView[0], n);
#else
    const float3 offset = FrameBuffer::CameraPosAdjust.xyz;
    const float3 previousOffset = FrameBuffer::CameraPreviousPosAdjust.xyz;
    const float3 viewNormal = mul((float3x3)FrameBuffer::CameraView, n);
#endif
#ifdef SNAN_COLOR_MANAGEMENT
    float3 albedo = Color::Albedo(ColorManagement::DiffuseToWorking(p.albedo.rgb));
    float3 tint = ColorManagement::SRGBToWorking(p.vertexColor.rgb);
    float normalization = Color::BRDFScale;
#else
    float3 albedo = Color::Diffuse(p.albedo.rgb);
    float3 tint = p.vertexColor.rgb;
    float normalization = Color::VanillaNormalization();
#endif
    if (grass && (abs(p.albedo.a - 0.5) > 0.1 || SharedData::grassLightingSettings.OverrideComplexGrassSettings))
        albedo *= SharedData::grassLightingSettings.BasicGrassBrightness;
    albedo *= tint;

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
    o.masks2 = float4(1 - max(tint.r, max(tint.g, tint.b)), 0, 0, 1);
    o.depth = clamp(p.clip.z / p.clip.w, MinDepth, MaxDepth);
    return o;
}
