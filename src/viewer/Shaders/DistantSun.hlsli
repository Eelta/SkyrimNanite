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
// SunScale: radius scale across, which of the two maps, radius scale in depth, texture dimension.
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
Texture2DArray<float> DistantSunDepth : register(t7);

float FilterDistantSun(float3 p)
{
    // Four comparisons, then bilinear filtering. Compare before interpolating
    // to avoid widening a tree silhouette across a depth discontinuity.
    const float2 pixel = (p.xy * float2(0.5f, -0.5f) + 0.5f) * SunScale.w - 0.5f;
    const int4 at = int4(int2(pixel), SunScale.y, 0);
    const float4 depth = float4(
        DistantSunDepth.Load(at),
        DistantSunDepth.Load(at + int4(1, 0, 0, 0)),
        DistantSunDepth.Load(at + int4(0, 1, 0, 0)),
        DistantSunDepth.Load(at + int4(1, 1, 0, 0)));
    // Half a shadow texel in world units, plus the raster slope bias.
    const float4 lit = step(p.z - SunScale.z / (SunScale.w * SunScale.x), depth);
    const float2 w = frac(pixel);
    return lerp(lerp(lit.x, lit.y, w.x), lerp(lit.z, lit.w, w.x), w.y);
}

#ifndef DISTANT_SUN_FILTER_ONLY
// A tent six texels wide, for what is seen directly. One texel is 24 units and much more on the ground under a
// low sun, so the narrow filter above leaves visible steps along every slanted edge. Nine gathers.
// slope: see SunSlope.
float SoftDistantSun(float3 p, float2 slope, float4 scale)
{
    const float2 pixel = (p.xy * float2(0.5f, -0.5f) + 0.5f) * scale.w - 0.5f;
    const float2 base = floor(pixel);
    const float2 f = pixel - base;
    // Texels -2, 0, 2 and then -1, 1, 3 along each axis.
    const float3 evenX = float3(1.0f - f.x, 3.0f - f.x, 1.0f + f.x), oddX = float3(2.0f - f.x, 2.0f + f.x, f.x);
    const float3 evenY = float3(1.0f - f.y, 3.0f - f.y, 1.0f + f.y), oddY = float3(2.0f - f.y, 2.0f + f.y, f.y);
    const float halfTexel = scale.z / (scale.w * scale.x); // in world units, as above
    const float z = p.z - halfTexel;
    // Where the surface itself rises towards the light, follow it. The slope bias of the raster state covers little
    // more than the narrow filter. Up to 8 texels, for edges where the slope means nothing.
    const float steep = abs(slope.x) + abs(slope.y), limit = 16.0f * halfTexel;
    // Most places are clear of any edge. See PSSunRange.
    const int4 block = int4((int2)base >> 2, scale.y, 1);
    const float nearest = DistantSunDepth.Load(block), farthest = DistantSunDepth.Load(block + int4(scale.w * 0.25f, 0, 0, 0));
    float light = z <= nearest ? 81.0f : 0.0f;
    [branch] if (z > nearest && z - min(3.0f * steep, limit) <= farthest)
    {
        [unroll] for (uint y = 0u; y < 3u; ++y)
            [unroll] for (uint x = 0u; x < 3u; ++x)
            {
                const float2 corner = base + float2(x, y) * 2.0f - 1.0f; // where the four texels meet
                const float4 depth = DistantSunDepth.GatherRed(LinearWrap, float3(corner / scale.w, scale.y));
                const float rise = dot(slope, corner - 0.5f - pixel) - 0.5f * steep; // of the nearest of the four
                light += dot(step(z + clamp(rise, -limit, 0.0f), depth),
                             float4(evenX[x] * oddY[y], oddX[x] * oddY[y], oddX[x] * evenY[y], evenX[x] * evenY[y]));
            }
    }
    return light / 81.0f;
}

// How much the depth of a surface in the map changes from one texel to the next, from the derivatives of its
// position. Take those outside of any branch.
float2 SunSlope(float3 dx, float3 dy)
{
    const float2 texels = float2(0.5f, -0.5f) * SunScale.w;
    const float3 a = float3(float2(dot(SunRight.xyz, dx), dot(SunUp.xyz, dx)) * texels, dot(SunDepth.xyz, dx));
    const float3 b = float3(float2(dot(SunRight.xyz, dy), dot(SunUp.xyz, dy)) * texels, dot(SunDepth.xyz, dy));
    const float det = a.x * b.y - a.y * b.x;
    return abs(det) > 1e-9f ? float2(a.z * b.y - b.z * a.y, b.z * a.x - a.z * b.x) / det : 0.0f;
}

// Goes from the map before the last turn of the sun to the current one. p is the place in the current map.
// The slope is nearly the same in both, they are a tenth of a degree apart.
float DistantSunMaps(float3 p, float2 slope, float3 world)
{
    float light = SoftDistantSun(p, slope, SunScale);
    [branch] if (FrameSunBlend < 1.0f)
    {
        const float4 h = float4(world, 1.0f);
        const float3 q = float3(dot(FrameSunPrevious[0], h), dot(FrameSunPrevious[1], h), dot(FrameSunPrevious[2], h));
        [branch] if (max(abs(q.x), abs(q.y)) < 0.99f && q.z > 0.0f && q.z < 1.0f)
            light = lerp(SoftDistantSun(q, slope, FrameSunPrevious[3]), light, FrameSunBlend);
    }
    return light;
}

#ifndef DISTANT_SUN_ROWS
float DistantSunLight(float3 world)
{
    float visibility = 1.0f;
    const float2 slope = SunSlope(ddx(world), ddy(world));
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
            visibility = lerp(1.0f, DistantSunMaps(p, slope, world), weight);
    }
    return visibility;
}
#endif
#endif
#endif
#endif
