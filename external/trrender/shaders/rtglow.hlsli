// rtglow.hlsli - glow as light (OpenRasa's experimental ray tracing; /rt_glow or OPENRASA_RTGLOW=1, deferred path): what glows on
// screen lights its surroundings. Not the game's look: retail's glow maps, additive pieces and particles light nothing (placed and
// special-FX lights are separate, authored lights).
//
// VulkanRenderer::uploadRayInfos gathers the frame's emitters - additive pieces (projectiles, holograms, light strips), solid pieces
// with a glow map (screens, lamps), additive particles in 2 m cells (muzzle flashes, fires, trails) - each as a sphere (centre,
// radius) with a power: its average displayed colour (the texture's average from GpuTexture's textureAverage, x the draw's alpha)
// x its area (pi r^2 for pieces, the quads' area for particles). A surface at distance d gets power / (pi max(d, r)^2) x N.L (a
// sphere of that radiance seen from d). Emitters whose light at the camera would be under 0.002 are left out; of the rest the
// brightest 64 for the camera (power over the squared distance) go to rayFrameData: [36].x their count, then two entries each:
// centre + radius, power + reach (the distance where its light falls to 0.002; skipped beyond) - or a segment in two
// entries (a negative radius: rtreflect.hlsli rayGlowEntryLight).
//
// Visibility: one shadow ray per pixel to a point of one emitter, picked in proportion to its share of the unshadowed light, scales the
// whole sum (exact where one emitter dominates; noisy where several are partly hidden). Not blended over frames: emitters move.

static const uint kRayGlowEntries = 36u;

float rayGlowLuminance(float3 c)
{
    return dot(c, float3(0.299, 0.587, 0.114));
}

float3 rayGlowLight(float3 world, float3 n, float2 pixel)
{
    if (rayFrameData[35].w < 0.5)
        return float3(0.0, 0.0, 0.0);
    const uint count = uint(rayFrameData[kRayGlowEntries].x);
    float3 sum = float3(0.0, 0.0, 0.0);
    float total = 0.0;
    // Entries: spheres, or segments taking two (rtreflect.hlsli rayGlowEntryLight).
    [loop] for (uint i = 0; i < count; ++i)
    {
        bool segment;
        const float3 light = rayGlowEntryLight(i, world, n, segment);
        sum += light;
        total += rayGlowLuminance(light);
        if (segment)
            ++i;
    }
    if (total <= 1e-5)
        return float3(0.0, 0.0, 0.0);
    // The emitter for the shadow ray, in proportion to its share.
    const float2 r = float2(rayPixelNoise(pixel), rayPixelNoise(pixel + float2(29.0, 61.0)));
    float pick = r.x * total;
    uint chosen = 0;
    [loop] for (uint k = 0; k < count; ++k)
    {
        bool segment;
        pick -= rayGlowLuminance(rayGlowEntryLight(k, world, n, segment));
        chosen = k;
        if (pick <= 0.0)
            break;
        if (segment)
            ++k;
    }
    float4 e = rayFrameData[kRayGlowEntries + 1u + 2u * chosen];
    float3 centre = e.xyz;
    if (e.w < 0.0)
    {
        // A segment: the ray goes to its point nearest the pixel, the same for every pixel near it - its light comes mostly from
        // there. A random point along it dithered the floor under a long beam (user report): neighbouring pixels' rays went to
        // places metres apart (the end inside the target, past the shooter) and, unblended, half of them were blocked.
        const float3 b = rayFrameData[kRayGlowEntries + 3u + 2u * chosen].xyz;
        const float3 ab = b - e.xyz;
        const float3 nearest = e.xyz + ab * saturate(dot(world - e.xyz, ab) / max(dot(ab, ab), 1e-8));
        const float3 toNearest = nearest - world;
        const float distanceNearest = length(toNearest);
        const float thickness = -e.w;
        if (distanceNearest <= thickness)
            return sum;
        const float visibleNearest = 1.0 - rayOccluded(world + n * 0.03, toNearest / distanceNearest, 0.0, distanceNearest - thickness, false);
        return sum * visibleNearest;
    }
    // A point inside its sphere (half the radius; turned per pixel), the ray stopping at the sphere (what is inside is the emitter).
    const float angle = r.y * 6.2831853;
    const float3 toCentre = centre - world;
    const float3 axisX = normalize(abs(toCentre.y) < 0.99 * length(toCentre) ? cross(toCentre, float3(0, 1, 0)) : cross(toCentre, float3(1, 0, 0)));
    const float3 axisY = normalize(cross(toCentre, axisX));
    const float3 target = centre + (axisX * cos(angle) + axisY * sin(angle)) * (0.5 * e.w * sqrt(r.x));
    const float3 toTarget = target - world;
    const float distance = length(toTarget);
    if (distance <= e.w)
        return sum;                              // on or in the emitter
    const float3 origin = world + n * 0.03;
    const float visible = 1.0 - rayOccluded(origin, toTarget / distance, 0.0, distance - e.w, false);
    return sum * visible;
}
