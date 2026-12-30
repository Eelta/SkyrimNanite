// 8 x 8 cells per patch, with four implicit full-resolution children of
// each level-1 patch. Coordinates are unsigned LAND samples biased by 4096.
#include "NaniteCommon.hlsli"

cbuffer TerrainCut : register(b2)
{
    float2 GridCenter;
    float2 GridFocus;
    uint NodeCount;
    uint FlatAudit;
    float2 AuditScale;
    float2 AuditCenter;
    uint NoiseAndFlags;
    float NoiseMean;
    float4 Splits[2];
};
// The material normal fade still follows the first geometric split.
static const float FirstSplit = Splits[0].x;

uint2 Origin(uint xy) { return uint2(xy & 65535u, xy >> 16); }
float2 World(uint2 xy) { return float2(int2(xy) - 4096) * 128.0f; }

// The parent's three-bit ratings run from bit 13 through bit 27 in
// interior, west, east, south, north order. The node follows in 28..30.
static const uint ParentShift = 13;
static const uint RatingShift = 28;
static const uint GridEnabled = 0x20000000u;
static const float GridRadius = 2.5f * 4096.f;

float SplitRadius(uint rating)
{
    return Splits[rating >> 2u][rating & 3u];
}

float DistanceBand(float2 center, float halfWidth, float radius)
{
    float2 d = max(abs(center - CameraPos.xy) - halfWidth, 0.0f);
    float band = length(d) / radius;
    if (NoiseAndFlags & GridEnabled)
    {
        // The loaded grid can advance after the eye passes the next cell
        // center. Follow it through another 767 units. Use square distance
        // so even a diagonal clamp leaves the outermost full-resolution
        // row unmorphed: 4863 + 768 + 128 < 0.75 * 8192.
        // 10240 - 768 + 4863 + 8192 * 1.00001 < 5.5 cells. The finest
        // cut therefore fits the same 11x11 window, even on teleport.
        float2 grid = max(abs(center - GridFocus) - (halfWidth + GridRadius - 768.f), 0.0f);
        band = min(band, max(grid.x, grid.y) / 8192.0f);
    }
    return band;
}

#ifdef TERRAIN_CULL
StructuredBuffer<uint3> Nodes : register(t0);
Texture2D<float> Pyramid : register(t1);
StructuredBuffer<uint4> ChildHeights : register(t2);
// The vertex shader consumes just the origin and morph flags. Deferred
// patches retain their heights for the second Hi-Z test.
RWStructuredBuffer<uint2> Visible : register(u0);
RWStructuredBuffer<uint3> Deferred : register(u1);
// Two DrawIndexedInstancedIndirect commands, then queue length and
// DispatchIndirect. Only the resident fine pages can emit level 0.
RWByteAddressBuffer Commands : register(u2);

void Bounds(uint3 patch, out float3 center, out float3 extent)
{
    float halfWidth = float(512u << (patch.y & 255u));
    float2 range = float2(Origin(patch.z)) - 32768.0f;
    center = float3(World(Origin(patch.x)) + halfWidth, range.x + range.y);
    extent = float3(halfWidth.xx, range.y - range.x) + 1.0f;
}
// A miss in the previous view can send a patch to the second pass.
// Only a valid occlusion test in the current view may drop it.
bool SkipTerrainPass(float3 center, float3 extent, row_major float4x4 vp, bool deferUncovered)
{
    // Project all eight corners and expand the rectangle by one pixel.
    // Compare the nearest reverse Z against the farthest covered sample
    // in every touched pyramid texel.
    float4 base = mul(float4(center - extent, 1), vp);
    float4 dx = vp[0] * (extent.x * 2), dy = vp[1] * (extent.y * 2), dz = vp[2] * (extent.z * 2);
    // Accumulate in NDC. A box crossing the eye or near plane has no
    // usable rectangle. The denominator clamp only affects boxes
    // that bypass the pyramid query.
    // Start outside both sides of the viewport so a box completely
    // past an edge cannot collapse to the last texel.
    float2 lower = 2.0f;
    float4 upper = float4(-2.0f, -2.0f, 0.0f, -1.0f);
    [unroll] for (uint i = 0; i < 8; ++i)
    {
        float4 p = base + ((i & 1u) ? dx : 0) + ((i & 2u) ? dy : 0) + ((i & 4u) ? dz : 0);
        float clipDistance = max(1e-6f, p.z) - p.w;
        float3 ndc = p.xyz / max(p.w, 1e-6f);
        lower = min(lower, ndc.xy);
        upper = max(upper, float4(ndc, clipDistance));
    }
    if (upper.w >= 0.0f || any(lower > 1) || any(upper.xy < -1)) return deferUncovered;
    float2 lo = float2(lower.x, -upper.y) * 0.5f + 0.5f;
    float2 hi = float2(upper.x, -lower.y) * 0.5f + 0.5f;
    float closest = upper.z;
    float2 size = float2(ScreenWidth, ScreenHeight);
    uint2 first = uint2(clamp(floor(lo * size) - 1, 0, size - 1));
    uint2 last = uint2(clamp(ceil(hi * size) + 1, 0, size - 1));
    // VirtualTerrainPass::Draw rejects forward depth before either dispatch.
    return HiddenByHiZ(Pyramid, first, last, closest + 2e-7f, true);
}

