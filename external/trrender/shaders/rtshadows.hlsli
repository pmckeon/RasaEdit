// rtshadows.hlsli - ray-traced shadows (OpenRasa's experimental ray tracing; off by default, /rt_shadows or OPENRASA_RTSHADOWS=1):
// the ray scene's instances, the alpha-tested occlusion test and the placed lights' shadow rays. The sun's shadow and the sky's
// occlusion are traced by rtaccum.hlsl and blended over frames; build_shaders.py patches RasaEdit's deferred.hlsl to read them and to
// send every shadowed placed light through rayLocalShadow.
//
// Not the game's look: retail's shadows are maps (the sun's covers +-35.84 m about the camera, placed lights' are 128 - 768 texels);
// here rays per pixel, everywhere in view, characters included (VulkanRenderer::skinForRays).
//
// Registers are each including shader's (RAY_INSTANCES_REGISTER, RAY_SCENE_REGISTER, RAY_FRAME_REGISTER; defaults below), space2;
// the texture table is in set 4 (binding 0 its sampler, 1 the instances' diffuse textures).

struct RayInstance
{
    uint2 vertices;     // the mesh's vertex buffer address (low, high)
    uint2 indices;      // its index buffer address
    uint texture;       // flags bit 0: the alpha-test texture's index in rayTextures
    float cut;          // flags bit 0: texels whose alpha is below this let light through (the sun shadow pass's cut-out)
    uint flags;         // bit 0 alpha test, bit 1 terrain holes (vertex alpha < 0.5 is a hole, as psShadow), bit 2 textured (texture
                        // = its diffuse texture), bit 3 terrain, bit 4 unlit
    uint hue;           // the draw's hue: r, g, b bytes, top byte the mode (0 none, 1 weighted by the texel's alpha, 2 not weighted)
    uint vertexCount;   // the vertex and index buffers' sizes: every index read is checked against them (an index beyond would read
    uint indexCount;    // from an arbitrary address through the buffer address and lose the device)
    uint glow;          // the glow map's index in rayTextures + 1 (0: none): emitted light at a hit (rtreflect rayShadeHit)
    uint pad;
};

uint64_t rayAddress(uint2 a)
{
    return (uint64_t(a.y) << 32) | uint64_t(a.x);
}

// The triangle's three vertex indices, or false when the primitive or an index lies beyond the instance's buffers.
bool rayTriangle(RayInstance r, uint primitive, out uint3 index)
{
    index = uint3(0, 0, 0);
    if (primitive * 3u + 2u >= r.indexCount)
        return false;
    index = vk::RawBufferLoad<uint3>(rayAddress(r.indices) + uint64_t(primitive) * 12u, 4);
    return all(index < r.vertexCount);
}

#ifndef RAY_INSTANCES_REGISTER
#define RAY_INSTANCES_REGISTER t13
#define RAY_SCENE_REGISTER t15
#define RAY_FRAME_REGISTER t14
#endif
StructuredBuffer<RayInstance> rayInstances : register(RAY_INSTANCES_REGISTER, space2);
RaytracingAccelerationStructure rayScene : register(RAY_SCENE_REGISTER, space2);
#ifdef RAY_FRAME_REGISTER
// The lighting pass's per-frame data (VulkanRenderer::uploadRayInfos): [0] x ray shadows on, y reflections on (rtreflect.hlsli).
StructuredBuffer<float4> rayFrameData : register(RAY_FRAME_REGISTER, space2);
bool rayShadowsOn() { return rayFrameData[0].x > 0.5; }
bool rayReflectionsOn() { return rayFrameData[0].y > 0.5; }
// The ray tracing quality's reductions ([177].z, VulkanRenderer::setRayQuality): 0 high, 1 medium, 2 low. Medium: one ray over a
// blurred reflection's cone, the bounce out to 60 m (rtaccum.hlsli); low also: no glow along reflection rays, blurred reflections and
// the glow lights traced on half the pixels a frame (a checkerboard; the others keep their history), the bounce out to 30 m. The sun's
// rays are the same at every level.
uint rayReduction() { return uint(clamp(rayFrameData[177].z, 0.0, 2.0) + 0.5); }
#else
uint rayReduction() { return 0u; }
#endif
// Diagnostic (OPENRASA_RTALPHADEBUG=3, rayFrameData[35].y 3): every instance traced as opaque - no candidates come back to the shader,
// cut-outs and terrain holes block. For timing the alpha test's share of a ray's cost; the picture is wrong.
uint rayDebugFlags()
{
#ifdef RAY_FRAME_REGISTER
    return rayFrameData[35].y > 2.5 ? RAY_FLAG_FORCE_OPAQUE : RAY_FLAG_NONE;
#else
    return RAY_FLAG_NONE;
#endif
}
[[vk::binding(0, 4)]] SamplerState rayTextureSampler;
[[vk::binding(1, 4)]] Texture2D rayTextures[];

