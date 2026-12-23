// terrain.hlsl - blended terrain layers for the 3D viewport.
//
// Every terrain sample has four (layer index, relative opacity) pairs. They arrive as two RGBA8 textures with
// one texel per sample (read with a point sampler); relative opacity is the client's alpha-mask value
// (tr::slotRelativeOpacity). For each pixel the four surrounding samples are summed by relative opacity - the game
// adds one pass per layer, texture x mask, and leaves what no layer covers black - then interpolated
// bilinearly (the game's masks are filtered textures at one texel per sample). Layers live in one texture array
// and are projected tri-planar with the game's hard switch by normal (TRTerrain shader:
// |n.x| > 0.5 -> X-facing, else |n.z| > 0.5 -> Z-facing, else top-down), scaled by each layer's
// scale (TextureLayer::m_fScale: metres per repeat). Registers as in scene.hlsl; lighting and fog as in lighting.hlsli.

#include "lighting.hlsli"

cbuffer VertexUniforms : register(b0, space1)
{
    row_major float4x4 viewProjection;
    row_major float4x4 model;
};

#ifdef TERRAIN_GBUFFER
// TERRAIN_GBUFFER (psGBuffer, OpenRasa's deferred G-buffer pass): the layer inputs only; the lighting is the composite's.
cbuffer FragmentUniforms : register(b0, space3)
{
    float4 grid;              // x: world x of sample column 0, y: world z of sample row 0, z: 1 / spacing
    float4 gridSize;          // x: columns, y: rows, z: 1 / columns, w: 1 / rows
    float4 scales[32];       // metres per repeat for layers 0..127 (four per entry)
    float4 mode;              // x: 1 = Terrain_Deferred_NormalGlowSpec (TechniqueMode 1: render bit 16 on a deferred frame)
};

[[vk::combinedImageSampler]] Texture2DArray layerTextures : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState layerSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D layerIndices : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState indexSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D layerRelativeOpacities : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState relativeOpacitySampler : register(s2, space2);
// NormalGlowSpec only: each layer's normal map (texlayers.tab v4, else normal_standin_terrain.dds; alpha = spec power) and extra
// map (else default_black.dds; rgb = glow, alpha = spec intensity), in the layer array's order.
[[vk::combinedImageSampler]] Texture2DArray layerNormals : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState layerNormalSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2DArray layerGlows : register(t4, space2);
[[vk::combinedImageSampler]] SamplerState layerGlowSampler : register(s4, space2);
#else
cbuffer FragmentUniforms : register(b0, space3)
{
    float4 grid;              // x: world x of sample column 0, y: world z of sample row 0, z: 1 / spacing
    float4 gridSize;          // x: columns, y: rows, z: 1 / columns, w: 1 / rows
    float4 lightDirection;    // xyz: towards the light
    float4 sunFront;
    float4 sunBack;
    float4 hemiTop;
    float4 hemiBottom;
    float4 fogColour;         // rgb; w: 1 = fog on
    float4 fogRange;          // x: start distance, y: density, z: 1 = light-buffer debug view
    float4 cameraPosition;    // xyz
    float4 localCount;        // x: number of placed lights
    float4 localPosition[MAX_LOCAL_LIGHTS];
    float4 localColour[MAX_LOCAL_LIGHTS];
    float4 localSpot[MAX_LOCAL_LIGHTS];
    float4 localSpotInner[MAX_LOCAL_LIGHTS];
    float4 localRotation[MAX_LOCAL_LIGHTS];
    row_major float4x4 shadowMatrix;   // world -> sun shadow map clip space
    float4 shadowParams;              // x: 1 = sun shadows on, y: opacity, z: 1 / map size, w: g_ShadowSoftness
    float4 shadowExtra;               // xyz: camera forward (view depth for the bias), w: shadow-map depth units per metre
    float4 extraTowards[MAX_EXTRA_DIRECTIONAL];   // further directional sky lights: towards the light, w = 1 in use
    float4 extraFront[MAX_EXTRA_DIRECTIONAL];
    float4 extraBack[MAX_EXTRA_DIRECTIONAL];
    float4 localShadowBase[MAX_LOCAL_LIGHTS];   // x first shadow view + 1, y view count, z shadow-light index
    float4 forwardTowards;    // forward pieces' directional light (the engine's CombinedDirLight): towards it
    float4 forwardColour;
    float4 scales[32];       // metres per repeat for layers 0..127 (four per entry)
};

