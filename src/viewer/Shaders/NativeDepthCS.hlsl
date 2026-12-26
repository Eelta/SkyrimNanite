// The installed renderer may keep its own copy of the opening depth (terrain blending does) and read it
// for fog and sun rays after its lighting pass. Add the surfaces drawn since then. Otherwise it treats
// distant objects as open sky and buries them in haze.
Texture2D<float>   NaniteDepth : register(t0); // private reverse-Z, zero where empty
Texture2D<float>   SceneDepth  : register(t1);
RWTexture2D<float> HostCopy    : register(u0);

[numthreads(8, 8, 1)]
void NativeDepthCS(uint3 id : SV_DispatchThreadID)
{
    if (NaniteDepth[id.xy] > 0.0f)
        HostCopy[id.xy] = SceneDepth[id.xy];
}