// MeshVertex (Renderer.h): position 0, normal 12, colour 24 (RGBA8), uv 28, ... 84 bytes.
static const uint kRayVertexStride = 84u;
static const uint kRayColourOffset = 24u;
static const uint kRayUvOffset = 28u;
// Instance masks (VulkanRenderer::buildRayScene): 1 opaque, 2 alpha-tested, 4 terrain, 8 sun shadow casters out of view; 16 drawn but
// casting no shadow (not lit, or a class that casts none); 32 additive pieces; 64 lava (an emitter for the bounce and reflection rays).
static const uint kRayShadowMask = 0x0Fu;
// 32: additive pieces (light only - reflections add them up along the ray, nothing is blocked by them).
static const uint kRayGlowMask = 0x20u;
// False while rtaccum.hlsli shades a bounce hit: placed lights' shadow rays (lighting.hlsli, patched) are left out there.
static bool rayLocalShadowRays = true;
// What emitted light (lava, glow maps) counts for at a hit: 1 as seen (reflections); the bounce sets 8 (rtaccum.hlsli).
static float rayEmissiveScale = 1.0;


// A candidate on a non-opaque instance: does it block? Terrain holes and alpha cut-outs (mip 0: no derivatives here) let light through.
bool rayCandidateBlocks(uint instance, uint primitive, float2 barycentrics)
{
    const RayInstance r = rayInstances[instance];
    uint3 index;
    if (!rayTriangle(r, primitive, index))
        return false;
    const uint64_t v = rayAddress(r.vertices);
    const float3 w = float3(1.0 - barycentrics.x - barycentrics.y, barycentrics.x, barycentrics.y);
    if (r.flags & 2u)
    {
        const float a0 = float(vk::RawBufferLoad<uint>(v + uint64_t(index.x * kRayVertexStride + kRayColourOffset), 4) >> 24);
        const float a1 = float(vk::RawBufferLoad<uint>(v + uint64_t(index.y * kRayVertexStride + kRayColourOffset), 4) >> 24);
        const float a2 = float(vk::RawBufferLoad<uint>(v + uint64_t(index.z * kRayVertexStride + kRayColourOffset), 4) >> 24);
        if (dot(w, float3(a0, a1, a2)) < 127.5)
            return false;
    }
    if (r.flags & 1u)
    {
#ifdef RAY_FRAME_REGISTER
        if (rayFrameData[35].y > 0.5)
            return rayFrameData[35].y > 1.5;
#endif
        const float2 uv0 = vk::RawBufferLoad<float2>(v + uint64_t(index.x * kRayVertexStride + kRayUvOffset), 4);
        const float2 uv1 = vk::RawBufferLoad<float2>(v + uint64_t(index.y * kRayVertexStride + kRayUvOffset), 4);
        const float2 uv2 = vk::RawBufferLoad<float2>(v + uint64_t(index.z * kRayVertexStride + kRayUvOffset), 4);
        const float2 uv = uv0 * w.x + uv1 * w.y + uv2 * w.z;
        if (rayTextures[NonUniformResourceIndex(r.texture)].SampleLevel(rayTextureSampler, uv, 0).a < r.cut)
            return false;
    }
    return true;
}