[[vk::combinedImageSampler]] Texture2DArray layerTextures : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState layerSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D layerIndices : register(t1, space2);
[[vk::combinedImageSampler]] SamplerState indexSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D layerRelativeOpacities : register(t2, space2);
[[vk::combinedImageSampler]] SamplerState relativeOpacitySampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowMap : register(t3, space2);
[[vk::combinedImageSampler]] TextureCubeArray globeMaps : register(t4, space2);
[[vk::combinedImageSampler]] SamplerState globeSampler : register(s4, space2);
[[vk::combinedImageSampler]] SamplerComparisonState shadowSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowAtlas : register(t5, space2);      // placed-light shadow maps (point, clamp)
[[vk::combinedImageSampler]] SamplerState shadowAtlasSampler : register(s5, space2);
[[vk::combinedImageSampler]] Texture2DArray cookieMaps : register(t6, space2);         // spot lights' 2D globe maps
[[vk::combinedImageSampler]] SamplerState cookieSampler : register(s6, space2);
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t7, space2);    // placed-light shadow slots (after the 7 samplers)
#endif

struct VertexInput
{
    float3 position : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float4 colour   : TEXCOORD2;
    float2 uv       : TEXCOORD3;
    float2 uv1      : TEXCOORD4;      // unused (shared vertex layout)
};

struct VertexOutput
{
    float4 position : SV_Position;
    float3 world    : TEXCOORD0;
    float3 normal   : TEXCOORD1;
    float  solid    : TEXCOORD2;      // the sample's flag 0 (1 = terrain, 0 = hole), interpolated
    float3 basis0   : TEXCOORD3;      // vsTerrainDeferredHigh's oT4 / oT5 / oT6: the rows that turn a layer normal-map texel
    float3 basis1   : TEXCOORD4;      // (.xzy x 2 - 1) into the world (read by psGBuffer's NormalGlowSpec path only)
    float3 basis2   : TEXCOORD5;
};

VertexOutput vsMain(VertexInput input)
{
    VertexOutput output;
    const float4 world = mul(model, float4(input.position, 1.0));
    output.position = mul(viewProjection, world);
    output.world = world.xyz;
    output.normal = mul((float3x3)model, input.normal);
    output.solid = input.colour.a;
    // TRTerrainClientSP_3.fxc vsTerrainDeferredHigh, instruction for instruction (c11 = (1, 0, 0.5, 0.99), N = the vertex normal):
    // with k = (N.y < 0.99), s = rsq(N.x^2 + N.y^2) and B = normalize(s (N.x N.z, N.y N.z, -(N.x^2 + N.y^2))) the rows are
    // (lerp(1, B.x, k), N.x, -k N.y s), (k B.y, N.y, k N.x s), (k B.z, N.z, 1 - k) - map red -> B, blue -> N, green -> (-N.y, N.x, 0) s;
    // near-vertical normals take (1, 0, 0) and (0, 0, 1). The game's rsq of 0 (N along z, k 1) gives infinities; clamped here.
    const float3 N = input.normal;
    const float k = N.y < 0.99 ? 1.0 : 0.0;
    const float s = rsqrt(max(N.x * N.x + N.y * N.y, 1e-20));
    const float3 B = normalize(float3(N.x * s * N.z, N.y * s * N.z, -(N.y * N.y + N.x * N.x) * s));
    output.basis0 = float3(k * (B.x - 1.0) + 1.0, N.x, k * (-N.y * s));
    output.basis1 = float3(k * B.y, N.y, k * N.x * s);
    output.basis2 = float3(k * B.z, N.z, 1.0 - k);
    return output;
}

float layerScale(uint layer)
{
    const float4 entry = scales[layer >> 2];
    const uint lane = layer & 3;
    const float t = lane == 0 ? entry.x : lane == 1 ? entry.y : lane == 2 ? entry.z : entry.w;
    return max(t, 0.01);
}

