// SkyrimNanite - Stage 3a-A static shadow cascade culling (cs_5_0).
//
// CSShadowCull  1 thread per uploaded static shadow instance:
//   1. hidden bit (InstanceHiddenMask, 1 bit / instance, dynamic eviction without re-upload) -> skip
//   2. world-space sphere vs the cascade's 6 world clip planes (when HasClipPlanes != 0)
//   3. survivors pick a bucket (0 opaque back-culled, 1 opaque double-sided, 2 alpha-tested) and append
//      chunkCount uint2(instanceIndex, chunkLocalIndex) records into that bucket's slice of VisibleShadowChunks
// CSShadowArgs  writes the 3 DrawInstancedIndirect argument blocks (192 vertices, chunk count) at bytes 0 / 16 / 32.

#define SHADOW_FLAG_ALPHA_TEST   1u
#define SHADOW_FLAG_DOUBLE_SIDED 2u

#define SHADOW_CHUNK_TRIS  64u
#define SHADOW_CHUNK_VERTS 192u

// BucketCounters byte layout (32 bytes)
#define SHADOW_CNT_CHUNKS    0    // + 4 * bucket
#define SHADOW_CNT_OVERFLOW  12
#define SHADOW_CNT_VISIBLE   16   // + 4 * bucket

struct ShadowInstanceGpu    // 80 bytes
{
    float4 worldRow0;
    float4 worldRow1;
    float4 worldRow2;
    float4 worldSphere;     // center.xyz, radius
    uint   meshIndex;
    uint   flags;           // mesh | instance flags merged at upload
    uint   chunkCount;
    uint   pad;
};

cbuffer ShadowSceneCB : register(b0)
{
    uint  InstanceCount;
    uint  DispatchRowGroups;
    uint  MeshCount;
    uint  ScenePad;
    uint4 BucketBase;       // x/y/z: first VisibleShadowChunks record of bucket 0/1/2
    uint4 BucketCapacity;   // x/y/z: record capacity of bucket 0/1/2
};

cbuffer ShadowCascadeCB : register(b1)
{
    row_major float4x4 CascadeViewProjRel;
    float3 PosAdjust;
    uint   ClampedPancake;
    float4 ClipPlanes[6];
    uint   HasClipPlanes;
    uint   ActiveIndexCount;
    uint   ActiveDispatchRowGroups;
    uint   IsParabolic;
    float4 ParabolaParam;   // x = invRadius, y = hemisphereSign (+1 or -1), zw = 0
};

StructuredBuffer<ShadowInstanceGpu> ShadowInstances     : register(t0);
StructuredBuffer<uint>              InstanceHiddenMask  : register(t2);
StructuredBuffer<uint>              ActiveShadowIndices : register(t6);
RWStructuredBuffer<uint2>           VisibleShadowChunks : register(u0);
RWByteAddressBuffer                 BucketCounters      : register(u1);
RWByteAddressBuffer                 ShadowArgs          : register(u2);

uint SelectBucket(uint4 v, uint bucket)
{
    return bucket == 0 ? v.x : (bucket == 1 ? v.y : v.z);
}

[numthreads(64, 1, 1)]
void CSShadowCull(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const uint rowGroups = ActiveIndexCount > 0 ? ActiveDispatchRowGroups : DispatchRowGroups;
    const uint tid = (gid.y * rowGroups + gid.x) * 64 + gi;
    const uint limit = ActiveIndexCount > 0 ? ActiveIndexCount : InstanceCount;
    if (tid >= limit)
    {
        return;
    }
    const uint idx = ActiveIndexCount > 0 ? ActiveShadowIndices[tid] : tid;
    if (idx >= InstanceCount)
    {
        return;
    }
    if (((InstanceHiddenMask[idx >> 5] >> (idx & 31)) & 1u) != 0)
    {
        return;
    }

    const ShadowInstanceGpu inst = ShadowInstances[idx];
    if (inst.chunkCount == 0)
    {
        return;
    }
    if (HasClipPlanes != 0)
    {
        [unroll]
        for (uint p = 0; p < 6; ++p)
        {
            if (dot(ClipPlanes[p].xyz, inst.worldSphere.xyz) + ClipPlanes[p].w < -inst.worldSphere.w)
            {
                return;
            }
        }
    }

    const uint bucket = (inst.flags & SHADOW_FLAG_ALPHA_TEST) != 0 ? 2u : ((inst.flags & SHADOW_FLAG_DOUBLE_SIDED) != 0 ? 1u : 0u);
    uint unused;
    BucketCounters.InterlockedAdd(SHADOW_CNT_VISIBLE + bucket * 4, 1u, unused);

    uint base;
    BucketCounters.InterlockedAdd(SHADOW_CNT_CHUNKS + bucket * 4, inst.chunkCount, base);
    const uint capacity = SelectBucket(BucketCapacity, bucket);
    const uint first = SelectBucket(BucketBase, bucket);
    for (uint k = 0; k < inst.chunkCount; ++k)
    {
        if (base + k >= capacity)
        {
            BucketCounters.InterlockedOr(SHADOW_CNT_OVERFLOW, 1u << bucket);
            break;
        }
        VisibleShadowChunks[first + base + k] = uint2(idx, k);
    }
}

[numthreads(1, 1, 1)]
void CSShadowArgs()
{
    [unroll]
    for (uint b = 0; b < 3; ++b)
    {
        const uint chunks = min(BucketCounters.Load(SHADOW_CNT_CHUNKS + b * 4), SelectBucket(BucketCapacity, b));
        ShadowArgs.Store4(b * 16, uint4(SHADOW_CHUNK_VERTS, chunks, 0, 0));
    }
}