void Emit(uint3 patch)
{
    uint index;
    [branch] if (FlatAudit)
    {
        // Flat audits never defer. Use the idle queue for full cut
        // readback, at the same indices as the actual draw.
        Commands.InterlockedAdd(4, 1u, index);
        Visible[index] = patch.xy;
        Deferred[index] = patch;
        return;
    }
    float3 c, e;
    Bounds(patch, c, e);
    float clearance = 1.0f;
    [unroll] for (uint p = 0; p < 6; ++p)
    {
        float4 plane = FrustumPlanes[p];
        clearance = min(clearance, dot(plane.xyz, c) + plane.w + dot(abs(plane.xyz), e));
    }
    if (clearance < 0) return;
    bool defer = false;
    [branch] if (PrevHiZValid)
    {
        // Keep fine patches in the first pass to seed the new pyramid.
        const bool deferUncovered = (patch.y & 255u) >= 2u;
        defer = SkipTerrainPass(c, e, PrevViewProj, deferUncovered);
    }
    if (defer)
    {
        Commands.InterlockedAdd(40, 1u, index);
        Deferred[index] = patch;
        if ((index & 63u) == 0u) Commands.InterlockedAdd(44, 1u);
        return;
    }
    Commands.InterlockedAdd(4, 1u, index);
    Visible[index] = patch.xy;
}

// Select by the packed three-bit ratings. An older shader with
// incompatible node or constant layouts must fail before takeover.
[numthreads(64, 1, 1)]
void SelectTerrainGrades(uint id : SV_DispatchThreadID)
{
    if (id >= NodeCount) return;
    uint3 patch = Nodes[id];
    // Each axis starts on a 16-sample boundary below sample 8192.
    // Save the four child edges, then restore the raw lattice address.
    uint sides = patch.x;
    patch.x &= 0x1ff01ff0u;
    uint2 origin = Origin(patch.x);
    uint level = patch.y & 255u;
    uint rating = patch.y >> RatingShift;
    uint width = 8u << level;
    float halfWidth = float(width * 64u);
    float2 center = World(origin) + halfWidth;
    if ((NoiseAndFlags & GridEnabled) && all(abs(center - GridCenter) + halfWidth <= GridRadius)) return;
    float threshold = float(1u << (level - 1u));
    if (patch.y & 256u)
    {
        uint2 parent = origin & ~(width * 2u - 1u);
        float radius = SplitRadius((patch.y >> ParentShift) & 7u);
        if (DistanceBand(World(parent) + 2 * halfWidth, 2 * halfWidth, radius) >= threshold * 2.00002f) return;
    }
    bool refine = DistanceBand(center, halfWidth, SplitRadius(rating)) < threshold * 1.00001f;
    uint4 heights = patch.zzzz;
    [branch] if (refine)
    {
        if (level != 1u) return;
        // All level-1 nodes appear first in the validated hierarchy.
        heights = ChildHeights[id];
        // All four leaves use the same parent decisions. East and
        // south occupy consecutive fields in the packed origin.
        patch.y = 256u | (rating << ParentShift) | ((sides & 7u) << 16) |
                  ((sides & 0x7e000u) << 6) | ((sides >> 29) << 25);
    }
    // The unsplit patch uses q = 0 and keeps its original origin.
    [loop] for (uint q = 0; q < (refine ? 4u : 1u); ++q)
    {
        Emit(uint3(patch.x + ((q & 1u) * 8u) + ((q >> 1) << 19), patch.y, heights.x));
        heights = heights.yzwx;
    }
}

