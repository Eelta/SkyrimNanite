// Surface detail in the private reverse-Z MRT. No writing to the game's
// native landscape or terrain LOD depth before the common composite.
#include "NaniteCommon.hlsli"
#include "NaniteDiffuse.hlsli"

struct LandVertex
{
    float3 world : POSITION;
    float4 normal : NORMAL;
    float4 color : COLOR;
    float4 weights0 : TEXCOORD0;
    float4 weights1 : TEXCOORD1;
    uint4 ids0 : TEXCOORD2;
    uint4 ids1 : TEXCOORD3;
};
struct Surface
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float3 color : TEXCOORD2;
    float4 weights0 : TEXCOORD3;
    float4 weights1 : TEXCOORD4;
    nointerpolation uint4 ids0 : TEXCOORD5;
    nointerpolation uint4 ids1 : TEXCOORD6;
};
Surface VSLand(LandVertex v)
{
    Surface o;
    o.position = mul(float4(v.world, 1.0f), ViewProj);
    o.world = v.world;
    o.normal = v.normal.xyz;
    o.color = v.color.xyz;
    o.weights0 = v.weights0;
    o.weights1 = v.weights1;
    o.ids0 = v.ids0;
    o.ids1 = v.ids1;
    return o;
}

float3 Layers(float2 uv, float2 dx, float2 dy, uint4 slices, float4 weights)
{
    float3 rgb = 0;
    [unroll]
    for (uint i = 0; i < 4; ++i)
    {
        // Slice zero is reserved. Since a palette is constant within a
        // quadrant this also skips all reads of absent painted layers.
        [branch]
        if (slices[i] && weights[i] > 0)
            rgb += DiffuseAtlas.SampleGrad(LinearWrap, float3(uv, slices[i]), dx, dy).rgb * weights[i];
    }
    return rgb;
}

struct LandOut
{
    float4 color : SV_Target0;
    float4 normal : SV_Target1;
};
LandOut PSLand(Surface v, uint primitive : SV_PrimitiveID)
{
    const float2 uv = v.world.xy * float2(1.0f / 512.0f, -1.0f / 512.0f);
    const float2 dx = ddx(uv), dy = ddy(uv);
    const float3 geom = cross(ddy(v.world), ddx(v.world));
#ifndef STANDALONE_LAND
    const float weight = NearLandWeight(v.world);
    // Anchor the last half-cell transition in world space. The original
    // BTR fills uncovered samples, including any gaps in the LAND cache.
    uint2 tile = asuint(int2(floor(v.world.xy * (1.0f / 16.0f))));
    uint rank = (tile.x * 0x9e3779b9u) ^ (tile.y * 0x85ebca6bu);
    rank = (rank ^ (rank >> 16)) * 0x7feb352du;
    clip(weight - (float(rank & 65535u) + 0.5f) / 65536.0f);

#endif
    const float3 texel = Layers(uv, dx, dy, v.ids0, v.weights0) + Layers(uv, dx, dy, v.ids1, v.weights1);
    const float3 albedo = v.color * texel / max(0.0001f, dot(v.weights0 + v.weights1, 1.0f.xxxx));
    // Fall back to the geometric normal if a mod omitted VNML.
    float3 n = dot(v.normal, v.normal) > 1e-5f ? v.normal : (geom.z < 0.0f ? -geom : geom);
    n = dot(n, n) > 1e-7f ? normalize(n) : float3(0, 0, 1);
    const float sun = saturate(dot(n, SunDir)) * TerrainLight(v.world);
    float3 color = albedo * (SunColor * sun + EvaluateAmbient(n, n.z * 0.5f + 0.5f) * AmbientStrength);
    const float distance = length(v.world - CameraPos);
    if (FogMode == FOG_MODE_SKYRIM)
    {
        const float t = saturate((distance - FogNear) / max(FogFar - FogNear, 1e-3f));
        const float f = min(pow(abs(t), max(FogPower, 1e-3f)), FogClamp);
        color = lerp(color, lerp(FogColor, FogFarColor, f), f);
    }
    else color = lerp(color, FogColor, saturate(1.0f - exp(-distance * FogDensity)));
#ifdef STANDALONE_LAND
    // Each indexed LAND quadrant emits 512 consecutive primitives. Use
    // its world coordinates so frustum compaction cannot change the hash.
    const uint2 tileId = asuint(int2(floor(v.world.xy / 2048.f)));
    if (DebugMode == DEBUG_TRIANGLES)
        color = TriangleColor(uint3(tileId, primitive % 512u), dot(n, SunDir));
    else if (DebugMode == DEBUG_CLUSTER_ID)
        color = HashColor(tileId.y * 2654435761u + tileId.x) * (0.55f + 0.45f * sun);
    else if (DebugMode == DEBUG_RASTER)
        color = float3(0.06f, 0.32f, 0.82f) * (0.65f + 0.35f * saturate(dot(n, SunDir)));
#endif
    LandOut o;
    o.color = float4(color, 1.0f);
    o.normal = float4(n * 0.5f + 0.5f, 1.0f);
    return o;
}
