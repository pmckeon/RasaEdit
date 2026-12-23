// rtreflect.hlsli - ray-traced reflections for the deferred lighting pass (OpenRasa's experimental ray tracing; off by default,
// /rt_reflections or OPENRASA_RTREFLECTIONS=1). build_shaders.py includes it into RasaEdit's deferred.hlsl right before psComposite
// (so the lighting uniforms and lighting.hlsli are in scope) and patches the composite to add rayReflection.
//
// Not the game's look. The game mirrors the region's environment cube on Pal*Env* materials (by the gloss map's blue) and TR materials
// with an environment mode (by detail / diffuse alpha x MatSpecular.z), baked into the G-buffer albedo and then lit like the rest of
// the surface. With reflections on, the G-buffer variant (scene.hlsl patched by build_shaders.py) leaves the cube out and stores that
// weight in the glow target's alpha (1 + weight); here one mirror ray per pixel shows what is really there, shaded at the hit: its
// texture x vertex colour x 2 (terrain: its layers), lit by the sky lights (sun with a shadow ray), the extra directional lights and
// the placed lights, fogged over the reflected distance. A ray that hits nothing shows the region's cube. Sharp (no gloss blur yet).
//
// Resources after deferred.hlsl's eight samplers: t8 the region's environment cube, t9 - t11 the terrain's layer array, layer indices
// and relative opacities; the per-frame data t14 (rtshadows.hlsli rayFrameData: [0] x shadows on, y reflections on, z metres per pixel at 1 m,
// w terrain bound; [1] grid; [2] grid size; [3 ..] layer scales).

// Registers and names differ between the passes that include this (the lighting pass, the water variant): each defines RAY_SLOT_ENV, _LAYERS,
// _INDICES, _WEIGHTS (the four samplers below) and RAYL(name), which names the lighting values (deferred.hlsl's uniforms and resources as they
// are; the water variant's rl_ copies).
#ifndef RAY_SLOT_ENV
#define RAY_SLOT_ENV 8
#define RAY_SLOT_LAYERS 9
#define RAY_SLOT_INDICES 10
#define RAY_SLOT_RELATIVE_OPACITIES 11
#endif
#ifndef RAYL
#define RAYL(name) name
#endif
#define RAY_CAT2(a, b) a##b
#define RAY_CAT(a, b) RAY_CAT2(a, b)
#define RAY_TREG(k) RAY_CAT(t, k)
#define RAY_SREG(k) RAY_CAT(s, k)
[[vk::combinedImageSampler]] TextureCube rayEnvironment : register(RAY_TREG(RAY_SLOT_ENV), space2);
[[vk::combinedImageSampler]] SamplerState rayEnvironmentSampler : register(RAY_SREG(RAY_SLOT_ENV), space2);
[[vk::combinedImageSampler]] Texture2DArray rayTerrainLayers : register(RAY_TREG(RAY_SLOT_LAYERS), space2);
[[vk::combinedImageSampler]] SamplerState rayTerrainLayerSampler : register(RAY_SREG(RAY_SLOT_LAYERS), space2);
[[vk::combinedImageSampler]] Texture2D rayTerrainIndices : register(RAY_TREG(RAY_SLOT_INDICES), space2);
[[vk::combinedImageSampler]] SamplerState rayTerrainIndexSampler : register(RAY_SREG(RAY_SLOT_INDICES), space2);
[[vk::combinedImageSampler]] Texture2D rayTerrainRelativeOpacities : register(RAY_TREG(RAY_SLOT_RELATIVE_OPACITIES), space2);
[[vk::combinedImageSampler]] SamplerState rayTerrainRelativeOpacitySampler : register(RAY_SREG(RAY_SLOT_RELATIVE_OPACITIES), space2);
static const uint kRayNormalOffset = 12u;

struct RayHit
{
    bool hit;
    float t;
    uint instance;
    uint primitive;
    float2 barycentrics;
    float3x4 objectToWorld;
    bool frontFace;
};