[numthreads(64, 1, 1)]
void RescueTerrain(uint id : SV_DispatchThreadID)
{
    if (id >= Commands.Load(40)) return;
    uint3 patch = Deferred[id];
    float3 c, e;
    Bounds(patch, c, e);
    if (!SkipTerrainPass(c, e, ViewProj, false))
    {
        uint index;
        Commands.InterlockedAdd(24, 1u, index);
        Visible[index] = patch.xy;
    }
}
#else
#include "NaniteDiffuse.hlsli"
StructuredBuffer<uint2> Draws : register(t0);
StructuredBuffer<uint> Cells : register(t1);
#ifdef TERRAIN_PALETTE_BASE
ByteAddressBuffer Coarse : register(t2);
#else
StructuredBuffer<uint2> Coarse : register(t2);
#endif
StructuredBuffer<uint> Slots : register(t3);
#ifdef TERRAIN_FINE_COLORS
StructuredBuffer<uint3> Fine : register(t4);
#else
StructuredBuffer<uint2> Fine : register(t4);
#endif

#ifdef TERRAIN_NORMAL_XY
// Read the original signed bytes through the integer view of TerrainXY.
// A distinct entry point keeps a stale shader from treating the color
// index as a banked normal and tint.
Texture2D<int2> NormalXY : register(t6);
#define VSTerrain VSTerrainXY
#endif
struct Surface
{
    float4 position : SV_Position;
    float3 world : TEXCOORD0;
    float3 normal : TEXCOORD1;
    float3 tint : TEXCOORD2;
    nointerpolation uint2 patch : TEXCOORD3;
};

uint PageAt(uint2 pos, uint2 limit, out uint2 local)
{
    // At the high edge of a patch take the duplicate in the last
    // covered cell. The exterior cell can be a hole in the source.
    uint2 cell = min(pos, limit) >> 5;
    local = pos - cell * 32u;
    return Cells[cell.y * 256u + cell.x];
}

// Include the high edge of the final CELL even at a hole. Only the
// sparse layout needs a page lookup to read a coarser parent.
#ifdef TERRAIN_ROW_PITCH
static const uint CoarsePitch = TERRAIN_ROW_PITCH;
static const uint2 FirstCell = uint2(TERRAIN_FIRST_CELL & 255u, TERRAIN_FIRST_CELL >> 8);
#else
static const uint CoarsePitch = 17u;
#endif

uint CoarseAddress(uint page, uint2 local, uint2 lattice)
{
#ifdef TERRAIN_ROW_PITCH
    return lattice.y * CoarsePitch + lattice.x - (FirstCell.y * CoarsePitch + FirstCell.x) * 16u;
#else
    return page * 289u + local.y * CoarsePitch + local.x;
#endif
}

struct LandVertex
{
    uint height;
    uint color; // Signed normal Z and the original VCLR bytes.
    int2 xy;
};
LandVertex Expand(uint2 s)
{
    LandVertex v;
    v.height = s.x & 65535u;
    v.color = s.y;
    v.xy = int2(int(s.x << 8) >> 24, int(s.x) >> 24);
    return v;
}

LandVertex EvenSample(uint page, uint2 local, uint2 pos)
{
    uint address = CoarseAddress(page, local >> 1, pos >> 1);
#ifdef TERRAIN_PALETTE_BASE
    uint word = Coarse.Load(address * 4u);
#ifdef TERRAIN_NORMAL_XY
    LandVertex v;
    v.xy = NormalXY.Load(int3((pos >> 1) - FirstCell * 16u, 0));
    v.height = (word >> 16) & 0xfffcu;
    uint index = word & 0x3ffffu;
    v.color = Coarse.Load(TERRAIN_PALETTE_BASE * 8u + index * 4u);
    return v;
#else
    uint2 s = Coarse.Load2((TERRAIN_PALETTE_BASE + (word & 0x7ffffu)) * 8u);
    s.x |= (word >> 16) & 0xfffcu;
    return Expand(s);
#endif
#else
    return Expand(Coarse[address]);
#endif
}

