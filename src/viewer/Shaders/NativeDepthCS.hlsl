// The installed renderer may keep its own copy of the opening depth (terrain blending does) and read it
// for fog, shadows, and sun rays after its lighting pass. Merge the surfaces drawn since then using a
// monotonic closer-depth combine so un-offset foreground depth already blended into HostCopy is preserved
// while distant Nanite geometry still replaces open sky or farther terrain.
// Standard-Z upstream Community Shaders maintains both an R32_FLOAT blended depth (u0, on
// kPOST_ZPREPASS_COPY/kMAIN) and an R16_UNORM partner (u1, bound to t17 for subsurface scattering and
// CS 1.0-1.4 composite; write-only for universal D3D11 FL11_0 support).
Texture2D<float>         NaniteDepth : register(t0); // private reverse-Z, zero where empty
Texture2D<float>         SceneDepth  : register(t1);
RWTexture2D<float>       HostCopy    : register(u0); // R32_FLOAT blended depth
RWTexture2D<unorm float> HostCopy16  : register(u1); // optional R16_UNORM blended depth (null UAV is a no-op)

[numthreads(8, 8, 1)]
void NativeDepthCS(uint3 id : SV_DispatchThreadID)
{
    if (NaniteDepth[id.xy] > 0.0f) {
        float current = HostCopy[id.xy];
        float scene = SceneDepth[id.xy];
#ifdef REVERSE_Z
        float merged = max(current, scene);
        HostCopy[id.xy] = merged;
        HostCopy16[id.xy] = merged > 0.0f ? max(merged, 1.0f / 65535.0f) : 0.0f;
#else
        float merged = min(current, scene);
        HostCopy[id.xy] = merged;
        // R16_UNORM snaps values above 65534.5/65535 (~0.9999924) to 1.0 (sky); keep non-sky
        // distant Nanite geometry on the farthest non-sky 16-bit code so 16-bit readers (t17,
        // SSS, and CS 1.0-1.4 composite) never misclassify it as sky.
        HostCopy16[id.xy] = merged < 1.0f ? min(merged, 65534.0f / 65535.0f) : 1.0f;
#endif
    }
}