// The nearest hit (alpha cut-outs and terrain holes let the ray through), back faces of single-sided instances skipped as the
// rasterised view skips them.
RayHit rayTraceNearest(float3 origin, float3 direction, float tMax)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_CULL_BACK_FACING_TRIANGLES | RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(rayScene, rayDebugFlags(), 0xFF & ~kRayGlowMask, ray);
    while (q.Proceed())
    {
        if (q.CandidateType() == CANDIDATE_NON_OPAQUE_TRIANGLE &&
            rayCandidateBlocks(q.CandidateInstanceID(), q.CandidatePrimitiveIndex(), q.CandidateTriangleBarycentrics()))
            q.CommitNonOpaqueTriangleHit();
    }
    RayHit h;
    h.hit = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT;
    h.t = h.hit ? q.CommittedRayT() : 0.0;
    h.instance = h.hit ? q.CommittedInstanceID() : 0;
    h.primitive = h.hit ? q.CommittedPrimitiveIndex() : 0;
    h.barycentrics = h.hit ? q.CommittedTriangleBarycentrics() : float2(0, 0);
    h.objectToWorld = h.hit ? q.CommittedObjectToWorld3x4() : (float3x4)0;
    h.frontFace = h.hit ? q.CommittedTriangleFrontFace() : true;
    return h;
}

float3 rayUnpackColour(uint c)
{
    return float3(c & 0xFFu, (c >> 8) & 0xFFu, (c >> 16) & 0xFFu) / 255.0;
}

float rayLayerScale(uint layer)
{
    const float4 entry = rayFrameData[3 + (layer >> 2)];
    const uint lane = layer & 3;
    return max(lane == 0 ? entry.x : lane == 1 ? entry.y : lane == 2 ? entry.z : entry.w, 0.01);
}

// terrain.hlsl terrainAlbedo at a world point (no derivatives: the level from the footprint, layers taken as 512 texels a repeat).
float3 rayTerrainAlbedo(float3 world, float3 n, float footprint)
{
    const float4 grid = rayFrameData[1], gridSize = rayFrameData[2];
    const float3 an = abs(n);
    const float3 layerPosition = float3(world.x, world.y, -world.z);
    const float2 projected = an.x > 0.5 ? layerPosition.zy : (an.z > 0.5 ? layerPosition.xy : layerPosition.xz);
    const float2 g = float2((world.x - grid.x) * grid.z, (world.z - grid.y) * grid.z);
    const float2 cell = floor(g);
    const float2 f = g - cell;
    float3 colour = float3(0, 0, 0);
    [unroll] for (uint corner = 0; corner < 4; ++corner)
    {
        const float2 offset = float2(corner & 1, corner >> 1);
        const float2 sampleUv = (clamp(cell + offset, float2(0, 0), gridSize.xy - 1) + 0.5) * gridSize.zw;
        float4 indices = round(rayTerrainIndices.SampleLevel(rayTerrainIndexSampler, sampleUv, 0) * 255.0);
        const float4 relativeOpacities = rayTerrainRelativeOpacities.SampleLevel(rayTerrainRelativeOpacitySampler, sampleUv, 0);
        indices.x -= indices.x >= 127.5 ? 128.0 : 0.0;
        indices.y -= indices.y >= 127.5 ? 128.0 : 0.0;
        const float bilinear = (offset.x > 0.5 ? f.x : 1.0 - f.x) * (offset.y > 0.5 ? f.y : 1.0 - f.y);
        [unroll] for (uint slot = 0; slot < 4; ++slot)
        {
            const uint layer = (uint)indices[slot];
            const float scale = rayLayerScale(layer);
            const float lod = log2(max(footprint * 512.0 / scale, 1.0));
            colour += rayTerrainLayers.SampleLevel(rayTerrainLayerSampler, float3(projected / scale, layer), lod).rgb * (relativeOpacities[slot] * bilinear);
        }
    }
    return colour;
}

// With ReSTIR ([172].x) the per-frame glow list ([36].x entries from [37], rtglow.hlsli's layout) holds the projectiles only
// (VulkanRenderer::gatherGlowEmitters); their light at a hit seen by a reflection or bounce ray, unshadowed. Their own look in a mirror
// ray is their additive pieces (rayGlowAlong; a stand-in sphere per light showed as a white disc - user report). Without ReSTIR the list
// is the 64 strongest of every kind and they are left out here.

