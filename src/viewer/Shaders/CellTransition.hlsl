// Cross the cell boundary without drawing the same reference twice. Only a
// surface at the same reprojected depth can inherit colour from the old owner.
// Never feed back the blended result, and never touch native depth or velocity.
cbuffer Transition : register(b0)
{
    row_major float4x4 InvCurrent;
    row_major float4x4 PriorVP;
    float3 Adjust;
    float Fade;
    float3 DeltaAdjust;
    float DepthA;
    float2 Size;
    float DepthB;
    float Unused;
    uint4 Changed[512];
};
Texture2D<float> Depth : register(t0);
Texture2D<float> Owner : register(t1);
Texture2D<float4> Color : register(t2);
Texture2D<float4> DistantNormal : register(t3);

// SceneDepthProjection requires -DepthB > .01 and DepthA < 1.1, so
// ordinary positive distances exceed .009 even with a custom near plane.
// Map [256,32768) to [2^-14,2^-7) with the same FP16 precision. Allow
// rounding up to 2^-7. Very close leaves keep the ordinary depth test.
static const float LeafScale = 4194304.f;
bool LeafTag(int3 q)
{
    float tag = DistantNormal.Load(q).a;
    return tag > 0.0f && tag < 0.5f;
}

bool WasLeaf(float a) { return a > 0.0f && a <= 1.f / 128.f; }
float HistoryDepth(float a) { return WasLeaf(a) ? a * LeafScale : abs(a); }

float4 PSRecord(float4 pixel : SV_Position) : SV_Target
{
    int3 q = int3(pixel.xy, 0);
    float z = Depth.Load(q);
    float w = DepthB / (z - DepthA);
    if (!(z > 0 && z < 1 && w > 0 && w < 32768)) return 0;
    float3 rgb = Color.Load(q).rgb;
    if (!all(isfinite(rgb))) return 0;
    float distanceTag = w >= 256.f && LeafTag(q) ? w / LeafScale : w;
    return float4(rgb, Owner.Load(q) != 0 ? distanceTag : -w);
}

struct Result {
    float4 main : SV_Target0;
    float4 copy : SV_Target1;
    float4 distant : SV_Target2;
};

Result PSBlend(float4 pixel : SV_Position)
{
    int3 q = int3(pixel.xy, 0);
    float z = Depth.Load(q);
    if (!(z > 0 && z < 1)) discard;
    float2 ndc = (pixel.xy / Size) * float2(2, -2) + float2(-1, 1);
    float4 pos = mul(float4(ndc, z, 1), InvCurrent);
    if (!(pos.w > 0)) discard;
    float3 rel = pos.xyz / pos.w;
    int2 cell = int2(floor((rel.xy + Adjust.xy) / 4096.0f)) + 128;
    if (any(cell < 0) || any(cell >= 256)) discard;
    uint bit = uint(cell.y * 256 + cell.x);
    if (!(Changed[bit >> 7][(bit >> 5) & 3] & (1u << (bit & 31)))) discard;

    float4 old = mul(float4(rel + DeltaAdjust, 1), PriorVP);
    if (!(old.w > 0 && old.w < 32768)) discard;
    float2 uv = (old.xy / old.w) * float2(0.5, -0.5) + 0.5;
    if (any(uv < 0) || any(uv >= 1)) discard;
    int2 nearest = int2(uv * Size);
    float4 previous = Color.Load(int3(nearest, 0));
    bool ours = Owner.Load(q) != 0;
    // FP16 depth rounding, D24 quantization and a small geometric difference.
    float previousW = HistoryDepth(previous.a);
    float error = abs(previousW - old.w);
    float tolerance = clamp(old.w * 0.002f, 4, 40);
    float confidence = 1.0f - smoothstep(0.45f * tolerance, tolerance, error);
    [branch] if (previous.a == 0 || (previous.a > 0) == ours || error >= tolerance)
    {
        // Jitter can put the closest history texel through a needle gap.
        // Never reach past foreground or replace a matching same-owner hit.
        if (previous.a != 0 && previousW <= old.w + tolerance) discard;
        if (old.w < 256.f || (ours && !LeafTag(q))) discard;

        // Only the other taps in this subpixel footprint can contribute.
        // Keep ONE opposite-owner, depth-matched sample. Its confidence
        // falls with bilinear support relative to the nearest tap, reaching
        // zero at a texel centre. Do not blur in background or sky colors.
        float2 offset = uv * Size - (float2(nearest) + 0.5f);
        int2 dir = int2(offset.x < 0 ? -1 : 1, offset.y < 0 ? -1 : 1);
        float2 support = abs(offset) / (1.0f - abs(offset));
        confidence = 0.0f;
        [unroll] for (int i = 1; i <= 3; ++i)
        {
            int2 stepXY = int2(i & 1, i >> 1);
            float4 tap = Color.Load(int3(nearest + dir * stepXY, 0));
            // A current leaf requires native history. A current native
            // surface requires a previous leaf. Zero includes OOB loads.
            if (ours ? tap.a < 0 : WasLeaf(tap.a))
            {
                float difference = abs(HistoryDepth(tap.a) - old.w);
                float score = (stepXY.x ? support.x : 1.0f) * (stepXY.y ? support.y : 1.0f)
                            * (1.0f - smoothstep(0.45f * tolerance, tolerance, difference));
                if (score > confidence)
                {
                    confidence = score;
                    previous = tap;
                }
            }
        }
        if (confidence < (1.0f / 255.0f)) discard;
    }
    float weight = Fade * confidence;
    Result o;
    o.main = o.copy = float4(previous.rgb, weight);
    // Keep private fog comparisons synchronized only where we won depth.
    o.distant = float4(previous.rgb, ours ? weight : 0);
    return o;
}
