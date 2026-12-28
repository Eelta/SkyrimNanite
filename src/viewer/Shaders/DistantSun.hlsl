// Dedicated light-space culling. Share the main candidate and argument
// buffers before their first use. One instance per thread, no camera cull.
#define DISTANT_SUN_CASTER
#define MATERIAL_MISSING_DIFFUSE 1024u // SceneBuilder.h, runtime only
#include "NaniteCommon.hlsli"
#include "NaniteDiffuse.hlsli"

StructuredBuffer<NaniteInstance> SunInstances : register(t0);
StructuredBuffer<NaniteAsset> SunAssets : register(t1);
StructuredBuffer<SnanGpuGroup> SunGroups : register(t2);
StructuredBuffer<SnanGpuCluster> SunClusters : register(t3);
StructuredBuffer<InstanceBounds> SunBounds : register(t4);
StructuredBuffer<uint> SunMask : register(t5);
StructuredBuffer<uint> SunCasterCells : register(t6);
RWStructuredBuffer<uint2> SunChunks : register(u0);
RWByteAddressBuffer SunArgs : register(u1);
static const uint ChunkTriangles = 64;

uint ChunkLimit()
{
    // Do not allow a pathological view to schedule unbounded padded work.
    return min(CandidateCapacity * 2u, 524288u);
}

// Whether a group belongs to the copy at this detail: 0 finest, 1 with the coarsest leaves, 2 coarsest of all.
bool Drawn(SnanGpuGroup g, float scale, uint detail)
{
    if (g.depth & 0x80000000u) return true; // DAG root
    const bool leaves = (g.depth & 0x20000000u) != 0u;
    if (!(g.depth & 0x40000000u) || detail > 1u || (leaves && detail)) return false; // streamed, or left out
    return g.error * scale > (leaves ? SunLeafError : SunSolidError);
}

void Cast(uint3 gid, uint lane, bool count)
{
    const uint i = (gid.y * NANITE_DISPATCH_ROW_GROUPS + gid.x) * 64u + lane;
    if (i >= InstanceCount) return;
    const InstanceBounds b = SunBounds[i];
    // SM5 logical operators do not guarantee short circuit evaluation.
    const uint word = b.cellIndex != NANITE_INVALID_CELL ? b.cellIndex >> 5 : 0u;
    const uint bit = 1u << (b.cellIndex & 31);
    if (b.cellIndex != NANITE_INVALID_CELL && (SunCasterCells[word] & bit) == 0u) return;
    [branch] if (GeometryOptions & 256u)
        if (TouchesChild(b.worldSphere, SunMask)) return;
    if (b.condition && (SunMask[b.condition >> 5] & (1u << (b.condition & 31))) == 0u) return;
    if (!SunAllCast && InstanceMaskWordOffset &&
        (SunMask[InstanceMaskWordOffset + (i >> 5)] & (1u << (i & 31))) == 0u) return;
    const float3 p = SunClip(b.worldSphere.xyz);
    if (any(abs(p - float3(0,0,0.5f)) > float3(1,1,0.5f) + b.worldSphere.w * SunScale.xxz)) return;
    // Smaller than the filter: no shadow to see, yet a few hundred dense flowers could fill the whole queue.
    if (b.worldSphere.w * SunScale.x * SunScale.w < 4.0f) return; // two texels of radius
    const NaniteInstance inst = SunInstances[i];
    if (inst.flags & INSTANCE_FLAG_ANIMATED) return; // no cached pose for rotating geometry
    // Only ordinary handoff-eligible references can cast across the seam.
    // Persistent and FullLOD references remain subject to the original cell rule.
    if (!SunAllCast && b.cellIndex != NANITE_INVALID_CELL && !(inst.flags & INSTANCE_FLAG_SHADOW_OVERLAP) && !(SunMask[word] & bit)) return;
    const NaniteAsset a = SunAssets[inst.assetIndex];
    uint detail = 0;
    if (!count && SunArgs.Load(24) > ChunkLimit()) detail = SunArgs.Load(28) > ChunkLimit() ? 2u : 1u;
    uint2 total = 0;
    [loop] for (uint j = 0; j < a.groupCount; ++j)
    {
        const SnanGpuGroup g = SunGroups[a.groupOffset + j];
        if (!(g.depth & 0xc0000000u)) continue; // always loaded ones only
        const bool2 mine = bool2(Drawn(g, inst.maxScale, count ? 0u : detail), count && Drawn(g, inst.maxScale, 1u));
        if (!any(mine)) continue;
        [loop] for (uint k = 0; k < g.clusterCount; ++k)
        {
            const uint id = g.clusterOffset + k;
            const SnanGpuCluster c = SunClusters[id];
            const uint chunks = (ClusterTriangleCount(c) + ChunkTriangles - 1u) / ChunkTriangles;
            bool2 use = mine; // unless the group it was made from is there too
            if (c.refinedGroup >= 0)
            {
                const SnanGpuGroup finer = SunGroups[c.refinedGroup];
                use = use && !bool2(Drawn(finer, inst.maxScale, count ? 0u : detail), Drawn(finer, inst.maxScale, 1u));
            }
            if (count)
            {
                total += uint2(use) * chunks;
                continue;
            }
            if (!use.x) continue;
            uint base;
            SunArgs.InterlockedAdd(16, chunks, base);
            if (base >= ChunkLimit() || chunks > ChunkLimit() - base || chunks > 256u)
            {
                SunArgs.Store(20, 1u);
                return;
            }
            [loop] for (uint chunk = 0; chunk < chunks; ++chunk)
                SunChunks[base + chunk] = uint2(i, id | (chunk << 24u));
        }
    }
    if (count && any(total))
    {
        SunArgs.InterlockedAdd(24, total.x);
        SunArgs.InterlockedAdd(28, total.y);
    }
}