// The terrain's G-buffer values: the layers summed (the game's per-layer additive passes over the base mask) and the
// geometric normal; holes (the filtered base mask under 0.5) are cut.
// NormalGlowSpec sums (psTerrainDeferredHigh, one additive pass per layer, each value x the layer's mask): the encoded normal
// (world x 0.5 + 0.5), the glow rgb, spec power (normal map alpha) and spec intensity (extra map alpha).
struct HighSums
{
    float3 encodedNormal;
    float3 glow;
    float specPower;
    float specIntensity;
};

float3 terrainAlbedo(VertexOutput input, out float3 n, bool high, out HighSums h)
{
    h.encodedNormal = float3(0, 0, 0);
    h.glow = float3(0, 0, 0);
    h.specPower = 0.0;
    h.specIntensity = 0.0;
    n = normalize(input.normal);
    const float3 an = abs(n);
    // Tri-planar projection chosen once per pixel; gradients taken outside the loops.
    // The game's layer coordinates are position x gLayMat = scale(1/t, 1/t, -1/t) (FUN_007423f0; TRTerrainClient vertex
    // shader: oT3 = v0 x gLayMat), i.e. z mirrored, sampled as .xz (top), .zy (X-facing), .xy (Z-facing).
    const float3 layerPosition = float3(input.world.x, input.world.y, -input.world.z);
    const float2 projected = an.x > 0.5 ? layerPosition.zy : (an.z > 0.5 ? layerPosition.xy : layerPosition.xz);
    const float2 dx = ddx(projected), dy = ddy(projected);

    const float2 g = float2((input.world.x - grid.x) * grid.z, (input.world.z - grid.y) * grid.z);
    const float2 cell = floor(g);
    const float2 f = g - cell;
    float3 colour = float3(0, 0, 0);
    float baseMask = 0.0;
    float unwalkableMask = 0.0;
    [unroll] for (uint corner = 0; corner < 4; ++corner)
    {
        const float2 offset = float2(corner & 1, corner >> 1);
        const float2 sampleIndex = cell + offset;
        const bool inside = all(sampleIndex >= 0.0) && all(sampleIndex <= gridSize.xy - 1.0);
        const float2 sampleUv = (clamp(sampleIndex, float2(0, 0), gridSize.xy - 1) + 0.5) * gridSize.zw;
        // round(), not + 0.5 and a uint cast: DXC folded float(uint(x + 0.5)) to x + 0.5, and the array slice selection
        // rounds that (index 13 drew slice 14, measured on Vulkan and D3D12).
        float4 indices = round(layerIndices.SampleLevel(indexSampler, sampleUv, 0) * 255.0);
        const float4 relativeOpacities = layerRelativeOpacities.SampleLevel(relativeOpacitySampler, sampleUv, 0);
        const float bilinear = (offset.x > 0.5 ? f.x : 1.0 - f.x) * (offset.y > 0.5 ? f.y : 1.0 - f.y);
        // The base mask (TRTerrainClient SetZBufferAndFog texkills where it is under 0.5): 1 where the sample exists - its flag 0
        // set, inside the terrain - filtered like the game's one-texel-per-sample alpha mask. Bit 7 of the first index = no sample.
        const bool hole = indices.x >= 127.5;
        indices.x -= hole ? 128.0 : 0.0;
        baseMask += (inside && !hole) ? bilinear : 0.0;
        // Bit 7 of the second index: the editor's walkable-mask view, set only while it is shown (SceneView::showWalkableMask).
        const bool unwalkable = indices.y >= 127.5;
        indices.y -= unwalkable ? 128.0 : 0.0;
        unwalkableMask += (inside && unwalkable) ? bilinear : 0.0;
        [unroll] for (uint slot = 0; slot < 4; ++slot)
        {
            const uint layer = (uint)indices[slot];
            const float inverseScale = 1.0 / layerScale(layer);
            const float3 texel = layerTextures.SampleGrad(layerSampler, float3(projected * inverseScale, layer), dx * inverseScale, dy * inverseScale).rgb;
            const float relativeOpacity = relativeOpacities[slot] * bilinear;
            colour += texel * relativeOpacity;
#ifdef TERRAIN_GBUFFER
            if (high)
            {
                const float4 nt = layerNormals.SampleGrad(layerNormalSampler, float3(projected * inverseScale, layer), dx * inverseScale, dy * inverseScale);
                const float4 gt = layerGlows.SampleGrad(layerGlowSampler, float3(projected * inverseScale, layer), dx * inverseScale, dy * inverseScale);
                const float3 m = nt.xzy * 2.0 - 1.0;
                const float3 world = float3(dot(m, input.basis0), dot(m, input.basis1), dot(m, input.basis2));
                h.encodedNormal += (world * 0.5 + 0.5) * relativeOpacity;
                h.glow += gt.rgb * relativeOpacity;
                h.specPower += nt.a * relativeOpacity;
                h.specIntensity += gt.a * relativeOpacity;
            }
#endif
        }
    }
    // Terrain holes: TRTerrainClient's SetZBufferAndFog pass texkills where the base mask is under 0.5 (per pixel, whatever
    // the mesh: the game's terrain mesh is a variance quadtree whose triangles span many samples).
    if (baseMask < 0.5)
        discard;
    // Unwalkable samples tinted magenta (the Molder's colour, 0x800080), half way - filtered like the base mask.
    return lerp(colour, float3(0.5, 0.0, 0.5), 0.6 * saturate(unwalkableMask));
}

