// Only the textured PS includes this file. Terrain selection and audit
// operate on the exact same geometry whether or not a material cache exists.
// Leave t5 through t8 intact for the next object and grass passes.
StructuredBuffer<uint2> Paint : register(t16);
Texture2D<float4> TerrainColor : register(t17);
Texture2D<float2> TerrainXY : register(t18);
StructuredBuffer<float2> WaterPlanes : register(t19);
Texture2DArray<float4> LayerNormals : register(t12);

// The loader bounds all palette slots before shader creation. Keep the
// full fallback for independent shader compilation and older hosts.
#ifndef TERRAIN_PAINT_LAYERS
#define TERRAIN_PAINT_LAYERS 8
#endif

#ifdef TERRAIN_PAIRED_MAPS
static const bool PairedMaps = true;
#else
static const bool PairedMaps = false;
#endif

float4 WeightBytes(uint value)
{
    return float4(value & 255, (value >> 8) & 255, (value >> 16) & 255, value >> 24);
}

float4 InterpolatePaint(uint4 values, float2 f)
{
    return lerp(lerp(WeightBytes(values.x), WeightBytes(values.y), f.x),
                lerp(WeightBytes(values.z), WeightBytes(values.w), f.x), f.y);
}

void PaintDetail(uint slot, float2 local, float2 uv, float2 dx, float2 dy, out float4 color, out float3 normal)
{
    // One 17x17 palette per quadrant. A cell repeats eight 512-unit
    // texture tiles. Derivatives are from world space across all boundaries.
    uint2 q = min(uint2(local * 2), 1u);
    float2 p = local * 32 - float2(q * 16);
    uint2 vertex = min(uint2(p), 15u);
    float2 f = p - float2(vertex);
    uint palette = (slot * 4u + q.y * 2u + q.x) * 293u;
    uint offset = palette + 4u + vertex.y * 17u + vertex.x;
    uint2 a = Paint[offset], b = Paint[offset + 1u], c = Paint[offset + 17u], d = Paint[offset + 18u];
    float4 lo = InterpolatePaint(uint4(a.x,b.x,c.x,d.x), f);
    float4 hi = 0;
#if TERRAIN_PAINT_LAYERS > 4
    // A zero high word at all four corners stays zero under bilinear filtering.
    [branch] if ((a.y | b.y | c.y | d.y) != 0)
        hi = InterpolatePaint(uint4(a.y,b.y,c.y,d.y), f);
#endif
    float inv = rcp(max(dot(lo + hi, 1.0f.xxxx), 1.0f));
    color = 0;
    normal = 0;
    [unroll] for (uint i = 0; i < TERRAIN_PAINT_LAYERS; ++i)
    {
        float weight = (i < 4 ? lo[i & 3] : hi[i & 3]) * inv;
        [branch] if (weight > 0)
        {
            uint id = Paint[palette + (i >> 1)][i & 1];
            uint diffuse = id & 4095u, n = (id >> 12) & 4095u;
            float3 rgb = float3(84,76,66) / 255.f;
            [branch] if (PairedMaps || diffuse)
                rgb = DiffuseAtlas.SampleGrad(LinearWrap, float3(uv, diffuse), dx, dy).rgb;
            color += float4(rgb, float((id >> 24) & 1u)) * weight;
            float3 detail = float3(0,0,1);
            [branch] if (PairedMaps || n)
                detail = LayerNormals.SampleGrad(LinearWrap, float3(uv, n), dx, dy).rgb * 2 - 1;
            normal += detail * weight;
        }
    }
}

// TerrainCurrent is a horizon above LAND at 256-unit spacing. A coarser
// morphed triangle can lie far below that surface. Use the same lattice
// for the horizon receiver without displacing the actual caster shadows.
float ReceiverDrop(uint page, uint2 cell, float2 local, float height)
{
    float2 p = local * 16;
    uint2 ij = min(uint2(p), 15u);
    float2 f = p - float2(ij);
    uint a = CoarseAddress(page, ij, cell * 16u + ij);
#ifdef TERRAIN_PALETTE_BASE
    // Two adjacent height codes per row. The palette is for vertices only.
    float4 h = uint4(Coarse.Load2(a * 4u), Coarse.Load2((a + CoarsePitch) * 4u)) >> 18;
    const float scale = 8.f;
#else
    float4 h = uint4(Coarse[a].x, Coarse[a+1].x, Coarse[a+CoarsePitch].x, Coarse[a+CoarsePitch+1].x) & 65535u;
    const float scale = 2.f;
#endif
    float land = lerp(lerp(h.x, h.y, f.x), lerp(h.z, h.w, f.x), f.y) * scale - 65536.f;
    return min(0.f, height - land);
}

