// lightvolume.hlsl - the placed lights of OpenRasa's deferred path, one volume each, as the game lights its G-buffer: TRPointLight /
// TRSpotLight / TRPlaneLight each draw their light's volume (a sphere x the range, a 10-sided cone, a box) over the G-buffer and add the
// light into the light buffer and its specular into the specular buffer; TRHDRComposite then reads both (deferred.hlsl). A light costs
// the pixels its volume covers. VulkanRenderer::recordLightVolumes draws a sphere (points; planes by their half diagonal) or a cone
// (spots) per light of the list, back faces only and without a depth test (the volume's far side covers every pixel it can light,
// whether the camera is inside or not), adding (ONE / ONE) into two RGBA16F targets: rgb the light, rgb the specular. The game's light
// buffer holds light x OO_LIGHT_MULTIPLIER (0.2) in A2R10G10B10; these hold the light as is (the composite's formula takes it so).
//
// Registers as deferred.hlsl's composite (fragment textures / samplers space2, fragment uniforms space3; vertex uniforms space1). With ray
// tracing build_shaders.py makes rtvolume: lighting.hlsli patched to trace the placed lights' shadows (rtshadows.hlsli), the slot buffer,
// ray instances and frame data at t8 - t10, the scene t11, the texture table in set 4.

#include "lighting.hlsli"

cbuffer VolumeVertexUniforms : register(b0, space1)
{
    row_major float4x4 objectToClip;   // the volume mesh (unit sphere / cone) to the view's clip space
};

// z held at the far plane at most: a volume's far side past it (a wide spot's bound reaches far beyond the view) would otherwise be clipped
// away and the light lost wherever it lies - the rasteriser's depth clamp is not relied on. x, y and w are kept, so the coverage is the
// volume's. (Near-plane clipping is left as it is: a camera inside a light's bound gets a full-screen triangle instead.)
float4 vsVolume(float3 position : TEXCOORD0) : SV_Position
{
    float4 clip = mul(objectToClip, float4(position, 1.0));
    if (clip.w > 0.0)
        clip.z = min(clip.z, clip.w);
    return clip;
}

cbuffer VolumeFragmentUniforms : register(b0, space3)
{
    row_major float4x4 inverseViewProjection;   // clip -> world
    float4 viewport;                            // x 1 / width, y 1 / height
    float4 cameraPosition;                      // xyz; w: 1 = specular lighting off
    float4 lightIndex;                          // x: the light's entry in the slot buffer's light list
};

[[vk::combinedImageSampler]] Texture2D albedoBuffer : register(t0, space2);     // rgb albedo, a specular power
[[vk::combinedImageSampler]] SamplerState albedoSampler : register(s0, space2);
[[vk::combinedImageSampler]] Texture2D normalBuffer : register(t1, space2);     // xyz normal, w specular intensity
[[vk::combinedImageSampler]] SamplerState normalSampler : register(s1, space2);
[[vk::combinedImageSampler]] Texture2D glowBuffer : register(t2, space2);       // rgb glow, w 1 = lit / 0 = unlit
[[vk::combinedImageSampler]] SamplerState glowSampler : register(s2, space2);
[[vk::combinedImageSampler]] Texture2D<float> depthBuffer : register(t3, space2);
[[vk::combinedImageSampler]] SamplerState depthSampler : register(s3, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowMap : register(t4, space2);   // the sun's (the composite's slot; not read here)
[[vk::combinedImageSampler]] SamplerComparisonState shadowSampler : register(s4, space2);
[[vk::combinedImageSampler]] TextureCubeArray globeMaps : register(t5, space2);
[[vk::combinedImageSampler]] SamplerState globeSampler : register(s5, space2);
[[vk::combinedImageSampler]] Texture2D<float> shadowAtlas : register(t6, space2);
[[vk::combinedImageSampler]] SamplerState shadowAtlasSampler : register(s6, space2);
[[vk::combinedImageSampler]] Texture2DArray cookieMaps : register(t7, space2);
[[vk::combinedImageSampler]] SamplerState cookieSampler : register(s7, space2);
#ifndef VOLUME_SLOTS_T
#define VOLUME_SLOTS_T t8
#endif
StructuredBuffer<LocalShadowSlot> localShadowSlots : register(VOLUME_SLOTS_T, space2);

struct VolumeOutput
{
    float4 light : SV_Target0;
    float4 specular : SV_Target1;
};

VolumeOutput psVolume(float4 position : SV_Position)
{
    const int3 p = int3(position.xy, 0);
    const float depth = depthBuffer.Load(p);
    if (depth >= 1.0)
        discard;                                // background
    if (glowBuffer.Load(p).w < 0.5)
        discard;                                // unlit pieces (the composite shows them as drawn)
    const float2 uv = position.xy * viewport.xy;
    const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0);
    const float4 h = mul(inverseViewProjection, clip);
    const float3 world = h.xyz / h.w;
    const LocalShadowSlot e = localShadowSlots[LOCAL_LIGHT_LIST + uint(lightIndex.x + 0.5)];
    if (listedLightOut(e, world))
        discard;
    const float4 a = albedoBuffer.Load(p);
    const float4 nb = normalBuffer.Load(p);
    const float3 n = safeNormalize(nb.xyz);
    const float specPower = a.w, specIntensity = nb.w;
    VolumeOutput o;
    o.light = float4(listedLight(world, n, e, globeMaps, globeSampler, cookieMaps, cookieSampler, shadowAtlas, localShadowSlots, specPower), 0.0);
    o.specular = float4(0.0, 0.0, 0.0, 0.0);
    if (specIntensity != 0.0 && cameraPosition.w < 0.5)
        o.specular.rgb = placedSpecular(world, n, normalize(cameraPosition.xyz - world), specPower, specIntensity, e.matrix[0], e.matrix[1],
                                        e.matrix[2], e.matrix[3], e.rect, e.params, globeMaps, globeSampler, cookieMaps, cookieSampler,
                                        shadowAtlas, localShadowSlots);
    return o;
}