LandVertex OddSample(uint page, uint2 local)
{
    // Each pair of rows stores 16 odd columns then all 33 columns.
    // The last row has just 16 entries. Even corners live in Coarse.
    uint index = (local.y >> 1) * 49u + ((local.y & 1u) ? 16u + local.x : (local.x >> 1));
    uint slot = Slots[page] & 65535u;
#ifdef TERRAIN_FINE_COLORS
    // High address bits share the two spare height bits. The color
    // word is normal Z followed by the three original VCLR bytes.
    uint3 words = Fine[slot * 400u + (index >> 1)];
    uint geom = (index & 1u) ? words.z : words.x;
    uint color = ((words.y >> ((index & 1u) * 16u)) & 65535u) | ((geom & 3u) << 16);
    return Expand(uint2(geom & ~3u, Cells[color]));
#else
    return Expand(Fine[slot * 800u + index]);
#endif
}

LandVertex JoinSample(uint2 pos, uint2 limit)
{
    uint2 local;
    uint page = PageAt(pos, limit, local);
    LandVertex result;
    [branch] if ((local.x | local.y) & 1u)
        result = OddSample(page, local);
    else
        result = EvenSample(page, local, pos);
    return result;
}
float3 Normal(LandVertex s)
{
    return float3(s.xy, int(s.color << 24) >> 24) / 127.0f;
}
float3 Tint(LandVertex s)
{
    return float3((s.color >> 8) & 255u, (s.color >> 16) & 255u, s.color >> 24) / 255.0f;
}
// In 96ths of the split, accelerate over [85,88], move at constant
// speed over [88,93], then brake over [93,96]. The third ramp counts
// down. The areas under the velocity curve are 3/16, 10/16 and 3/16.
float MorphWeight(float band)
{
    float3 u = saturate(band * float3(96.0f / 3, 96.0f / 5, -32) +
                        float3(-85.0f / 3, -88.0f / 5, 32));
    return dot(float3(u.x * u.x, u.y, 1.0f - u.z * u.z), float3(3, 10, 3) / 16.0f);
}

Surface VSTerrain(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    uint2 patch = Draws[instance];
    uint level = patch.y & 255u;
    uint2 origin = Origin(patch.x);
    uint2 limit = origin + (8u << level) - 1u;
    uint2 local = uint2(vertex % 9u, vertex / 9u);
    uint2 pos = origin + (local << level);
    uint2 parent = pos - ((local & 1u) << level);
    bool collapse = (patch.y & 256u) || (local.x == 0u && (patch.y & 512u)) ||
        (local.x == 8u && (patch.y & 1024u)) || (local.y == 0u && (patch.y & 2048u)) ||
        (local.y == 8u && (patch.y & 4096u));
    // A parent covers 16 child quads. Internal child boundaries take
    // the interior rating. Both coordinates are even at a parent corner.
    uint2 within = ((origin >> level) & 8u) + local;
    uint shift = within.x == 0 ? 3u : within.x == 16 ? 6u :
                 within.y == 0 ? 9u : within.y == 16 ? 12u : 0u;
    float radius = SplitRadius((patch.y >> (ParentShift + shift)) & 7u);
    float t = collapse ? MorphWeight(DistanceBand(World(pos), 0, radius) / float(1u << level)) : 0;
    uint2 xy;
    uint page = PageAt(pos, limit, xy);
    // Choose the actual vertex first. Only a moving odd vertex needs
    // a second sample, which is always on the even lattice.
    bool odd = ((local.x | local.y) & 1u) != 0;
    bool fine = odd && level == 0u;
    LandVertex a;
    [branch] if (fine)
        a = OddSample(page, xy);
    else
        a = EvenSample(page, xy, pos);
    Surface o;
    o.world = float3(World(pos), float(a.height) * 2 - 65536);
    o.normal = Normal(a);
    o.tint = Tint(a);
    [branch] if (odd && t > 0.0f)
    {
        uint2 coarse;
        uint other = PageAt(parent, limit, coarse);
        LandVertex b = EvenSample(other, coarse, parent);
        float3 last = float3(World(parent), float(b.height) * 2 - 65536);
        o.world = lerp(o.world, last, t);
        o.normal = lerp(o.normal, Normal(b), t);
        o.tint = lerp(o.tint, Tint(b), t);
    }
    o.patch = patch.xy;
    o.position = mul(float4(o.world, 1), ViewProj);
    if (FlatAudit) o.position = float4((o.world.xy - AuditCenter) * AuditScale, 0.5f, 1);
    return o;
}

