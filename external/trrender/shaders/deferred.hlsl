// deferred.hlsl - OpenRasa's deferred lighting and composite: one full-screen pass over the G-buffer (scene.hlsl / terrain.hlsl
// psGBuffer). The game lights its G-buffer with one pass per light (TRHemiLight, TRDirLight, TRPointLight / TRSpotLight /
// TRPlaneLight volumes) into a light buffer x OO_LIGHT_MULTIPLIER (0.2), then TRHDRComposite writes albedo x light x
// LIGHT_MULTIPLIER (5) + glow + the specular buffer and fogs it. This pass evaluates the same lights per pixel in one go (the
// lighting.hlsli formulas the forward path used); the placed lights come from their own volumes (lightvolume.hlsl), as the game's.
//
// Registers as scene.hlsl (SDL_gpu: fragment textures / samplers space2, fragment uniforms space3).

#include "lighting.hlsli"

cbuffer FragmentUniforms : register(b0, space3)
{
    row_major float4x4 inverseViewProjection;   // clip -> world
    float4 lightDirection;    // xyz: towards the sun
    float4 viewport;          // x 1 / width, y 1 / height, z: the game's debug display mode 3 .. 12 (0: none; psDisplayDebug)
    // The scene's LightingUniforms (Renderer.cpp), in its order.
    float4 sunFront;
    float4 sunBack;
    float4 hemiTop;
    float4 hemiBottom;
    float4 fogColour;         // rgb; w: 1 = fog on
    float4 fogRange;          // x: start distance, y: density (z / w: the forward pass's debug views, not used here)
    float4 cameraPosition;    // xyz
    float4 localCount;        // x: number of placed lights in the arrays, y: 1 = specular lighting off, z: the light list's length (every
                              // placed light: lighting.hlsli listedLights)
    float4 localPosition[MAX_LOCAL_LIGHTS];
    float4 localColour[MAX_LOCAL_LIGHTS];
    float4 localSpot[MAX_LOCAL_LIGHTS];
    float4 localSpotInner[MAX_LOCAL_LIGHTS];
    float4 localRotation[MAX_LOCAL_LIGHTS];
    row_major float4x4 shadowMatrix;
    float4 shadowParams;
    float4 shadowExtra;
    float4 extraTowards[MAX_EXTRA_DIRECTIONAL];
    float4 extraFront[MAX_EXTRA_DIRECTIONAL];
    float4 extraBack[MAX_EXTRA_DIRECTIONAL];
    float4 localShadowBase[MAX_LOCAL_LIGHTS];
    float4 forwardTowards;
    float4 forwardColour;
};