// Entry i of the per-frame glow list at a point, unshadowed: a sphere (centre + radius; power + reach) or, with a negative radius, a
// segment (start + thickness; power + reach; the next entry's xyz its end - VulkanRenderer::gatherGlowEmitters makes beams' and
// trails' cells segments, so they light as one strip rather than a pool per cell): its power spread evenly along it.
// segment: the next entry belongs to it (skip it).

float3 rayGlowEntryLight(uint i, float3 world, float3 n, out bool segment)
{
    const float4 e = rayFrameData[37u + 2u * i];
    const float4 p = rayFrameData[38u + 2u * i];
    segment = e.w < 0.0;
    if (!segment)
    {
        const float3 d = e.xyz - world;
        const float d2 = max(dot(d, d), 1e-6);
        if (d2 > p.w * p.w)
            return float3(0.0, 0.0, 0.0);
        return p.rgb * saturate(dot(n, d * rsqrt(d2))) / (3.14159265 * max(d2, e.w * e.w));
    }
    const float3 b = rayFrameData[39u + 2u * i].xyz;
    const float radius = -e.w;
    const float3 ab = b - e.xyz;
    const float3 nearest = e.xyz + ab * saturate(dot(world - e.xyz, ab) / max(dot(ab, ab), 1e-8)) - world;
    if (dot(nearest, nearest) > p.w * p.w)
        return float3(0.0, 0.0, 0.0);
    // The integral along it in closed form (summed at points it showed bands across a long beam's light - user report): power per metre
    // P / L x the integral of N.d / (pi (|d|^2 + r^2)^(3/2)), d = A + t u - x. With w = A - x, b = w.u, c = |w|^2 - b^2 + r^2 and s = t + b,
    // R = sqrt(s^2 + c): the integral of 1 / R^3 is s / (c R), of t / R^3 is -1 / R - b s / (c R). The parts of the line behind the surface
    // are not cut off (only the total is held at 0).
    const float len = length(ab);
    if (len <= 1e-4)
        return float3(0.0, 0.0, 0.0);
    const float3 u = ab / len;
    const float3 w = e.xyz - world;
    const float b0 = dot(w, u);
    const float c = max(dot(w, w) - b0 * b0 + radius * radius, 1e-6);
    const float s0 = b0, s1 = len + b0;
    const float r0 = sqrt(s0 * s0 + c), r1 = sqrt(s1 * s1 + c);
    const float f1 = s1 / (c * r1) - s0 / (c * r0);
    const float f2 = (-1.0 / r1 - b0 * s1 / (c * r1)) - (-1.0 / r0 - b0 * s0 / (c * r0));
    const float integral = max(dot(n, w) * f1 + dot(n, u) * f2, 0.0);
    return p.rgb * (integral / (3.14159265 * len));
}

float3 rayPerFrameGlowAt(float3 world, float3 n)
{
    if (rayFrameData[172].x < 0.5 || rayFrameData[35].w < 0.5)
        return float3(0.0, 0.0, 0.0);
    const uint count = min(uint(rayFrameData[36].x), 64u);
    float3 sum = float3(0.0, 0.0, 0.0);
    [loop] for (uint i = 0; i < count; ++i)
    {
        bool segment;
        sum += rayGlowEntryLight(i, world, n, segment);
        if (segment)
            ++i;
    }
    return sum;
}

// What the reflection ray sees at its hit: radiance before the camera-side fog.
// footprint: metres the ray's cone covers at the hit (the pixel's footprint grown by the cone's spread).
// The diffuse albedo of the last surface rayShadeHit lit (0 for lava and unlit pieces): the multi-bounce in rtaccum.hlsli lights it again
// with the previous frame's bounced light at that point.
static float3 rayLastAlbedo = float3(0.0, 0.0, 0.0);
// Glow maps' emitted light at a hit (lava keeps rayEmissiveScale): the bounce sets 0 while glowing pieces light directly as spheres
// (rtglow.hlsli), so their light is not counted twice.
static float rayGlowEmissionScale = 1.0;

