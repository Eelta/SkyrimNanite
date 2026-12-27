// The game's objects start to cast a shadow only once their cell is loaded, and its
// shadows end a few thousand units out. Fill the rest of its own shadow mask from the
// distant sun map, so its ground, objects and grass are lit as if those shadows existed.
cbuffer NativeSunCB : register(b0)
{
    row_major float4x4 NativeInvViewProj; // camera-relative
    float4 NativeViewport;                // origin, inverse size
    float4 NativeEye;                     // w = the game's shadow range
    float4 NativeFade;                    // strength near the horizon, blend from the previous sun map to this one
    float4 NativeSunRows[4];              // DistantSunCB. Slots 4 and 5 can read as zero under ENB.
    float4 LandScaleBias;                 // world XY -> heightfield UV
    float4 LandSun;                       // direction towards the sun
    float4 LandSunColor;
    row_major float3x4 LandAmbient;
    int2 LoadedOrigin;                    // cell of bit 0
    uint2 LoadedCells;                    // 8 x 8 completed cells, x first
    float4 NativeSunPrevious[4];
};
SamplerState LinearWrap : register(s0);
#define DISTANT_SUN_ROWS NativeSunRows
#define FrameSunPrevious NativeSunPrevious
#define FrameSunBlend NativeFade.y
#include "DistantSun.hlsli"
Texture2D<float> NativeDepth : register(t8);
Texture2D<float> LandHeight : register(t9);

float3 NativePosition(float2 pixel)
{
    const float2 uv = (pixel - NativeViewport.xy) * NativeViewport.zw;
    const float4 h = mul(float4(uv.x * 2.0f - 1.0f, 1.0f - uv.y * 2.0f, NativeDepth.Load(int3(pixel, 0)), 1.0f), NativeInvViewProj);
    return h.xyz / h.w;
}

// 1 where nothing in the map blocks the sun. The far fade matches DistantSunLight.
float NativeSunLight(float3 rel, float2 slope, float weight)
{
    weight *= NativeFade.x * (1.0f - smoothstep(17408.0f, 22528.0f, length(rel)));
    if (!(weight > 0.0f))
        discard;
    const float3 world = rel + NativeEye.xyz;
    const float3 p = SunClip(world);
    if (max(abs(p.x), abs(p.y)) > 0.985f || p.z <= 0.0f || p.z >= 1.0f)
        discard;
    return lerp(1.0f, DistantSunMaps(p, slope, world), weight);
}

float4 PSNativeSun(float4 pos : SV_Position) : SV_Target0
{
    const float3 rel = NativePosition(pos.xy);
    // The game's finer shadows take over up close. A block it has just loaded is about 5500 units
    // away and casts nothing for the first second.
    return NativeSunLight(rel, SunSlope(ddx(rel), ddy(rel)), smoothstep(0.5f, 0.65f, length(rel) / NativeEye.w)).xxxx;
}

// Coarse ground, including an attaching row, ignores the mask. Its red channel
// already contains PSNativeSun's minimum and cannot tell us who received it.
// Correct the finished colour only until the detailed terrain takes over.
float4 PSCoarseGround(float4 pos : SV_Position) : SV_Target0
{
    const float3 rel = NativePosition(pos.xy);
    const float2 slope = SunSlope(ddx(rel), ddy(rel));
    const float3 world = rel + NativeEye.xyz;
    const int2 cell = (int2)floor(world.xy / 4096.0f) - LoadedOrigin;
    [branch] if (all(cell >= 0) && all(cell < 8))
    {
        const uint bit = cell.x + cell.y * 8;
        if (LoadedCells[bit >> 5] & (1u << (bit & 31u)))
            discard;
    }
    // Only the ground itself. Models take the mask already.
    uint2 size;
    LandHeight.GetDimensions(size.x, size.y);
    const float2 texel = (world.xy * LandScaleBias.xy + LandScaleBias.zw) * size - 0.5f;
    const int2 at = (int2)floor(texel);
    if (any(at < 0) || any(at + 1 >= (int2)size))
        discard;
    const float2 f = texel - at;
    const float4 h = float4(LandHeight.Load(int3(at, 0)), LandHeight.Load(int3(at + int2(1, 0), 0)),
                            LandHeight.Load(int3(at + int2(0, 1), 0)), LandHeight.Load(int3(at + 1, 0))) * 131070.0f - 65536.0f;
    const float2 spacing = 1.0f / (LandScaleBias.xy * size);
    const float3 n = normalize(float3(-lerp(h.y - h.x, h.w - h.z, f.y) / spacing.x,
                                      -lerp(h.z - h.x, h.w - h.y, f.x) / spacing.y, 1.0f));
    const float off = abs(world.z - lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y)) * n.z;
    const float light = NativeSunLight(rel, slope, 1.0f - smoothstep(40.0f, 96.0f, off));
    const float3 sky = max(mul(LandAmbient, float4(n, 1.0f)), 0.001f);
    const float3 sun = LandSunColor.rgb * saturate(dot(n, LandSun.xyz));
    return float4((sky + sun * light) / (sky + sun), 1.0f);
}
