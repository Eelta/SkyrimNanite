// SM5, one group per opaque cluster. Depth accumulates across both culling
// phases. Only the portable path replays against the final depth.
#include "NaniteCommon.hlsli"

StructuredBuffer<uint2>          SwSurvivors : register(t0);
StructuredBuffer<SnanGpuCluster> Clusters    : register(t1);
StructuredBuffer<SnanGpuVertex>  Vertices    : register(t2);
StructuredBuffer<uint>           Triangles   : register(t3);
StructuredBuffer<NaniteInstance> Instances   : register(t4);
StructuredBuffer<NaniteMaterial> Materials   : register(t5);
ByteAddressBuffer                WorkState   : register(t6);
StructuredBuffer<uint>           VisDepth    : register(t7);
Texture2D<float>                 HardwareZ   : register(t8);
Texture2D<float>                 SceneZ      : register(t9);
#ifdef SW_ATOMIC64
#include "NvAtomic64.hlsli"
RWByteAddressBuffer              PackedVis   : register(u0);
#else
RWStructuredBuffer<uint>         Result      : register(u0);
#endif

groupshared int2 Screen[128];
groupshared float Depth[128];

int Edge(int2 ab, int2 ap)
{
    return ab.x * ap.y - ab.y * ap.x;
}

// Positive area is clockwise in y-down raster space. Test ties on the
// oriented edge, without adding the top-left bias to the depth plane.
int Inclusive(int2 edge)
{
    return (edge.y < 0 || (edge.y == 0 && edge.x > 0)) ? 0 : 1;
}

#if defined(SW_ATOMIC64) || defined(SW_PAYLOAD)
// Visibility IDs are one-based and survivor slots are not stable across
// frames. Use the same total order for both implementations.
bool Precedes(uint id, uint2 key, uint tri)
{
    uint2 other = SwSurvivors[(id - 1u) >> 8u];
    return other.x < key.x || (other.x == key.x &&
        (other.y < key.y || (other.y == key.y && ((id - 1u) & 255u) <= tri)));
}
#endif

#ifdef SW_ATOMIC64
void Publish(uint address, uint id, uint depth, uint2 key)
{
    // MAX orders reverse Z first. Usually the returned depth differs and
    // we're done. Only exact ties need to order by identity, not append slot.
    const uint2 old = NvInterlockedMaxUint64(PackedVis, address, uint2(id, depth));
    if (old.y != depth || old.x == id || !old.x) return;

    // MAX left the larger ID installed. Carry the smaller one forward if
    // it has the better key, even if another thread intervenes. CAS must
    // include depth so a nearer winner can never be overwritten.
    uint expected = max(old.x, id);
    const uint candidate = min(old.x, id);
    if (candidate != id) key = SwSurvivors[(candidate - 1u) >> 8u];
    [allow_uav_condition] for (;;)
    {
        if (Precedes(expected, key, (candidate - 1u) & 255u)) return;
        const uint2 seen = NvCompareExchangeUint64(PackedVis, address, uint2(expected, depth), uint2(candidate, depth));
        if (seen.y != depth || seen.x == expected) return;
        expected = seen.x;
    }
}
#elif defined(SW_PAYLOAD)
void Claim(uint pixel, uint slot, uint tri, uint2 key)
{
    // Zero means empty. Slots are allocated in arbitrary order, so even
    // atomic max(slot) would flicker on coplanar instances. A failed CAS
    // always observes a strictly better (instance, cluster, triangle).
    const uint id = ((slot << 8u) | tri) + 1u;
    uint expected = 0;
    [allow_uav_condition] for (;;)
    {
        uint old;
        InterlockedCompareExchange(Result[pixel], expected, id, old);
        if (old == expected) return;
        if (Precedes(old, key, tri)) return;
        expected = old;
    }
}
#endif

[numthreads(128, 1, 1)]
void SwRasterCS(uint3 gid : SV_GroupID, uint lane : SV_GroupIndex)
{
    const uint first = Phase == 2u ? WorkState.Load(WS_SW_FIRST) : 0u;
    const uint slot = first + LinearGroupIndex(gid);
    const uint count = min(WorkState.Load(WS_SW_TOTAL), SurvivorCapacity * 2u);
    // The padded tail of a 2D dispatch still participates in the sync.
    const uint2 key = SwSurvivors[min(slot, count - 1u)];
    const SnanGpuCluster c = Clusters[key.y];
    const NaniteInstance inst = Instances[key.x];
    if (lane < ClusterVertexCount(c))
    {
        const float4 clip = ObjectClip(TransformPoint(inst, Vertices[c.vertexOffset + lane].pos));
        const float3 ndc = clip.xyz / clip.w;
        Screen[lane] = int2(round((ndc.xy * float2(1,-1) + 1.f) * float2(ScreenWidth, ScreenHeight) * 128.f));
        Depth[lane] = ndc.z;
    }
    GroupMemoryBarrierWithGroupSync();
    if (slot >= count || lane >= ClusterTriangleCount(c)) return;

    const uint packed = Triangles[c.triangleOffset + lane];
    const uint3 idx = (packed >> uint3(0,8,16)) & 255u;
    const int2 a = Screen[idx.x], b = Screen[idx.y], d = Screen[idx.z];
    const int area = Edge(b - a, d - a);
    if (!area) return;
    const bool back = (area < 0) != (Param0 != 0);
    if (back)
    {
        const uint m = inst.materialBase + min(ClusterMaterial(c), max(1u, inst.materialCount) - 1u);
        if (!(MaterialFlags(Materials[m]) & MATERIAL_FLAG_DOUBLE_SIDED)) return;
    }

    const int2 lo = max((min(a, min(b, d)) + 127) >> 8, 0);
    const int2 hi = min((max(a, max(b, d)) - 128) >> 8, int2(ScreenWidth, ScreenHeight) - 1);
    if (any(lo > hi)) return;
    const int signArea = area > 0 ? 1 : -1;
    const int2 ab = (b - a) * signArea, bd = (d - b) * signArea, da = (a - d) * signArea;
    const int3 tie = int3(Inclusive(bd), Inclusive(da), Inclusive(ab));
    const float za = Depth[idx.x];
    const float2 dz = (float2(Depth[idx.y], Depth[idx.z]) - za) / float(abs(area));
    [loop] for (int y = lo.y; y <= hi.y; ++y)
    {
        [loop] for (int x = lo.x; x <= hi.x; ++x)
        {
            const int2 p = int2(x,y) * 256 + 128;
            const int3 e = int3(Edge(bd, p - b), Edge(da, p - d), Edge(ab, p - a));
            if (any(e < tie)) continue;
            const uint pixel = uint(y) * uint(ScreenWidth) + uint(x);
            precise float z = za + dot(float2(e.yz), dz);
#if defined(SW_PAYLOAD) || defined(SW_ATOMIC64)
#ifdef SW_PAYLOAD
            if (asuint(z) != VisDepth[pixel] || z <= HardwareZ[int2(x,y)]) continue;
#endif
            if (Param1)
            {
                const float scene = SceneZ[int2(x,y)];
                if (scene > 0.f && scene < 1.f &&
                    z < mad(scene, asfloat(Param2), asfloat(Param3)) - 2e-6f) continue;
            }
#ifdef SW_ATOMIC64
            // The resolve's strict GREATER test handles final HW depth.
            Publish(pixel * 8u, ((slot << 8u) | lane) + 1u, asuint(z), key);
#else
            Claim(pixel, slot, lane, key);
#endif
#else
            InterlockedMax(Result[pixel], asuint(z));
#endif
        }
    }
}
