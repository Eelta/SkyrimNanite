#ifndef SNAN_PLACEMENT_HLSLI
#define SNAN_PLACEMENT_HLSLI

// Who draws an object, the game or us. Needs CellMask and Instances declared by the including shader.

// Only the cell test can change. The enable-parent condition and live
// large-reference mask are independent vetoes, including during a handoff.
bool CellAllowsInstance(uint cell, uint index)
{
    if (cell == NANITE_INVALID_CELL) return true;
    uint visible = (CellMask[cell >> 5] >> (cell & 31u)) & 1u;
    [branch] if ((GeometryOptions & 4u) != 0u)
    {
        uint base = InstanceMaskWordOffset + ((InstanceCount + 31u) >> 5);
        visible ^= (CellMask[base + (index >> 5)] >> (index & 31u)) & 1u;
    }
    return visible != 0u;
}

bool MasksAllowInstance(uint cell, uint index)
{
    if (!CellAllowsInstance(cell, index)) return false;
    return InstanceMaskWordOffset == 0u ||
        ((CellMask[InstanceMaskWordOffset + (index >> 5)] >> (index & 31u)) & 1u) != 0u;
}

// The game shades its own copy only while the object reaches into its sun shadow range. Until then ours
// stays, in loaded cells and next to large references alike. Never overrides the enable-parent condition.
// Its bounds can be much tighter than ours, so count only half the radius: both copies are shaded by then.
// Over the next stretch ours blends out: 1 at the range, 0 this much closer.
// Native windmill sails and FullLOD landmarks (including swaying trees) can have a different pose.
static const float NativeShadowBlend = 600.0f;
float BeyondNativeShadows(float4 worldSphere, uint index)
{
    if ((GeometryOptions & 64u) == 0u) return 0.0f;
    const float d = length(worldSphere.xyz - CameraPos);
    const float nearWeight = saturate((d - 0.5f * worldSphere.w - WindowGlow.w) / NativeShadowBlend + 1.0f);
    // Yield to native before the depth pull fades. For oversized bounds also keep the farthest
    // vertex inside the biased range, even with a very large uLargeRefLODGridSize.
    const float limit = min(DepthPullFadeStart, DepthPullFadeEnd - worldSphere.w);
    const float beyond = nearWeight * (1.0f - smoothstep(limit - NativeShadowBlend, limit, d));
    [branch] if (beyond <= 0.0f) return 0.0f;
    return (Instances[index].flags & (INSTANCE_FLAG_ANIMATED | INSTANCE_FLAG_FULL_LOD)) ? 0.0f : beyond;
}

// How much of the final colour is ours. The game's own finished copy is below whenever this is not 1.
float OwnerWeight(InstanceBounds b, uint index)
{
    const float beyond = BeyondNativeShadows(b.worldSphere, index);
    if (beyond >= 1.0f || (GeometryOptions & 64u) == 0u) return 1.0f;
    [branch] if ((GeometryOptions & 128u) != 0u)
    {
        const uint base = InstanceMaskWordOffset + 2u * ((InstanceCount + 31u) >> 5);
        if ((CellMask[base + (index >> 5)] >> (index & 31u)) & 1u) return max(beyond, DissolveWeight);
    }
    return MasksAllowInstance(b.cellIndex, index) ? 1.0f : beyond;
}
#endif
