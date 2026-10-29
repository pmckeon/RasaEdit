// deferred.hlsl - OpenRasa's deferred lighting and composite: one full-screen pass over the G-buffer (scene.hlsl / terrain.hlsl
// psGBuffer). The game lights its G-buffer with one pass per light (TRHemiLight, TRDirLight, TRPointLight / TRSpotLight /
// TRPlaneLight volumes) into a light buffer x OO_LIGHT_MULTIPLIER (0.2), then TRHDRComposite writes albedo x light x
// LIGHT_MULTIPLIER (5) + glow + the specular buffer and fogs it. This pass evaluates the same lights per pixel in one go (the
// lighting.hlsli formulas the forward path used), so the picture equals the forward one; separate light-volume passes are not done.
//
// Registers as scene.hlsl (SDL_gpu: fragment textures / samplers space2, fragment uniforms space3).

#include "lighting.hlsli"

cbuffer FragmentUniforms : register(b0, space3)
{
    row_major float4x4 inverseViewProjection;   // clip -> world
    float4 lightDirection;    // xyz: towards the sun
    float4 viewport;          // x 1 / width, y 1 / height
    // The scene's LightingUniforms (Renderer.cpp), in its order.
    float4 sunFront;
    float4 sunBack;
    float4 hemiTop;
    float4 hemiBottom;
    float4 fogColour;         // rgb; w: 1 = fog on
    float4 fogRange;          // x: start distance, y: density, z: 1 = light-buffer debug view, w: 2 normals / 3 spec intensity / 4 albedo / 5 spec power
    float4 cameraPosition;    // xyz
    float4 localCount;        // x: number of placed lights, y: 1 = specular lighting off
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
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(t8, space2);

// A triangle over the whole target (no vertex buffer: SV_VertexID 0, 1, 2).
float4 vsFullscreen(uint id : SV_VertexID) : SV_Position
{
    const float2 p = float2((id << 1) & 2, id & 2);
    return float4(p.x * 2.0 - 1.0, 1.0 - p.y * 2.0, 0.0, 1.0);
}

float4 psComposite(float4 position : SV_Position) : SV_Target0
{
    const float2 uv = position.xy * viewport.xy;
    const float depth = depthBuffer.SampleLevel(depthSampler, uv, 0);
    if (depth >= 1.0)
    {
        // The G-buffer views show the G-buffer alone (the game's PostRender_DisplayDebug, drawn over the finished frame): the background
        // is the G-buffer's clear - every target cleared to 0xFFFFFFFF (tabula_rasa.12.trace call 40571026) -, a normal of (1, 1, 1)
        // shown normalised (0.789: the retail /dl_shownormals background, 2026-10-29); albedo and specular white (UNVERIFIED).
        if (fogRange.w > 1.5)
            return float4(fogRange.w < 2.5 ? (normalize(float3(1.0, 1.0, 1.0)) * 0.5 + 0.5) : float3(1.0, 1.0, 1.0), 1.0);
        discard;                                // background: the clear colour stays (the sky phase draws over it)
    }
    const float4 g = glowBuffer.SampleLevel(glowSampler, uv, 0);
    if (g.w < 0.5)
        return float4(g.rgb, 1.0);              // unlit pieces: shown as drawn
    const float4 a = albedoBuffer.SampleLevel(albedoSampler, uv, 0);
    const float4 nb = normalBuffer.SampleLevel(normalSampler, uv, 0);
    const float3 n = normalize(nb.xyz);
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
    const float3 light = skyLight(n, s) + extraSkyLight(n, extraTowards, extraFront, extraBack, false) + localLights(world, n, (int)localCount.x, localPosition, localColour, localSpot, localSpotInner, localRotation, globeMaps, globeSampler, cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, localShadowBase, specPower);
    if (fogRange.z > 0.5)
        return float4(light * 0.2, 1.0);       // the game's light buffer (x OO_LIGHT_MULTIPLIER), as /dl_showlight shows it
    if (fogRange.w > 1.5)
    {
        if (fogRange.w < 2.5)
            return float4(n * 0.5 + 0.5, 1.0);
        if (fogRange.w > 4.5)
            return float4(specPower.xxx, 1.0);
        if (fogRange.w > 3.5)
            return float4(saturate(a.rgb), 1.0);
        return float4(specIntensity.xxx, 1.0);
    }
    const float3 view = cameraPosition.xyz - world;
    float3 lit = a.rgb * light + g.rgb;
    // Specular (the light passes' specular buffer, added untinted by the composite); intensity 0 = none (every term is linear in it). Off with the Specular
    // Lighting option (localCount.y).
    if (specIntensity != 0.0 && localCount.y < 0.5)
    {
        const float3 v = normalize(view);
        [unroll] for (int k = 0; k < MAX_EXTRA_DIRECTIONAL; ++k)
            if (extraTowards[k].w > 0.5)
                lit += extraFront[k].rgb * specularFactor(n, v, extraTowards[k].xyz, specPower, specIntensity);
        lit += hemiSpecular(n, v, specPower, specIntensity, hemiTop.rgb);
        lit += sunFront.rgb * specularFactor(n, v, s.towardsLight, specPower, specIntensity) * s.sunVisibility +
               localSpecular(world, n, v, specPower, specIntensity, (int)localCount.x, localPosition, localColour, localSpot, localSpotInner, localRotation, shadowAtlas, localShadowSlots, localShadowBase);
    }
    return float4(applyFog(lit, length(view), fogColour, fogRange), 1.0);
}
