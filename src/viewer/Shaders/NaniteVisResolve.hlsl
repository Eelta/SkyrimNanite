// Reuse the opaque vertex decoding, lighting and all MRT layouts verbatim.
// Only the interpolation and derivative source change.
#define NANITE_RESOLVE 1
#define NANITE_LIT_MAIN 1
#include "NaniteDraw.hlsl"

StructuredBuffer<uint> VisDepth   : register(t19);
StructuredBuffer<uint> VisPayload : register(t20);
ByteAddressBuffer PackedVis       : register(t21);

float2 ScreenPoint(float4 clip)
{
    return round((clip.xy / clip.w * float2(1,-1) + 1.f) * float2(ScreenWidth, ScreenHeight) * 128.f) / 256.f;
}

float Cross2(float2 a, float2 b)
{
    return a.x * b.y - a.y * b.x;
}

VSOut Interpolate(VSOut a, VSOut b, VSOut c, float3 weights)
{
    // Unnormalized edge areas scaled by 1/w. A helper sample outside
    // a thin triangle may extrapolate through infinity.
    float sum = dot(weights, float3(1,1,1));
    const float2 uv = weights.yz / (abs(sum) < 1e-20f ? 1e-20f : sum);
    VSOut o = a;
#define INTERPOLATE(field) o.field = a.field + (b.field - a.field) * uv.x + (c.field - a.field) * uv.y
    INTERPOLATE(worldPos);
    INTERPOLATE(normal);
    INTERPOLATE(albedo);
    INTERPOLATE(uv);
    INTERPOLATE(tangent);
    INTERPOLATE(canopy);
#undef INTERPOLATE
    return o;
}

PSOut VisResolvePS(float4 pos : SV_Position, out float depth : SV_Depth)
{
    const uint pixel = uint(pos.y) * uint(ScreenWidth) + uint(pos.x);
    uint2 vis;
    [branch] if (Param4) vis = PackedVis.Load2(pixel * 8u);
    else vis = uint2(VisPayload[pixel], VisDepth[pixel]);
    const uint id = vis.x;
    if (!id) discard;
    // Keep the load in a temporary. On the 4080 SUPER an FXC structured
    // load directly to oDepth returned unrelated bits. Valid D32 winners
    // are already in [0,1], so this clamp leaves their bits unchanged.
    depth = saturate(asfloat(vis.y));
    const uint2 key = SwSurvivors[(id - 1u) >> 8u];
    const SnanGpuCluster cluster = Clusters[key.y];
    const uint packed = Triangles[cluster.triangleOffset + ((id - 1u) & 255u)];
    const VSOut a = ResolveVertex(key, cluster, packed & 255u);
    const VSOut b = ResolveVertex(key, cluster, (packed >> 8u) & 255u);
    const VSOut c = ResolveVertex(key, cluster, (packed >> 16u) & 255u);
    const float2 p = ScreenPoint(a.position), q = ScreenPoint(b.position), r = ScreenPoint(c.position);
    const float3 iw = rcp(float3(a.position.w, b.position.w, c.position.w));
    const float3 w = float3(Cross2(r-q, pos.xy-q), Cross2(p-r, pos.xy-r), Cross2(q-p, pos.xy-p)) * iw;
    const bool front = (Cross2(q-p, r-p) < 0.f) == (Param0 != 0);
    // Evaluate the same primitive at the other lane of each fine quad
    // pair, even outside its coverage. SampleGrad takes forward differences.
    const float2 stepXY = 1.f - 2.f * float2(uint2(pos.xy) & 1u);
    const float3 wx = w + float3(q.y-r.y, r.y-p.y, p.y-q.y) * iw * stepXY.x;
    const float3 wy = w + float3(r.x-q.x, p.x-r.x, q.x-p.x) * iw * stepXY.y;
    VSOut v = Interpolate(a,b,c,w);
    v.position = pos;
#if NANITE_INSPECT
    v.position.z = depth;
#endif
    PSOut o = ShadeVisible(v, front, Interpolate(a,b,c,wx), Interpolate(a,b,c,wy), stepXY, uint3(key, (id - 1u) & 255u));
#if !NANITE_MATERIAL && !NANITE_INSPECT
    if (DebugMode == DEBUG_RASTER)
        o.color.rgb = float3(1.f, 0.42f, 0.035f) * (0.65f + 0.35f * saturate(dot(normalize(v.normal.xyz), SunDir)));
#endif
    return o;
}