float3 rayShadeHit(RayHit h, float3 direction, float footprint)
{
    rayLastAlbedo = float3(0.0, 0.0, 0.0);
    const RayInstance r = rayInstances[h.instance];
    uint3 index;
    if (!rayTriangle(r, h.primitive, index))
        return float3(0, 0, 0);
    const uint64_t v = rayAddress(r.vertices);
    const uint64_t a0 = v + uint64_t(index.x * kRayVertexStride), a1 = v + uint64_t(index.y * kRayVertexStride),
                   a2 = v + uint64_t(index.z * kRayVertexStride);
    const float3 w = float3(1.0 - h.barycentrics.x - h.barycentrics.y, h.barycentrics.x, h.barycentrics.y);
    const float3 p0 = vk::RawBufferLoad<float3>(a0, 4), p1 = vk::RawBufferLoad<float3>(a1, 4), p2 = vk::RawBufferLoad<float3>(a2, 4);
    const float3 n0 = vk::RawBufferLoad<float3>(a0 + kRayNormalOffset, 4), n1 = vk::RawBufferLoad<float3>(a1 + kRayNormalOffset, 4),
                 n2 = vk::RawBufferLoad<float3>(a2 + kRayNormalOffset, 4);
    const float3x3 rotation = (float3x3)h.objectToWorld;
    const float3 world = mul(h.objectToWorld, float4(p0 * w.x + p1 * w.y + p2 * w.z, 1.0));
    float3 n = mul(rotation, n0 * w.x + n1 * w.y + n2 * w.z);
    n = dot(n, n) > 1e-12 ? normalize(n) : -direction;
    if (!h.frontFace) n = -n;

    float3 albedo;
    float3 emitted = float3(0.0, 0.0, 0.0);   // glow map (UV set 1), added after the lighting as the scene shader does
    if (r.flags & 8u)
    {
        albedo = rayFrameData[0].w > 0.5 ? rayTerrainAlbedo(world, n, footprint) : float3(0.3, 0.3, 0.3);
    }
    else
    {
        const uint c0 = vk::RawBufferLoad<uint>(a0 + kRayColourOffset, 4), c1 = vk::RawBufferLoad<uint>(a1 + kRayColourOffset, 4),
                   c2 = vk::RawBufferLoad<uint>(a2 + kRayColourOffset, 4);
        const float3 vertexColour = rayUnpackColour(c0) * w.x + rayUnpackColour(c1) * w.y + rayUnpackColour(c2) * w.z;
        float4 texel = float4(1, 1, 1, 1);
        if (r.flags & 4u)
        {
            const float2 uv0 = vk::RawBufferLoad<float2>(a0 + kRayUvOffset, 4), uv1 = vk::RawBufferLoad<float2>(a1 + kRayUvOffset, 4),
                         uv2 = vk::RawBufferLoad<float2>(a2 + kRayUvOffset, 4);
            const Texture2D t = rayTextures[NonUniformResourceIndex(r.texture)];
            uint tw, th, levels;
            t.GetDimensions(0, tw, th, levels);
            // The texture level from the triangle's texel density and the pixel footprint (a ray cone without spread).
            const float uvArea = abs(cross(float3(uv1 - uv0, 0), float3(uv2 - uv0, 0)).z) * float(tw) * float(th);
            const float worldArea = max(length(cross(mul(rotation, p1 - p0), mul(rotation, p2 - p0))), 1e-10);
            const float lod = 0.5 * log2(max(uvArea / worldArea, 1e-10)) + log2(max(footprint, 1e-6));
            texel = t.SampleLevel(rayTextureSampler, uv0 * w.x + uv1 * w.y + uv2 * w.z, max(lod, 0.0));
        }
        // The hue as the scene shader adds it (avatars' skin, hair and clothes are grey textures with the hue mask in alpha).
        const uint hueMode = r.hue >> 24;
        if (hueMode != 0u)
        {
            const float3 hue = float3(r.hue & 0xFFu, (r.hue >> 8) & 0xFFu, (r.hue >> 16) & 0xFFu) / 255.0 - 0.5;
            texel.rgb = saturate(texel.rgb + hue * (hueMode == 2u ? 1.0 : texel.a));
        }
        if (r.flags & 32u)
        {
            // Lava (VulkanRenderer::buildRayScene): lerp(diffuse, emissive on UV set 1, vertex alpha) as seen (reflections);
            // the bounce scales it up (rtaccum.hlsli).
            float3 lava = texel.rgb;
            if (r.hue != 0u)
            {
                const float2 e0 = vk::RawBufferLoad<float2>(a0 + kRayUvOffset + 8u, 4), e1 = vk::RawBufferLoad<float2>(a1 + kRayUvOffset + 8u, 4),
                             e2 = vk::RawBufferLoad<float2>(a2 + kRayUvOffset + 8u, 4);
                const float vertexAlpha = (float(c0 >> 24) * w.x + float(c1 >> 24) * w.y + float(c2 >> 24) * w.z) / 255.0;
                const float3 emissive = rayTextures[NonUniformResourceIndex(r.hue - 1u)].SampleLevel(rayTextureSampler, e0 * w.x + e1 * w.y + e2 * w.z, 2.0).rgb;
                lava = lerp(lava, emissive, vertexAlpha);
            }
            return lava * rayEmissiveScale;
        }
        if (r.glow != 0u)
        {
            const float2 g0 = vk::RawBufferLoad<float2>(a0 + kRayUvOffset + 8u, 4), g1 = vk::RawBufferLoad<float2>(a1 + kRayUvOffset + 8u, 4),
                         g2 = vk::RawBufferLoad<float2>(a2 + kRayUvOffset + 8u, 4);
            emitted = rayTextures[NonUniformResourceIndex(r.glow - 1u)].SampleLevel(rayTextureSampler, g0 * w.x + g1 * w.y + g2 * w.z, 1.0).rgb *
                      rayGlowEmissionScale;
        }
        albedo = texel.rgb * vertexColour * 2.0;
        if (r.flags & 16u)
            return albedo + emitted;            // unlit pieces: as drawn
    }

    rayLastAlbedo = albedo;
    SkyLighting s;
    s.towardsLight = normalize(RAYL(lightDirection).xyz);
    s.sunFront = RAYL(sunFront).rgb;
    s.sunBack = RAYL(sunBack).rgb;
    s.hemiTop = RAYL(hemiTop).rgb;
    s.hemiBottom = RAYL(hemiBottom).rgb;
    s.sunVisibility = 1.0;
    if (RAYL(shadowParams).x > 0.5 && dot(n, s.towardsLight) > 0.0)
        s.sunVisibility = 1.0 - RAYL(shadowParams).y * rayOccluded(world + (n + s.towardsLight) * 0.05, s.towardsLight, 0.0, 4000.0, false);
    const float3 light = skyLight(n, s) + extraSkyLight(n, RAYL(extraTowards), RAYL(extraFront), RAYL(extraBack), false) +
                         localLights(world, n, (int)RAYL(localCount).x, RAYL(localPosition), RAYL(localColour), RAYL(localSpot), RAYL(localSpotInner), RAYL(localRotation),
                                     RAYL(globeMaps), RAYL(globeSampler), RAYL(cookieMaps), RAYL(cookieSampler), RAYL(shadowAtlas), RAYL(localShadowSlots), RAYL(localShadowBase), 0.0);
    return albedo * (light + rayPerFrameGlowAt(world, n)) + emitted;
}