// A CELL can retain a different height from the shared LAND winner.
// Cover exactly the two source segments at their original XY positions.
// There is no outward extension, depth bias or uniform skirt.
StructuredBuffer<uint4> Joins : register(t5);
// Use the two complete sides of the segment for rasterization. An
// intersection vertex rounds independently of both unbroken edges and
// can leave a one-pixel hole on either side of a change of sign.
int2 JoinPoint(float4 p)
{
    // The overhead audit and screen-space join projection share these
    // constants. Here they hold signed viewport scales and its center.
    precise float invW = 1.f / p.w;
    precise float2 ndc = p.xy * invW;
    precise float2 offset = ndc * AuditScale;
    precise float2 pixel = offset + AuditCenter;
    return int2(round(clamp(pixel, -32768.f, 32768.f) * 256.f));
}

// Clip the native line before snapping. An endpoint outside the viewport
// may move by a subpixel when clipped, even far from the screen border.
bool ClipJoinLine(inout float4 p, inout float4 q)
{
    float4 a = p.w + float4(p.xy, -p.xy);
    float4 b = q.w + float4(q.xy, -q.xy);
    float2 az = float2(p.z, p.w - p.z);
    float2 bz = float2(q.z, q.w - q.z);
    if (any(max(a, b) < 0) || any(max(az, bz) < 0)) return false;
    if (any(min(a, b) < 0) || any(min(az, bz) < 0))
    {
        float4 t = max(-a, 0) / max(b - a, 1e-20f);
        float4 u = max(-b, 0) / max(a - b, 1e-20f);
        float2 tz = max(-az, 0) / max(bz - az, 1e-20f);
        float2 uz = max(-bz, 0) / max(az - bz, 1e-20f);
        float first = max(max(t.x, t.y), max(t.z, t.w));
        float last = max(max(u.x, u.y), max(u.z, u.w));
        first = max(first, max(tz.x, tz.y));
        last = max(last, max(uz.x, uz.y));
        if (first + last >= 1.f) return false;
        float4 origin = p;
        p = lerp(p, q, first);
        q = lerp(q, origin, last);
    }
    return min(p.w, q.w) > 0;
}

// Orient a projected edge to keep the side containing the corresponding
// endpoint of the other profile. Only the two join pixel shaders use it.
int4 ProjectedJoinEdge(float2 start, float2 finish, float2 local, float2 sharedZ, bool second)
{
    float4 p = mul(float4(start, local.x, 1), ViewProj);
    float4 q = mul(float4(finish, local.y, 1), ViewProj);
    if (!ClipJoinLine(p, q)) return 0;
    int2 a = JoinPoint(p), b = JoinPoint(q);
    int2 direction = b - a;
    // Screen derivative with respect to height at a visible endpoint,
    // up to a positive factor. The other endpoint can be behind the eye.
    float2 dz = ViewProj[2].xy * p.w - p.xy * ViewProj[2].w;
    float2 up = dz * AuditScale;
    float facing = dot(float2(-direction.y, direction.x), up);
    if (facing == 0) return 0;
    bool keepPositive = (facing > 0) == (sharedZ.x > local.x);
    return keepPositive != second ? int4(a, direction) : int4(b, -direction);
}

void ClipJoin(float2 position, int4 edge)
{
    int2 d = edge.zw;
    if (!any(d)) return;
    int2 q = int2(position * 256.f) - edge.xy;
    // D3D11 uses eight fractional bits and the top-left fill rule.
    // Large products may overflow int32, but close to the line their
    // difference fits. Recover its exact low bits for ties and near ties.
    float side = (float)d.x * q.y - (float)d.y * q.x;
    if (abs(side) < 1e9f)
        side = asint(asuint(d.x) * asuint(q.y) - asuint(d.y) * asuint(q.x));
    bool inclusive = d.y < 0 || (d.y == 0 && d.x > 0);
    if (side < 0 || (side == 0 && !inclusive)) discard;
}