[numthreads(64, 1, 1)]
void CSSunCount(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex) { Cast(gid, lane, true); }

[numthreads(64, 1, 1)]
void CSSunCull(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex) { Cast(gid, lane, false); }

[numthreads(1,1,1)]
void CSSunArgs()
{
    // Overflow leaves a completely clear (unshadowed) map. Never let the
    // arbitrary order of atomic allocation decide which objects cast.
    const uint n = SunArgs.Load(16);
    SunArgs.Store4(0, uint4(3u * ChunkTriangles, (n <= ChunkLimit() && !SunArgs.Load(20)) ? n : 0u, 0, 0));
}

StructuredBuffer<uint2> Casters : register(t1);
StructuredBuffer<SnanGpuVertex> SunVertices : register(t2);
StructuredBuffer<uint> SunTriangles : register(t4);
StructuredBuffer<NaniteMaterial> SunMaterials : register(t5);

struct CasterVertex
{
    float4 pos : SV_Position;
    float3 uvAlpha : TEXCOORD0;
    nointerpolation uint2 cutout : TEXCOORD1;
};

CasterVertex VSSun(uint id : SV_VertexID, uint instance : SV_InstanceID)
{
    const uint2 caster = Casters[instance];
    const SnanGpuCluster c = SunClusters[caster.y & NANITE_CLUSTER_INDEX_MASK];
    const uint tri = (caster.y >> 24) * ChunkTriangles + id / 3u;
    CasterVertex o = (CasterVertex)0;
    if (tri >= ClusterTriangleCount(c)) return o; // degenerate padding
    const uint local = (SunTriangles[c.triangleOffset + tri] >> ((id % 3u) * 8u)) & 255u;
    const SnanGpuVertex v = SunVertices[c.vertexOffset + local];
    const NaniteInstance inst = SunInstances[caster.x];
    const NaniteMaterial mat = SunMaterials[inst.materialBase + min(ClusterMaterial(c), max(inst.materialCount, 1u) - 1u)];
    if (MaterialFlags(mat) & MATERIAL_FLAG_ALPHA_BLEND) return o;
    // Degenerate padding also skips missing cards with a zero alpha threshold.
    if (!MaterialDiffuseSlice(mat) && (MaterialFlags(mat) & MATERIAL_MISSING_DIFFUSE) &&
        (MaterialFlags(mat) & (MATERIAL_FLAG_ALPHA_TEST | MATERIAL_FLAG_FOLIAGE))) return o;
    o.pos = float4(SunClip(TransformPoint(inst, v.pos)), 1.0f);
    if (MaterialFlags(mat) & MATERIAL_FLAG_ALPHA_TEST)
    {
        o.uvAlpha = float3(UnpackHalf2(v.uvHalf), UnpackRgba8(v.colorRgba8).a * mat.baseColor.a);
        o.cutout = uint2(MaterialDiffuseSlice(mat), asuint(mat.alphaThreshold));
    }
    return o;
}

void PSSun(CasterVertex v)
{
    // Explicit gradients allow divergent cutout and bank selection. A texel here is over 20 units wide:
    // the mip to match averages thin leaves below the cutoff and an elm casts nothing. Test a finer one,
    // about that of the game's far cascade, and let the filtering of the map even out the holes.
    const float2 uv = v.uvAlpha.xy;
    const float2 dx = ddx(uv) * 0.2f, dy = ddy(uv) * 0.2f;
    const uint slice = v.cutout.x;
    if (v.cutout.y)
    {
        float a = 1.0f;
        if (slice >= 2048u)
            a = OverflowAtlas.SampleGrad(LinearWrap, float3(uv, slice - 2048u), dx, dy).a;
        else if (slice)
            a = DiffuseAtlas.SampleGrad(LinearWrap, float3(uv, slice), dx, dy).a;
        clip(a * v.uvAlpha.z - asfloat(v.cutout.y));
    }
}

// The second mip holds no smaller copy. On its left the nearest and on its right the farthest depth of all texels
// the soft filter can read from a block of 4 x 4, so that it only has to read them near an edge.
Texture2DArray<float> SunRangeSource : register(t0);

float PSSunRange(float4 pos : SV_Position) : SV_Depth
{
    // Not from the constants. ENB can leave slot 4 of the pixel stage empty.
    uint3 size;
    SunRangeSource.GetDimensions(size.x, size.y, size.z);
    const uint side = size.x / 4u;
    const uint2 at = (uint2)pos.xy;
    const bool farthest = at.x >= side;
    const float2 first = float2(at.x - (farthest ? side : 0u), at.y) * 4.0f - 2.0f; // reads 9 texels from here, 10 are taken
    float range = farthest ? 0.0f : 1.0f;
    [unroll] for (uint y = 0u; y < 5u; ++y)
        [unroll] for (uint x = 0u; x < 5u; ++x)
        {
            const float4 z = SunRangeSource.GatherRed(LinearWrap, float3((first + float2(x, y) * 2.0f + 1.0f) / size.x, 0.0f));
            const float2 near = min(z.xy, z.zw), away = max(z.xy, z.zw);
            range = farthest ? max(range, max(away.x, away.y)) : min(range, min(near.x, near.y));
        }
    return range;
}