// Additive pieces (lamp glows, light cones, holograms, glow strips: mask 32, never blocking) along a ray up to tMax: each candidate's
// light as the forward additive shaders give it - texture x (2 x vertex colour)^2 x alpha, blended SRCALPHA / ONE (alpha twice; the
// aniso hologram shader approximated the same way) - faded by the fog at its distance (exp(-(density x (t - start))^2)).
// particles false: a glow group's quads (flag 64) are skipped - the bounce, which gets their light as emitters already (in a crafting
// station's chamber every bounce ray crossed its lightning and the chamber turned white).
float3 rayGlowAlong(float3 origin, float3 direction, float tMax, bool particles = true)
{
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.0;
    ray.TMax = tMax;
    RayQuery<RAY_FLAG_SKIP_PROCEDURAL_PRIMITIVES> q;
    q.TraceRayInline(rayScene, 0, kRayGlowMask, ray);
    float3 glow = float3(0, 0, 0);
    while (q.Proceed())
    {
        if (q.CandidateType() != CANDIDATE_NON_OPAQUE_TRIANGLE)
            continue;
        const RayInstance r = rayInstances[q.CandidateInstanceID()];
        if (!particles && (r.flags & 64u))
            continue;
        uint3 index;
        if (!rayTriangle(r, q.CandidatePrimitiveIndex(), index))
            continue;
        const uint64_t v = rayAddress(r.vertices);
        const float2 b = q.CandidateTriangleBarycentrics();
        const float3 w = float3(1.0 - b.x - b.y, b.x, b.y);
        const uint64_t a0 = v + uint64_t(index.x * kRayVertexStride), a1 = v + uint64_t(index.y * kRayVertexStride),
                       a2 = v + uint64_t(index.z * kRayVertexStride);
        const uint c0 = vk::RawBufferLoad<uint>(a0 + kRayColourOffset, 4), c1 = vk::RawBufferLoad<uint>(a1 + kRayColourOffset, 4),
                   c2 = vk::RawBufferLoad<uint>(a2 + kRayColourOffset, 4);
        const float4 colour = float4(rayUnpackColour(c0), float(c0 >> 24) / 255.0) * w.x + float4(rayUnpackColour(c1), float(c1 >> 24) / 255.0) * w.y +
                              float4(rayUnpackColour(c2), float(c2 >> 24) / 255.0) * w.z;
        float4 texel = float4(1, 1, 1, 1);
        if (r.flags & 4u)
        {
            const float2 uv = vk::RawBufferLoad<float2>(a0 + kRayUvOffset, 4) * w.x + vk::RawBufferLoad<float2>(a1 + kRayUvOffset, 4) * w.y +
                              vk::RawBufferLoad<float2>(a2 + kRayUvOffset, 4) * w.z;
            texel = rayTextures[NonUniformResourceIndex(r.texture)].SampleLevel(rayTextureSampler, uv, 1.0);
        }
        const float alpha = texel.a * colour.a;
        const float3 twice = 2.0 * colour.rgb;
        const float t = q.CandidateTriangleRayT();
        const float fogged = RAYL(fogColour).w > 0.5 ? exp(-pow(RAYL(fogRange).y * max(t - RAYL(fogRange).x, 0.0), 2.0)) : 1.0;
        if (r.flags & 64u)   // a glow group's additive particle / beam / tracer quads: the particle shader's texture x vertex colour, SRCALPHA / ONE
            glow += texel.rgb * colour.rgb * alpha * fogged * r.cut;
        else
            glow += texel.rgb * twice * twice * alpha * alpha * fogged * r.cut;   // r.cut: the piece's glow strength (buildRayScene)
    }
    return glow;
}