[[vk::combinedImageSampler]] Texture2D albedoBuffer : register(t0, space2);     // rgb albedo, a specular power
[[vk::combinedImageSampler]] SamplerState albedoSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D normalBuffer : register(t1, space2);     // xyz normal, w specular intensity
[[vk::combinedImageSampler]] SamplerState normalSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D glowBuffer : register(t2, space2);       // rgb glow, w 1 = lit / 0 = unlit
[[vk::combinedImageSampler]] SamplerState glowSampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D<float> depthBuffer : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState depthSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowMap : register(t4, space2);
[[vk::combinedImageSampler]] SamplerComparisonState shadowSampler : register(s4, space2);
[[vk::combinedImageSampler]] TextureCubeArray globeMaps : register(t5, space2);
[[vk::combinedImageSampler]] SamplerState globeSampler : register(s5, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowAtlas : register(t6, space2);
[[vk::combinedImageSampler]] SamplerState shadowAtlasSampler : register(s6, space2);
[[vk::combinedImageSampler]] Texture2DArray cookieMaps : register(t7, space2);
[[vk::combinedImageSampler]] SamplerState cookieSampler : register(s7, space2);
// The placed lights' light and specular, summed by their volumes (lightvolume.hlsl), after the eight; then the slot buffer. The
// ray-traced composite (build_shaders.py rtcomposite) puts them after its own samplers (PLACED_LIGHT_T ...).
#ifndef PLACED_LIGHT_T
#define PLACED_LIGHT_T t8
#define PLACED_LIGHT_S s8
#define PLACED_SPECULAR_T t9
#define PLACED_SPECULAR_S s9
#define LOCAL_SLOTS_T t10
#endif
[[vk::combinedImageSampler]] Texture2D placedLightBuffer : register(PLACED_LIGHT_T, space2);
[[vk::combinedImageSampler]] SamplerState placedLightSampler : register(PLACED_LIGHT_S, space2);
[[vk::combinedImageSampler]] Texture2D placedSpecularBuffer : register(PLACED_SPECULAR_T, space2);
[[vk::combinedImageSampler]] SamplerState placedSpecularSampler : register(PLACED_SPECULAR_S, space2);
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(LOCAL_SLOTS_T, space2);   // the ray-traced reflections' placed lights

// A triangle over the whole target (no vertex buffer: SV_VertexID 0, 1, 2).
float4 vsFullscreen(uint id : SV_VertexID) : SV_Position
{
    const float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}

// The game's debug display (/dl_show..., VisualQuality::Apply FUN_007bfd10 -> PostRender_DisplayDebug, drawn over the finished frame):
// PalUIDeferredSP_3.fxc's pixel shaders, DisplayBufferIndex = mode - 2 (disassembled 2026-11-18). The game's G-buffer is cleared to
// 0xFFFFFFFF (tabula_rasa.12.trace call 40571026): background pixels read albedo / glow / specular 1, a normal (1, 1, 1) (normalised:
// 0.789) and depth 1; its light buffers are cleared black. OpenRasa's own G-buffer is cleared to 0, so those values stand in for the
// background here. The game's normal target holds N x 0.5 + 0.5 (decoded (x - 0.5) x 2, normalised); OpenRasa's holds N.
float3 debugNormal(int2 p)
{
    if (depthBuffer.Load(int3(p, 0)) >= 1.0) return normalize(float3(1.0, 1.0, 1.0));
    return safeNormalize(normalBuffer.Load(int3(p, 0)).xyz);
}

// [3] /dl_showdepth: three triangle ramps of the stored depth (z / w): red over 0.999 .. 1 (scaled by 0.999001 - as compiled, so it
// barely shows), green over 0.99 .. 0.9999, blue over 0 .. 0.999.
float3 depthView(float d)
{
    float2 r = min(max(d.xx, float2(0.999, 0.99)), float2(2.0, 0.9999)) - float2(0.999, 0.99);
    r = r * float2(0.999001086, 101.010368) - 0.5;
    const float b = min(max(d, 0.0), 0.999) * 1.001001 - 0.5;
    return float3(1.0 - abs(2.0 * r), 1.0 - abs(2.0 * b));
}

// [7] /dl_showedges: the eight neighbours (one pixel away) in opposite pairs; a pair is an edge when the centre normal's dot products
// with the two differ by at least 0.4, or when the larger depth step of the two is at least 25 x the smaller (min 1e-5); grey = 0.25 x
// the pairs that are edges.
float edgeView(int2 p)
{
    static const int2 offsets[8] = {int2(-1, -1), int2(0, -1), int2(1, -1), int2(1, 0), int2(1, 1), int2(0, 1), int2(-1, 1), int2(-1, 0)};
    const int2 last = int2(1.0 / viewport.xy + 0.5) - 1;
    const float3 nc = debugNormal(p);
    const float dc = depthBuffer.Load(int3(p, 0));
    float nd[8], dd[8];
    [unroll] for (int k = 0; k < 8; ++k)
    {
        const int2 q = clamp(p + offsets[k], int2(0, 0), last);
        nd[k] = dot(debugNormal(q), nc);
        dd[k] = depthBuffer.Load(int3(q, 0));
    }
    float sum = 0.0;
    [unroll] for (int j = 0; j < 4; ++j)
    {
        const float normalEdge = abs(nd[j] - nd[j + 4]) - 0.4 >= 0.0 ? 1.0 : 0.0;
        const float a = abs(dd[j] - dc), b = abs(dc - dd[j + 4]);
        float mn = min(b, a);
        mn = mn - 1e-5 >= 0.0 ? mn : 1e-5;
        const float depthEdge = max(a, b) - 25.0 * mn >= 0.0 ? 1.0 : 0.0;
        sum += max(normalEdge, depthEdge);
    }
    return sum * 0.25;
}

// The placed lights, from their volumes' targets (lightvolume.hlsl; with ray tracing its rtvolume variant, which traces their shadows).
float3 placedLights(int2 p, float3 world, float3 n, float specPower)
{
    return placedLightBuffer.Load(int3(p, 0)).rgb;
}
float3 placedSpecularSum(int2 p, float3 world, float3 n, float3 v, float specPower, float specIntensity)
{
    return placedSpecularBuffer.Load(int3(p, 0)).rgb;
}

float4 psComposite(float4 position : SV_Position) : SV_Target0
{
    const float2 uv = position.xy * viewport.xy;
    const float depth = depthBuffer.SampleLevel(depthSampler, uv, 0);
    const int mode = (int)(viewport.z + 0.5);
    if (mode >= 3)
    {
        const int2 p = int2(position.xy);
        if (mode == 5) return float4(depthView(depth), 1.0);
        if (mode == 9) return float4(edgeView(p).xxx, 1.0);
        if (depth >= 1.0)
        {
            if (mode == 4) return float4(normalize(float3(1.0, 1.0, 1.0)) * 0.5 + 0.5, 1.0);
            return float4(mode >= 10 ? float3(0.0, 0.0, 0.0) : float3(1.0, 1.0, 1.0), 1.0);
        }
        const float4 ab = albedoBuffer.Load(int3(p, 0)), nb = normalBuffer.Load(int3(p, 0)), gb = glowBuffer.Load(int3(p, 0));
        if (mode == 3) return float4(saturate(ab.rgb), 1.0);
        if (mode == 4) return float4(safeNormalize(nb.xyz) * 0.5 + 0.5, 1.0);
        if (mode == 6) return float4(saturate(ab.w).xxx, 1.0);
        if (mode == 7) return float4(saturate(nb.w).xxx, 1.0);
        if (mode == 8) return float4(saturate(gb.rgb), 1.0);
    }
    else if (depth >= 1.0)
        discard;                                // background: the clear colour stays (the sky phase draws over it)
    const float4 g = glowBuffer.SampleLevel(glowSampler, uv, 0);
    if (g.w < 0.5 && mode < 10)
        return float4(g.rgb, 1.0);              // unlit pieces: shown as drawn
    const float4 a = albedoBuffer.SampleLevel(albedoSampler, uv, 0);
    const float4 nb = normalBuffer.SampleLevel(normalSampler, uv, 0);
    const float3 n = safeNormalize(nb.xyz);
    const float specPower = a.w, specIntensity = nb.w;
    const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
    const float4 h = mul(inverseViewProjection, clip);
    const float3 world = h.xyz / h.w;

    SkyLighting s;
    s.towardsLight = normalize(lightDirection.xyz);
    s.sunFront = sunFront.rgb;
    s.sunBack = sunBack.rgb;
    s.hemiTop = hemiTop.rgb;
    s.hemiBottom = hemiBottom.rgb;
    s.sunVisibility = sunShadow(shadowMap, shadowSampler, shadowMatrix, shadowParams, shadowExtra, cameraPosition.xyz, world, n);
    const float3 light = skyLight(n, s) + extraSkyLight(n, extraTowards, extraFront, extraBack, false) + placedLights(int2(position.xy), world, n, specPower);
    const float3 view = cameraPosition.xyz - world;
    float3 spec = float3(0.0, 0.0, 0.0);
    // Specular (the light passes' specular buffer, added untinted by the composite); intensity 0 = none (every term is linear in it). Off with the Specular
    // Lighting option (localCount.y).
    if (specIntensity != 0.0 && localCount.y < 0.5)
    {
        const float3 v = normalize(view);
        [unroll] for (int k = 0; k < MAX_EXTRA_DIRECTIONAL; ++k)
            if (extraTowards[k].w > 0.5)
                spec += extraFront[k].rgb * specularFactor(n, v, extraTowards[k].xyz, specPower, specIntensity);
        spec += hemiSpecular(n, v, specPower, specIntensity, hemiTop.rgb);
        spec += sunFront.rgb * specularFactor(n, v, s.towardsLight, specPower, specIntensity) * s.sunVisibility +
               placedSpecularSum(int2(position.xy), world, n, v, specPower, specIntensity);
    }
    // [8] /dl_showdifflight: the light buffer (light x OO_LIGHT_MULTIPLIER 0.2, shown x LIGHT_MULTIPLIER x OO_LIGHT_MULTIPLIER = x 1);
    // [9] /dl_showspeclight: the specular buffer; [10] /dl_showlight: both summed. The buffers hold 0 .. 1 (A2R10G10B10 / A8R8G8B8).
    if (mode == 10) return float4(saturate(light * 0.2), 1.0);
    if (mode == 11) return float4(saturate(spec), 1.0);
    if (mode == 12) return float4(saturate(saturate(light * 0.2) + saturate(spec)), 1.0);
    const float3 lit = a.rgb * light + g.rgb + spec;
    return float4(applyFog(lit, length(view), fogColour, fogRange), 1.0);
}
