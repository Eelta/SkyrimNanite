#ifndef SNAN_DISTANT_SUN_HLSLI
#define SNAN_DISTANT_SUN_HLSLI

// Constant world-space projection until the light turns or the snapped
// footprint moves. No dependence on the main view, camera jitter or history.
#ifdef DISTANT_SUN_CASTER
cbuffer DistantSunCB : register(b4)
{
    float4 SunRight;
    float4 SunUp;
    float4 SunDepth;
    float4 SunScale;
    uint SunAllCast; // the game's own copies too, whoever draws them now
    float SunSolidError; // world units the drawn copy may be off
    float SunLeafError;
};
#else
#ifdef DISTANT_SUN_ROWS // the pass has them in its own constants
#define FrameSun DISTANT_SUN_ROWS
#endif
#define SunRight FrameSun[0]
#define SunUp FrameSun[1]
#define SunDepth FrameSun[2]
#define SunScale FrameSun[3]
#endif

float3 SunClip(float3 world)
{
    const float4 p = float4(world, 1.0f);
    return float3(dot(SunRight, p), dot(SunUp, p), dot(SunDepth, p));
}

#ifndef DISTANT_SUN_CASTER
Texture2D<float> DistantSunDepth : register(t7);

float FilterDistantSun(float3 p)
{
    // Four comparisons, then bilinear filtering. Compare before interpolating
    // to avoid widening a tree silhouette across a depth discontinuity.
    const float2 pixel = (p.xy * float2(0.5f, -0.5f) + 0.5f) * SunScale.w - 0.5f;
    const int3 at = int3(int2(pixel), 0);
    const float4 depth = float4(
        DistantSunDepth.Load(at),
        DistantSunDepth.Load(at + int3(1, 0, 0)),
        DistantSunDepth.Load(at + int3(0, 1, 0)),
        DistantSunDepth.Load(at + int3(1, 1, 0)));
    // Half a shadow texel in world units, plus the raster slope bias.
    const float4 lit = step(p.z - SunScale.z / (SunScale.w * SunScale.x), depth);
    const float2 w = frac(pixel);
    return lerp(lerp(lit.x, lit.y, w.x), lerp(lit.z, lit.w, w.x), w.y);
}

#ifndef DISTANT_SUN_FILTER_ONLY
float DistantSunLight(float3 world)
{
    float visibility = 1.0f;
    [branch] if (HasDistantSun)
    {
        const float3 p = SunClip(world);
        const float edge = max(abs(p.x), abs(p.y));
        // Fade in camera space, independent of the snapped origin. The 2048
        // unit guard covers 64 texels of drift and the filter footprint.
        // Use 3D distance so steep slopes stay inside the light footprint.
        const float weight = (1.0f - smoothstep(17408.0f, 22528.0f, length(world - CameraPos)))
                           * smoothstep(0.04f, 0.10f, SunDir.z);
        [branch] if (weight > 0.0f && edge < 0.99f && p.z > 0.0f && p.z < 1.0f)
            visibility = lerp(1.0f, FilterDistantSun(p), weight);
    }
    return visibility;
}
#endif
#endif
#endif