Surface VSJoin(uint vertex : SV_VertexID, uint instance : SV_InstanceID, out nointerpolation int4 boundary : TEXCOORD4)
{
    uint4 edge = Joins[instance];
    uint2 start = Origin(edge.x);
    uint2 step = edge.y < 2u ? uint2(0,1) : uint2(1,0);
    // Both endpoints use the touching exterior page, even at corners.
    uint2 limit = start - uint2(edge.y == 0u, edge.y == 2u);
    float2 local = float2(Origin(edge.z)) * 2 - 65536;
    float2 sharedZ = float2(Origin(edge.w)) * 2 - 65536;
    float2 delta = local - sharedZ;
    // Regular joins share the B-native to A-distant diagonal.
    bool end = vertex == 2 || vertex == 3 || vertex == 5;
    bool outer = vertex == 1 || vertex >= 4;
    boundary = 0;
    bool split = !FlatAudit && delta.x * delta.y < 0;
    if (split)
    {
        // Prefer the native clip line so both triangles share the full
        // exterior edge. Swap roles if the native edge is out of view.
        bool reverse = false;
        [loop] for (uint i = 0; i != 2; ++i)
        {
            reverse = i != 0;
            boundary = ProjectedJoinEdge(World(start), World(start + step),
                                         reverse ? sharedZ : local, reverse ? local : sharedZ, vertex >= 3);
            if (any(boundary.zw)) break;
        }
        if (any(boundary.zw))
        {
            // Both triangles share one unbroken edge, with their third
            // vertices on opposite sides of the projected clip line.
            end = vertex % 3 == 1 || vertex == 5;
            outer = (vertex % 3 != 2) != reverse;
            split = false;
        }
        else
        {
            // Neither line has a usable visible interval.
            end = vertex >= 3;
            outer = vertex % 3 == 1;
        }
    }
    float2 height = outer ? sharedZ : local;
    float t = end ? 1.f : 0.f;
    float z = end ? height.y : height.x;
    if (split && vertex % 3 == 2)
    {
        t = delta.x / (delta.x - delta.y);
        z = lerp(sharedZ.x, sharedZ.y, t);
    }
    LandVertex a = JoinSample(start, limit);
    LandVertex b = JoinSample(start + step, limit);
    Surface o;
    o.world = float3(lerp(World(start), World(start + step), t), z);
    o.normal = lerp(Normal(a), Normal(b), t);
    o.tint = lerp(Tint(a), Tint(b), t);
    o.patch = uint2(edge.x, 0);
    o.position = mul(float4(o.world, 1), ViewProj);
    if (FlatAudit) o.position = float4((o.world.xy - AuditCenter) * AuditScale, 0.5f, 1);
    return o;
}

#ifdef TERRAIN_AUDIT
// Use exactly the vertex shader's lattice, sample lookups and morph on
// the complete GPU cut. Never compiled for an ordinary terrain frame.
RWStructuredBuffer<float3> Edges : register(u0);
RWByteAddressBuffer AuditCommands : register(u1);
[numthreads(36,1,1)]
void ReadEdges(uint3 group : SV_GroupID, uint k : SV_GroupIndex)
{
    uint id = group.x + group.y * 65535u;
    if (id >= AuditCommands.Load(4)) return;
    uint side = k / 9u, along = k % 9u;
    uint vertex = side < 2u ? along * 9u + side * 8u : along + (side - 2u) * 72u;
    Edges[id * 36u + k] = VSTerrain(vertex, id).world;
}
#endif

struct Output
{
    float4 color : SV_Target0;
    float4 normal : SV_Target1;
};
#ifdef TERRAIN_MATERIALS
static const uint EnbMaterial = 0x40000000u;
#include "VirtualTerrainMaterial.hlsli"

