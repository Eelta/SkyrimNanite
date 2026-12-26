// SkyrimNanite - GPU paged geometry streaming upload scatter (cs_5_0).
//
// One thread group per uploaded cluster. The CPU writes this frame's batch into two dynamic buffers:
//   UploadCmds[i] = uint4(clusterIndex, dstVertex, dstTriangle, srcWord)
//   UploadData    = per cluster: vertexCount * 8 words (SnanGpuVertex) followed by triangleCount packed triangles
// and the shader copies the cluster into its pool slot and patches Clusters[clusterIndex].vertexOffset /
// triangleOffset. Param0 = command count. The group's residency bit is uploaded by the CPU after this dispatch,
// so no cull pass ever reads a slot before its data has landed.

#include "NaniteCommon.hlsli"

StructuredBuffer<uint4>            UploadCmds    : register(t0);
StructuredBuffer<uint>             UploadData    : register(t1);
RWStructuredBuffer<SnanGpuVertex>  PoolVertices  : register(u0);
RWStructuredBuffer<uint>           PoolTriangles : register(u1);
RWStructuredBuffer<SnanGpuCluster> ClustersRW    : register(u2);

[numthreads(64, 1, 1)]
void StreamScatterCS(uint3 gid : SV_GroupID, uint gi : SV_GroupIndex)
{
    const uint cmdIndex = LinearGroupIndex(gid);
    if (cmdIndex >= Param0)
    {
        return;
    }
    const uint4 cmd = UploadCmds[cmdIndex];
    const uint packedCounts = ClustersRW[cmd.x].packedCounts;
    const uint vertexCount = packedCounts & 0xFFFF;
    const uint triangleCount = packedCounts >> 16;

    [loop]
    for (uint v = gi; v < vertexCount; v += 64)
    {
        const uint s = cmd.w + v * 8;
        SnanGpuVertex o;
        o.pos = asfloat(uint3(UploadData[s], UploadData[s + 1], UploadData[s + 2]));
        o.octNormal = UploadData[s + 3];
        o.octTangent = UploadData[s + 4];
        o.uvHalf = UploadData[s + 5];
        o.colorRgba8 = UploadData[s + 6];
        o.aux = UploadData[s + 7];
        PoolVertices[cmd.y + v] = o;
    }

    const uint triBase = cmd.w + vertexCount * 8;
    [loop]
    for (uint t = gi; t < triangleCount; t += 64)
    {
        PoolTriangles[cmd.z + t] = UploadData[triBase + t];
    }

    if (gi == 0)
    {
        ClustersRW[cmd.x].vertexOffset = cmd.y;
        ClustersRW[cmd.x].triangleOffset = cmd.z;
    }
}
