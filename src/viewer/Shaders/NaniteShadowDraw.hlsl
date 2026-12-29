// SkyrimNanite - Stage 3a-A static shadow cascade draw (vs_5_0 / ps_5_0).
//
// One DrawInstancedIndirect per bucket: 192 vertices (64 triangles) per instance, one instance per visible chunk
// record uint2(instanceIndex, chunkLocalIndex) in this bucket's slice of VisibleShadowChunks.
//
// Compile-time defines:
//   SHADOW_ALPHA_TEST = 1 -> VS also emits uv + (diffuse slice, alpha threshold) for PSShadowAlphaTest.
//   SHADOW_PARABOLOID = 1 -> VS applies Skyrim SE/AE dual-paraboloid shadow projection (kShadowMapPb) and
//                            hardware SV_ClipDistance0 hemisphere clipping so opaque buckets stay PS = nullptr.

#ifndef SHADOW_ALPHA_TEST
#define SHADOW_ALPHA_TEST 0
#endif
#ifndef SHADOW_PARABOLOID
#define SHADOW_PARABOLOID 0
#endif

#define SHADOW_CHUNK_TRIS 64u

struct ShadowInstanceGpu    // 80 bytes
{
    float4 worldRow0;
    float4 worldRow1;
    float4 worldRow2;
    float4 worldSphere;
    uint   meshIndex;
    uint   flags;
    uint   chunkCount;
    uint   pad;
};

struct ShadowMeshGpu        // 32 bytes
{
    uint  vertexOffset;
    uint  indexOffset;
    uint  triangleCount;
    uint  chunkCount;
    uint  diffuseSlice;
    float alphaThreshold;
    uint  flags;
    uint  pad;
};

struct ShadowVertex         // 20 bytes, snan::ShadowVertex
{
    float3 pos;
    float2 uv;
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
    float4 ParabolaParam;   // x = invRadius, y = hemisphereSign (+1 forward or -1 backward), zw = 0
};

cbuffer ShadowDrawCB : register(b2)
{
    uint DrawBucketBase;
    uint DrawBucketCapacity;
    uint DrawBucketIndex;
    uint DrawPad;
};

StructuredBuffer<ShadowInstanceGpu> ShadowInstances        : register(t0);
StructuredBuffer<ShadowMeshGpu>     ShadowMeshes           : register(t1);
StructuredBuffer<ShadowVertex>      ShadowVertices         : register(t3);
StructuredBuffer<uint>              ShadowIndices          : register(t4);
StructuredBuffer<uint2>             VisibleShadowChunksSrv : register(t5);
#include "NaniteDiffuse.hlsli"

struct ShadowVSOut
{
    float4 position : SV_Position;
#if SHADOW_PARABOLOID
    float hemiClip : SV_ClipDistance0;
#endif
#if SHADOW_ALPHA_TEST
    float2 uv : TEXCOORD0;
    nointerpolation uint2 mat : TEXCOORD1;   // diffuse slice, asuint(alphaThreshold)
#endif
};

ShadowVSOut VSShadowMain(uint vertexId : SV_VertexID, uint instanceId : SV_InstanceID)
{
    ShadowVSOut o = (ShadowVSOut)0;
    const uint2 rec = VisibleShadowChunksSrv[DrawBucketBase + instanceId];
    const ShadowInstanceGpu inst = ShadowInstances[rec.x];
    const ShadowMeshGpu mesh = ShadowMeshes[inst.meshIndex];
    const uint tri = rec.y * SHADOW_CHUNK_TRIS + vertexId / 3;
    if (tri >= mesh.triangleCount)
    {
        o.position = float4(0.0f, 0.0f, 0.0f, 0.0f);   // degenerate (w = 0): whole triangle clipped
        return o;
    }
    const uint corner = vertexId - (vertexId / 3) * 3;
    const uint index = ShadowIndices[mesh.indexOffset + tri * 3 + corner];
    const ShadowVertex v = ShadowVertices[mesh.vertexOffset + index];

    // Camera-relative world position: the translation is rebased BEFORE it meets the rotated local position so
    // large Skyrim world coordinates keep full float precision near the camera.
    const float3 rel = float3(dot(v.pos, inst.worldRow0.xyz) + (inst.worldRow0.w - PosAdjust.x),
                              dot(v.pos, inst.worldRow1.xyz) + (inst.worldRow1.w - PosAdjust.y),
                              dot(v.pos, inst.worldRow2.xyz) + (inst.worldRow2.w - PosAdjust.z));
    float4 clip = mul(float4(rel, 1.0f), CascadeViewProjRel);
#if SHADOW_PARABOLOID
    // Matches Skyrim SE/AE Utility.hlsl (RENDER_SHADOWMAP_PB):
    //   posP = clip.xyz / clip.w
    //   shadowDir = normalize(normalize(posP) + float3(0, 0, ParabolaParam.y))
    //   xy = shadowDir.xy / shadowDir.z, z = ParabolaParam.x * length(posP), w = clip.w
    //   hemiClip = (ParabolaParam.y * clip.z) * 0.5 + 0.5  (discard if < 0 via SV_ClipDistance0)
    const float invW = abs(clip.w) > 1e-6f ? (1.0f / clip.w) : 1.0f;
    const float3 posP = clip.xyz * invW;
    const float lenP = length(posP);
    const float3 dirN = lenP > 1e-6f ? (posP / lenP) : float3(0.0f, 0.0f, ParabolaParam.y);
    const float3 shadowDir = dirN + float3(0.0f, 0.0f, ParabolaParam.y);
    const float denom = abs(shadowDir.z) > 1e-5f ? shadowDir.z : (ParabolaParam.y * 1e-5f);
    o.position.xy = shadowDir.xy / denom;
    o.position.z = ParabolaParam.x * lenP;
    o.position.w = clip.w;
    o.hemiClip = (ParabolaParam.y * clip.z) * 0.5f + 0.5f;
#else
    if (ClampedPancake != 0)
    {
        // kShadowMapClamped: casters behind the shadow near plane are flattened onto z = 0 instead of clipped
        // (directional cascades are orthographic, clip.w == 1).
        clip.z = max(clip.z, 0.0f);
    }
    o.position = clip;
#endif
#if SHADOW_ALPHA_TEST
    o.uv = v.uv;
    o.mat = uint2(mesh.diffuseSlice, asuint(mesh.alphaThreshold));
#endif
    return o;
}

#if SHADOW_ALPHA_TEST
void PSShadowAlphaTest(ShadowVSOut input)
{
    const uint slice = input.mat.x;
    const float4 texel = SampleDiffuseAtlas(input.uv, slice);
    if (!slice) discard; // No cutout mask, so the card must not cast a solid shadow.
    clip(texel.a - asfloat(input.mat.y));
}
#endif