// Same five private targets as the opaque object pass. NativeResolve
// supplies the installed renderer's lighting, exposure, fog and motion.
struct TerrainMaterialOutput
{
    float4 albedo : SV_Target0;
    float4 normals : SV_Target1;
    float4 emission : SV_Target2;
    float4 vertex : SV_Target3;
    float2 specular : SV_Target4;
};
TerrainMaterialOutput PSTerrainNative(Surface v)
{
    float3 geom = cross(ddy(v.world), ddx(v.world));
    float3 n = dot(v.normal, v.normal) > 1e-5f ? v.normal : (geom.z < 0 ? -geom : geom);
    n = dot(n,n) > 1e-8f ? normalize(n) : float3(0,0,1);
    float3 vertexNormal = n;
    float drop;
    float3 rgb = SampleTerrainGridMaterial(v, length(v.world - CameraPos), n, drop);
    TerrainMaterialOutput o;
    // Private UNORM material class 242. This is above all grass classes and below objects.
    o.albedo = float4(saturate(rgb), 242.f / 255.f);
    o.normals = float4(EncodeOctahedral(n), EncodeOctahedral(vertexNormal));
    o.emission = 0;
    // TerrainMaterial already includes VCLR.
    o.vertex = float4(1,1,1,0);
    o.specular = 0;
    return o;
}
#endif
Output PSTerrain(Surface v, uint primitive : SV_PrimitiveID)
{
    float3 geom = cross(ddy(v.world), ddx(v.world));
    float3 n = dot(v.normal, v.normal) > 1e-5f ? v.normal : (geom.z < 0 ? -geom : geom);
    n = dot(n,n) > 1e-8f ? normalize(n) : float3(0,0,1);
    float distance = length(v.world - CameraPos);
    float horizonDrop = 0;
#ifdef TERRAIN_MATERIALS
    float3 albedo = SampleTerrainGridMaterial(v, distance, n, horizonDrop);
#else
    float3 albedo = v.tint * float3(0.50f, 0.47f, 0.41f);
#endif
    float ndl = saturate(dot(n, SunDir));
    float3 rgb = albedo * (SunColor * ndl * TerrainLight(v.world, float2(32,224), horizonDrop) +
                           EvaluateAmbient(n, n.z * 0.5f + 0.5f) * AmbientStrength);
    if (FogMode == FOG_MODE_SKYRIM)
    {
        float t = saturate((distance - FogNear) / max(FogFar - FogNear, 1e-3f));
        float f = min(pow(abs(t), max(FogPower, 1e-3f)), FogClamp);
        rgb = lerp(rgb, lerp(FogColor, FogFarColor, f), f);
    }
    else rgb = lerp(rgb, FogColor, saturate(1 - exp(-distance * FogDensity)));
    uint level = v.patch.y & 255u;
    if (DebugMode == DEBUG_LOD_LEVEL) rgb = HashColor(level + 2u) * (0.5f + 0.5f * ndl);
    if (DebugMode == DEBUG_CLUSTER_ID) rgb = HashColor(v.patch.x) * (0.5f + 0.5f * ndl);
    if (DebugMode == DEBUG_TRIANGLES) rgb = TriangleColor(uint3(v.patch, primitive), ndl);
    if (DebugMode == DEBUG_NORMALS) rgb = 0.5f + 0.5f * n;
    if (DebugMode == DEBUG_RASTER) rgb = float3(0.08f,0.6f,0.42f) * (0.5f + 0.5f * ndl);
#ifdef TERRAIN_MATERIALS
    if (NoiseAndFlags & 0x80000000u) rgb = albedo;
#endif
    Output o;
    o.color = float4(rgb, 1);
    o.normal = float4(0.5f + 0.5f * n, 1);
    return o;
}

// Keep discard and the extra interpolator off the ordinary terrain draw.
Output PSJoin(Surface v, uint primitive : SV_PrimitiveID, nointerpolation int4 boundary : TEXCOORD4)
{
    ClipJoin(v.position.xy, boundary);
    return PSTerrain(v, primitive);
}

#ifdef TERRAIN_MATERIALS
TerrainMaterialOutput PSJoinNative(Surface v, nointerpolation int4 boundary : TEXCOORD4)
{
    ClipJoin(v.position.xy, boundary);
    return PSTerrainNative(v);
}
#endif
#endif