#ifndef TERRAIN_GBUFFER
float4 psMain(VertexOutput input) : SV_Target0
{
    float3 n;
    HighSums h;
    const float3 colour = terrainAlbedo(input, n, false, h);
    SkyLighting s;
    s.towardsLight = normalize(lightDirection.xyz);
    s.sunFront = sunFront.rgb;
    s.sunBack = sunBack.rgb;
    s.hemiTop = hemiTop.rgb;
    s.hemiBottom = hemiBottom.rgb;
    s.sunVisibility = sunShadow(shadowMap, shadowSampler, shadowMatrix, shadowParams, shadowExtra, cameraPosition.xyz, input.world, n);
    const float3 light = skyLight(n, s) + extraSkyLight(n, extraTowards, extraFront, extraBack, false) + localLights(input.world, n, (int)localCount.x, localPosition, localColour, localSpot, localSpotInner, localRotation, globeMaps, globeSampler, cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, localShadowBase, 0.0);
    if (fogRange.w > 1.5)
        return float4(fogRange.w < 2.5 ? n * 0.5 + 0.5 : (fogRange.w > 3.5 && fogRange.w < 4.5) ? saturate(colour) : float3(0, 0, 0), 1.0);   // normals / spec / albedo views (terrain has no spec: 0; spec power view 5 too)
    if (fogRange.z > 0.5)
        return float4(light * 0.2, 1.0);       // the game's light buffer (x OO_LIGHT_MULTIPLIER), as /dl_showlight shows it
    const float3 lit = colour * light;
    return float4(applyFog(lit, length(cameraPosition.xyz - input.world), fogColour, fogRange), 1.0);
}
#else
struct GBufferOutput
{
    float4 albedo : SV_Target0;
    float4 normal : SV_Target1;
    float4 glow   : SV_Target2;
};

// Terrain in the G-buffer (scene.hlsl psGBuffer's targets). Terrain_Deferred (TechniqueMode 0, the game's normal case): no specular,
// no glow, the vertex normal (psTerrainDeferredPassZeroLow writes it; the layer pass writes only RT0's rgb). NormalGlowSpec (mode 1:
// the view in deferred mode and render bit 16 - only /dl_hqt sets it, at quality level 6; TerrainVisualizerClient::Submit 0x0072a7b0):
// pass zero writes 0 to every target, each layer pass adds its values x relative opacity to RT0 - 2 (8-bit targets: the sums saturate).
GBufferOutput psGBuffer(VertexOutput input)
{
    GBufferOutput o;
    float3 n;
    HighSums h;
    const bool high = mode.x > 0.5;
    const float3 albedo = terrainAlbedo(input, n, high, h);
    if (high)
    {
        o.albedo = float4(albedo, saturate(h.specPower));
        o.normal = float4(saturate(h.encodedNormal) * 2.0 - 1.0, saturate(h.specIntensity));
        o.glow = float4(saturate(h.glow), 1.0);
        return o;
    }
    o.albedo = float4(albedo, 0.0);
    o.normal = float4(n, 0.0);
    o.glow = float4(0, 0, 0, 1);
    return o;
}
#endif