// 1 when something lies along the ray between tMin and tMax. cullFront: as the placed-light shadow maps, which cull back faces
// (PalGlobalEffect's CCW) of single-sided casters - for a ray going towards the light, the face that looks at the light is the one
// it meets from behind, so front faces (as the camera sees them: rayNearest) are skipped. The sun's map draws both faces.
float rayOccluded(float3 origin, float3 direction, float tMin, float tMax, bool cullFront)
{
    if (tMax <= tMin)
        return 0.0;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = tMin;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(rayScene, (cullFront ? RAY_FLAG_CULL_FRONT_FACING_TRIANGLES : RAY_FLAG_NONE) | rayDebugFlags(), kRayShadowMask, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            rayCandidateBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? 1.0 : 0.0;
}

// The nearest hit along the ray with the same alpha test (the ray view): its distance, or -1 for none.
float rayNearest(float3 origin, float3 direction, float tMin, float tMax, uint mask)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = tMin;
    ray.TMax = tMax;
    // As the rasterised view: back faces of single-sided instances are skipped (two-sided ones have culling off).
    RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(rayScene, rayDebugFlags(), mask, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            rayCandidateBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    return q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() : -1.0;
}

// Interleaved gradient noise (Jimenez 2014): a per-pixel value in 0..1 that turns the sample patterns from pixel to pixel.
float rayPixelNoise(float2 pixel)
{
    return frac(52.9829189 * frac(dot(pixel, float2(0.06711056, 0.00583715))));
}

// A placed light with a shadow (the game's selection - lighting.hlsli localShadowOf): spot and point lights towards the light, stopping
// short of it by its map's near plane (0.5 m spots, 0.05 m points: the lamp's own model stays out, as in its map); plane lights along
// their axis (view = the light-view z row) back to the light's plane. opacity = the slot's params.z.
//
// The receiver end as the maps' depth bias (lighting.hlsli localShadow / cubeShadow): a map ignores occluders less than the bias in
// front of the receiver - spots clamp(0.05 depth, 0.035, 3) (the slot's bias xyz), planes clamp(0.02 x camera view depth, 0.065, 3),
// points clamp(0.05 m, 0.8, 5) (m = the cube face's depth) - so the ray stops that far short of the receiver (the bias along the
// view's axis turned into a distance along the ray). Without it a surface shadowed itself wherever its depth-buffer position lay a
// little inside its own mesh (hatched black on crate sides and rocks next to a lamp) and nothing in contact cast a shadow the game draws.
float rayLocalShadow(float3 world, float3 lightPosition, float4 view, float4 params, float4 bias, float4 camera, bool cube, bool plane)
{
    float3 direction;
    float distance;
    float nearPlane;
    float receiverBias;
    if (plane)
    {
        const float len = max(length(view.xyz), 1e-6);
        direction = -view.xyz / len;
        distance = (dot(view.xyz, world) + view.w) / len;
        nearPlane = 0.05;
        receiverBias = clamp(0.02 * (dot(camera.xyz, world) + camera.w), 0.065, 3.0);
    }
    else
    {
        const float3 d = lightPosition - world;
        distance = length(d);
        direction = d / max(distance, 1e-6);
        nearPlane = cube ? 0.05 : 0.5;
        if (cube)
        {
            const float m = max(abs(d.x), max(abs(d.y), abs(d.z)));
            receiverBias = clamp(0.05 * m, 0.8, 5.0) * distance / max(m, 1e-4);
        }
        else
        {
            const float depth = max(dot(view.xyz, world) + view.w, 1e-4);
            receiverBias = clamp(bias.x * depth, bias.y, bias.z) * distance / depth;
        }
    }
    // localShadowOf has no normal: the origin is the receiver, the ray starts the bias towards the light.
    const float occluded = rayOccluded(world, direction, receiverBias, distance - nearPlane, true);
    return 1.0 - params.z * occluded;
}