// One reflected direction's radiance: the hit shaded with the cone's footprint there, or the environment cube at a level for the spread.
float3 rayReflectedRadiance(float3 origin, float3 direction, float startFootprint, float spread)
{
    const RayHit h = rayTraceNearest(origin, direction, 2000.0);
    // The lamp glows and light cones along the ray: a second walk of the ray (left out at low quality).
    const float3 glow = rayReduction() >= 2u ? float3(0, 0, 0) : rayGlowAlong(origin, direction, h.hit ? h.t : 2000.0);
    if (!h.hit)
        return rayEnvironment.SampleLevel(rayEnvironmentSampler, direction, clamp(log2(1.0 + spread * 300.0), 0.0, 8.0)).rgb + glow;
    // Placed lights unshadowed at the hit (as at bounce hits): a shadow ray to every lamp near each hit of every reflecting pixel took
    // rooms full of metal and lamps (Purgas Station's control room, the Twin Pillars armour shop) well below 30 fps.
    rayLocalShadowRays = false;
    const float3 shaded = rayShadeHit(h, direction, startFootprint + h.t * spread);
    rayLocalShadowRays = true;
    return applyFog(shaded, h.t, RAYL(fogColour), RAYL(fogRange)) + glow;
}

struct RayReflectResult
{
    float3 colour;          // added to the pixel
    float diffuseScale;     // what is left of the diffuse light (the reflected share comes out of it)
    float weight;           // the reflected share (glass: how much of what is behind it the reflection takes)
};

