// rtview.hlsl - ray tracing debug view (OPENRASA_RTVIEW=1, deferred path only): every pixel's camera ray traced against the frame's
// acceleration structure and compared with the rasterised depth, to show that the scene the rays see is the scene that is drawn.
//   green    the ray hits where the depth buffer says (shaded by distance)
//   red      drawn, but the ray hits nothing (not in the acceleration structure: skinned, translucent, still building)
//   yellow   the ray hits something nearer than the drawn surface (in the structure, not drawn there: alpha cut-outs, culled pieces)
//   magenta  the ray hits something farther than the drawn surface
//   blue     background where the ray hits something (in the structure, not drawn)
// Hits are alpha-tested as the shadow rays test them. Registers as deferred.hlsl (fragment resources space2, uniforms space3): the
// depth sampler, the ray instances t1, the acceleration structure t2, the texture table in set 4.

cbuffer FragmentUniforms : register(b0, space3)
{
    row_major float4x4 inverseViewProjection;   // clip -> world
    float4 cameraPosition;                      // xyz
    float4 viewport;                            // x 1 / width, y 1 / height
};

[[vk::combinedImageSampler]] Texture2D<float> depthBuffer : register(t0, space2);
[[vk::combinedImageSampler]] SamplerState depthSampler : register(s0, space2);
#define RAY_INSTANCES_REGISTER t1
#define RAY_SCENE_REGISTER t2
#include "rtshadows.hlsli"

float4 psRayView(float4 position : SV_Position) : SV_Target0
{
    const float2 uv = position.xy * viewport.xy;
    const float depth = depthBuffer.Load(int3(int2(position.xy), 0));
    // The pixel's direction from its far-plane point when the depth is the background, else from the drawn point.
    const float4 clip = float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth >= 1.0 ? 0.999999 : depth, 1.0);
    const float4 h = mul(inverseViewProjection, clip);
    const float3 drawn = h.xyz / h.w;
    const float3 toPoint = drawn - cameraPosition.xyz;
    const float drawnDistance = length(toPoint);

    RayDesc ray;
    ray.Origin = cameraPosition.xyz;
    ray.Direction = toPoint / drawnDistance;
    ray.TMin = 0.05;
    ray.TMax = 100000.0;
    // Hits alpha-tested as the shadow rays test them (rtshadows.hlsli).
    const float nearest = rayNearest(ray.Origin, ray.Direction, ray.TMin, ray.TMax, 0xFF & ~kRayGlowMask);
    const bool hit = nearest >= 0.0;
    const float t = hit ? nearest : 0.0;

    if (depth >= 1.0) return hit ? float4(0.1, 0.2, 1.0, 1.0) : float4(0.0, 0.0, 0.0, 1.0);
    if (!hit) return float4(1.0, 0.0, 0.0, 1.0);
    const float shade = 0.3 + 0.7 * exp(-drawnDistance / 150.0);
    const float tolerance = max(0.03, drawnDistance * 0.002);
    if (t < drawnDistance - tolerance) return float4(shade, shade, 0.0, 1.0);
    if (t > drawnDistance + tolerance) return float4(shade, 0.0, shade, 1.0);
    return float4(0.0, shade, 0.0, 1.0);
}