// CELL water heights can be very different across the same LAND edge.
// Blend the bank shading within one 128-unit quad on each side. Blending
// the heights themselves would create an artificial sloped water plane.
float BankWetness(uint2 cell, uint page, float2 local, float z)
{
    float2 bank = WaterPlanes[page];
    float above = z - bank.x;
    float2 edge = min(local, 1.f - local);
    float result = 1.f - smoothstep(-24.f, 128.f, above);
    // bank.y is below the terrain range if every neighbour agrees.
    [branch] if (z - bank.y < 128.f && min(edge.x, edge.y) < (1.f / 32.f))
    {
        int2 step = int2(local.x < .5f ? -1 : 1, local.y < .5f ? -1 : 1);
        uint2 adjacent = uint2(clamp(int2(cell) + step, 0, 255));
        uint3 ids = uint3(Cells[cell.y * 256u + adjacent.x],
                          Cells[adjacent.y * 256u + cell.x],
                          Cells[adjacent.y * 256u + adjacent.x]);
        // Missing pages have no vote. Redirect their reads to the current
        // page so a flattened SM5 branch never addresses an invalid index.
        bool3 valid = ids != 0xffffffffu;
        ids = valid ? ids : page.xxx;
        float3 levels = z - float3(WaterPlanes[ids.x].x, WaterPlanes[ids.y].x, WaterPlanes[ids.z].x);
        float4 wet = float4(result, 1.f - smoothstep(-24.f, 128.f, levels));
        float2 f = .5f * (1.f - smoothstep(0.f, 1.f / 32.f, edge));
        float4 w = float4(1.f - f.x, f.x, 1.f - f.x, f.x) * float4(1.f - f.yy, f.yy);
        w.yzw *= float3(valid);
        result = dot(w, wet) / dot(w, 1.f.xxxx);
    }
    return result;
}