static const float kRayGrazingStrength = 0.5;
static const float kRayUnglossedSpread = 0.12;   // radians
static const float kRayGlassF0 = 0.04;           // blended pieces reflect as glass, whatever environment weight the game gave them
static const uint kRayBlurRays = 2u;             // rays over a blurred reflection's cone (1 at medium and low quality)

// The pixel's reflection. Which surfaces reflect, and how much:
// - the game's environment-mapped materials (envWeight from the G-buffer: the weight it gave the region's cube), as metals -
//   Schlick's Fresnel with F0 = envWeight (more at grazing angles);
// - any surface the game gives specular light (specIntensity > 0) as a glossy dielectric - F0 0.04, scaled by its intensity;
// - nothing else (terrain, matt pieces).
// Rough surfaces blur: the spread of the reflected cone from the specular power (the game's exponent 8 + 245 sp^2, its environment
// lookup's blur 3 - 4 sqrt(sp) levels): (1 - sqrt(sp))^2 x 0.5 rad; above 0.02 rad kRayBlurRays rays over the cone (a Vogel disc turned by
// the pixel's noise), each hit's texture level from the cone's footprint. The grazing boost fades with roughness.
// glass (blended pieces): F0 kRayGlassF0, mirror-sharp, rising to a full mirror at grazing angles (Schlick's F90 = 1, at full strength)
// - real glass; with the metals' blur and their capped rise the panes looked faint and frosted (user report).
struct RayReflectSetup
{
    bool active;            // something to reflect here
    float weight;
    float spread;           // the cone's half angle (radians); below 0.02 a single mirror ray
    float3 n;
    float3 r;               // the mirror direction
    float3 origin;
    float footprint;        // the pixel's footprint at the surface (texture levels at the hit)
};

RayReflectSetup rayReflectSetup(float3 world, float3 n, float envWeight, float specPower, float specIntensity, bool debugView, bool glass)
{
    RayReflectSetup o;
    o.active = false;
    o.weight = 0.0;
    o.spread = 0.0;
    o.n = n;
    o.r = n;
    o.origin = world;
    o.footprint = 0.0;
    if (!rayReflectionsOn())
        return o;
    const bool metal = envWeight > 0.001 || glass;
    // /rt_glossy off (rayFrameData[35].x 0): the game's environment-mapped materials only, at their own weight, mirror-sharp.
    const bool glossy = rayFrameData[35].x > 0.5;
    const float shine = metal ? 1.0 : glossy ? saturate(specIntensity * 2.0) : 0.0;
    if (shine <= 0.001 && !debugView)
        return o;
    const float3 toPixel = world - RAYL(cameraPosition).xyz;
    const float distance = length(toPixel);
    const float3 v = toPixel / max(distance, 1e-6);
    const float3 r = reflect(v, n);
    const float cosine = saturate(dot(n, -v));
    // Environment-mapped materials without a specular power (TR metals: floors, plates) get a moderate blur, kRayUnglossedSpread - a
    // mirror-sharp copy of the real scene at the game's cube weight read as polished marble (user report); the game's cube there is a
    // different, low-detail place, so its own look gives no measure (UNVERIFIED stand-in).
    // Otherwise the blur follows the material's own gloss, as the game's cube lookup does (Pal: LOD bias 3 - 4 sqrt(gloss), i.e. the
    // sharpest level from gloss 0.56 up; TR: unbiased): highly glossy surfaces reflect sharply - Eloh Vale's marble shell (gloss about
    // 0.76) and copper (specular 0.9) read as polished in retail (user report against a retail shot). An earlier floor of 0.05 rad on
    // every environment-mapped surface, for the Alia Das barracks floors (user: "like highly polished marble"), made them rough; the
    // user accepts those floors glossy as long as they reflect less than at first (the grazing rise is already capped).
    float spread = !glossy ? 0.0 : (metal && specPower <= 0.0) ? kRayUnglossedSpread : pow(1.0 - sqrt(saturate(specPower)), 2.0) * 0.5;
    if (glass)
        spread = 0.0;
    const float f0 = glass ? (rayFrameData[172].z > 0.0 ? rayFrameData[172].z : kRayGlassF0) : metal ? envWeight : 0.04;
    // Schlick's grazing rise towards F90 = max(1 - roughness, F0) (roughness 1 - sqrt(sp): rough surfaces do not turn into mirrors at
    // grazing angles - the matt-metal floors seen far off), at kRayGrazingStrength of it (between the full rise and none: the user
    // found the full rise too strong on floors and windows, /rt_glossy off too muted).
    const float f90 = glass ? 1.0 : max(sqrt(saturate(specPower)), f0);
    const float grazing = glass ? pow(1.0 - cosine, 5.0) : glossy ? pow(1.0 - cosine, 5.0) * kRayGrazingStrength : 0.0;
    const float weight = debugView ? (shine > 0.001 ? 1.0 : 0.25) : saturate((f0 + (f90 - f0) * grazing) * shine);
    if (weight <= 0.001)
        return o;
    o.active = true;
    o.weight = weight;
    o.spread = spread;
    o.r = r;
    o.origin = world + n * (0.02 + 0.0015 * distance);
    o.footprint = distance * rayFrameData[0].z;
    return o;
}

