// The installed renderer may keep its own copy of the opening depth (terrain blending does) and read it
// for fog, shadows, and sun rays after its lighting pass. Merge the surfaces drawn since then using a
// monotonic closer-depth combine so un-offset foreground depth already blended into HostCopy is preserved
// while distant Nanite geometry still replaces open sky or farther terrain.
Texture2D<float>   NaniteDepth : register(t0); // private reverse-Z, zero where empty
Texture2D<float>   SceneDepth  : register(t1);
RWTexture2D<float> HostCopy    : register(u0);

[numthreads(8, 8, 1)]
void NativeDepthCS(uint3 id : SV_DispatchThreadID)
{
    if (NaniteDepth[id.xy] > 0.0f) {
        float current = HostCopy[id.xy];
        float scene = SceneDepth[id.xy];
#ifdef REVERSE_Z
        HostCopy[id.xy] = max(current, scene);
#else
        HostCopy[id.xy] = min(current, scene);
#endif
    }
}