float3 SampleTerrainGridMaterial(Surface v, float distance, inout float3 n, out float horizonDrop)
{
    float2 world = v.world.xy;
    float2 tiles = world * (1.f / 4096.f);
    float2 uv = world * float2(1.f / 512.f, -1.f / 512.f);
    float2 dx = ddx(uv), dy = ddy(uv);
    uint2 cell = uint2(clamp(floor(tiles) + 128.f, 0, 255));
    uint owner = Cells[cell.y * 256u + cell.x];
    // Rounding at an exposed edge can put the pixel in an absent CELL.
    // Recover the interior page of the patch, just as PageAt does in VS.
    [branch] if (owner == 0xffffffffu)
    {
        uint2 origin = Origin(v.patch.x);
        uint2 limit = origin + (8u << (v.patch.y & 255u)) - 1u;
        cell = min(clamp(cell, origin >> 5, limit >> 5), 255u);
        owner = Cells[cell.y * 256u + cell.x];
    }
    // At +524288 the last CELL owns coordinate 1. frac would wrap to 0.
    float2 local = saturate(tiles - (float2(cell) - 128.f));
    // Keep reads in range even when SM5 flattens the fallback.
    uint page = owner == 0xffffffffu ? 0u : owner;
    horizonDrop = 0;
    [branch] if (TerrainScaleBias.x > 0 && owner != 0xffffffffu && distance > 16384.f)
        horizonDrop = smoothstep(16384.f, 32768.f, distance) * ReceiverDrop(page, cell, local, v.world.z);

#ifdef TERRAIN_ROW_PITCH
    // Texture centers align with the even LAND vertices every 256 units.
    // Absolute XY is continuous on the last row and at interior borders.
    float2 first = (128.f - float2(FirstCell)) * 16.f + .5f;
    float2 st = (world * (1.f / 256.f) + first) / float2(CoarsePitch, TERRAIN_ROWS);
#else
    uint width, height;
    TerrainColor.GetDimensions(width, height);
    float2 tile = float2(page & 127u, page >> 7u);
    float2 st = (tile * 17 + 0.5f + local * 16) / float2(width,height);
#endif
    float4 albedo = TerrainColor.SampleLevel(LinearWrap, st, 0);
    // The fade ends inside the full-res page window. Neither eviction
    // nor patch collapse changes the palette or the far surface lookup.
    float blend = 1 - smoothstep(20480.f, 32768.f, distance);
    // The high half indexes only nearby palettes. The low half can
    // still hold geometry after all paint detail has faded away.
    uint slot = Slots[page] >> 16;
    [branch] if (blend > 0 && owner != 0xffffffffu && slot != 65535u)
    {
        float4 paint;
        float3 bump;
        // Move half a mip coarser without changing the anisotropy of
        // grazing views. Paint weights stay on the original LAND lattice.
        const float halfMip = 1.41421356f;
        PaintDetail(slot, local, uv, dx * halfMip, dy * halfMip, paint, bump);
        // Conflicting edge paint is allowed in source plugins. Pin the
        // color to the reconciled sample at the exact quadrant perimeter.
        float2 edge = abs(frac(local * 2) - .5f);
        float weight = blend * smoothstep(0, .02f, .5f - max(edge.x, edge.y));
        albedo = lerp(albedo, float4(paint.rgb * v.tint, paint.a), weight);
        float3 tangent = normalize(float3(max(n.z, .001f), 0, -n.x));
        float3 bitangent = cross(n, tangent);
        n = normalize(n + (tangent * bump.x + bitangent * bump.y) * (0.32f * weight));
    }
    // VNML follows the geometric split. A long focal length can keep
    // individual vertices visible well beyond the last painted texture.
    float normalRange = max(16384.f, FirstSplit);
    [branch] if (distance > normalRange)
    {
        float2 xy = TerrainXY.SampleLevel(LinearWrap, st, 0);
        float3 macroNormal = normalize(float3(xy, sqrt(saturate(1 - dot(xy,xy)))));
        n = lerp(n, macroNormal, smoothstep(normalRange, 2.f * normalRange, distance));
    }
    // Recover some slope contrast as the layer normals fade out.
    n = normalize(float3(n.xy, n.z * lerp(.925f, 1.f, blend)));
    float coverage = albedo.a;
    // Snow follows the winning palette. Keep painted cliffs and rock
    // exposed, with the extra scatter confined to upward-facing snow.
    float snow = coverage * smoothstep(.35f, .92f, n.z);
    // The ENB exterior pass overbrightens dry paint near the native grid.
    // Fade with the actual layer textures. Keep snow and distant color fixed.
    float dry = (NoiseAndFlags & EnbMaterial) ? lerp(1.f / 1.2f, .96f, blend) : 1.f / 1.2f;
    albedo.rgb = pow(abs(albedo.rgb), lerp(dry, .86f, coverage));
    float3 rgb = lerp(albedo.rgb, float3(.84f, .89f, .94f), .018f * snow);
    uint noise = NoiseAndFlags & 0xffffu;
    // Landscape noise replaces lost detail only where the splat fades.
    [branch] if (noise && blend < 1.f)
    {
        float g = DiffuseAtlas.SampleGrad(LinearWrap, float3(uv * .0625f, noise), dx * .0625f, dy * .0625f).r;
        float multiplier = (.8333333f * g + .37f) / (.8333333f * NoiseMean + .37f);
        rgb *= lerp(1.f, clamp(multiplier, .8f, 1.2f), .35f * (1 - blend) * (1 - .75f * snow));
    }
    // Only shade the bank. Neither the underwater bed nor Skyrim's
    // independent water geometry is pushed onto a guessed plane.
    float wet = BankWetness(cell, page, local, v.world.z);
    return owner == 0xffffffffu ? v.tint * float3(.33f, .30f, .26f) :
        rgb * lerp(1.0f.xxx, float3(.87f,.91f,.94f), wet * (1 - snow));
}