// A blurred reflection's radiance: kRayBlurRays directions over the cone (a Vogel disc turned by `turn` 0..1, the rings moved out by
// `jitter` 0..1 - 0.5 the fixed pattern), those below the surface folded back above it.
float3 rayBlurredRadiance(RayReflectSetup s, float turn, float jitter)
{
    const float3 axis = abs(s.r.y) < 0.99 ? float3(0, 1, 0) : float3(1, 0, 0);
    const float3 tx = normalize(cross(axis, s.r));
    const float3 ty = cross(s.r, tx);
    const float radius = tan(s.spread);
    float3 radiance = float3(0, 0, 0);
    const uint rays = rayReduction() >= 1u ? 1u : kRayBlurRays;
    [loop] for (uint i = 0; i < rays; ++i)
    {
        const float ring = sqrt((float(i) + jitter) / float(rays)) * radius;
        const float angle = float(i) * 2.3999632 + turn * 6.2831853;
        float3 d = normalize(s.r + (tx * cos(angle) + ty * sin(angle)) * ring);
        if (dot(d, s.n) <= 0.0)
            d = normalize(d - 2.0 * dot(d, s.n) * s.n);
        radiance += rayReflectedRadiance(s.origin, d, s.footprint, s.spread * 0.5);
    }
    return radiance * (1.0 / float(rays));
}

// accumulated: a blurred reflection's radiance blended over frames and filtered (the composite: rtaccum.hlsli traces it, rtfilter.hlsli
// rayFilteredReflection smooths it; w 0 = none here, trace it now). Two rays a pixel a frame turned by fixed per-pixel noise showed as a
// static dither on rough floors (user report).
RayReflectResult rayReflect(float3 world, float3 n, float envWeight, float specPower, float specIntensity, float2 pixel, bool debugView,
                            bool glass = false, float4 accumulated = float4(0, 0, 0, 0))
{
    RayReflectResult o;
    o.colour = float3(0, 0, 0);
    o.diffuseScale = 1.0;
    o.weight = 0.0;
    const RayReflectSetup s = rayReflectSetup(world, n, envWeight, specPower, specIntensity, debugView, glass);
    if (!s.active)
        return o;
    const float weight = s.weight;
    float3 radiance;
    if (s.spread < 0.02)
        radiance = rayReflectedRadiance(s.origin, s.r, s.footprint, 0.0);
    else if (accumulated.w > 0.0)
        radiance = accumulated.rgb;
    else
        radiance = rayBlurredRadiance(s, rayPixelNoise(pixel), 0.5);
    o.colour = weight * radiance;
    o.weight = debugView ? 0.0 : weight;
    // The environment weight is already out of the albedo (the G-buffer variant); the rest of the reflected share comes out here.
    o.diffuseScale = debugView ? 0.0 : 1.0 - max(weight - envWeight, 0.0);
    return o;
}