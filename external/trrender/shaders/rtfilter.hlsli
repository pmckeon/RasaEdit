// rtfilter.hlsli - the composite's spatial filter over rtaccum.hlsli's result (OpenRasa's experimental ray tracing): each pixel averages
// its 5 x 5 neighbourhood of the blended sun occlusion and sky visibility (the bounced light: rtdenoise.hlsli), taking only neighbours on the same surface -
// their distance from the eye (the accumulation's z) within 3 % + 5 cm of the pixel's and their normal within about 30 degrees. With the
// sun's history kept short (4 frames, so a moving character's shadow does not trail) the frame-to-frame noise of its one ray a pixel
// would show as jitter in the penumbrae; 25 neighbours average it out. Edges between surfaces stay sharp; a shadow's edge on one
// surface widens by up to two pixels.
// The sky visibility and the bounced light vary slowly over a surface, and on foliage (leaves facing every way, depths jumping from
// leaf to leaf) the sun's strict test kept almost no neighbours, so their one ray a pixel showed as a ripple over canopies and grass:
// they take their own, wider neighbourhood - every second pixel over 9 x 9, distance within 10 % + 0.2 m, normal within about 70
// degrees (weighted by how closely it faces the pixel's way).

struct RayFiltered
{
    float sun;          // occlusion, 0 lit .. 1 blocked
    float sky;          // visibility
    float3 bounce;
};

// Blurred reflections (rtaccum.hlsli target 3, bound as rayExtra1): the pixel's 5 x 5 neighbourhood on the same surface (the sun's
// distance test, normals within about 25 degrees), weighted 2 at the centre; w 0 = none at the pixel.
// How closely a neighbour's G-buffer normal faces the pixel's way. A zero normal (effects that write none, see safeNormalize) faces
// only other zero normals in full - so such a pixel always counts itself and never divides by a zero weight (NaN: black).
float rayFacing(float3 n, float3 neighbour)
{
    const float3 m = safeNormalize(neighbour);
    const bool zero = dot(n, n) == 0.0, zeroNeighbour = dot(m, m) == 0.0;
    return zero || zeroNeighbour ? (zero == zeroNeighbour ? 1.0 : 0.0) : dot(n, m);
}

float4 rayFilteredReflection(int2 p, float3 n)
{
    const float4 own = rayExtra1.Load(int3(p, 0));
    if (own.w <= 0.0)
        return float4(0.0, 0.0, 0.0, 0.0);
    const float centreZ = rayAccumulation.Load(int3(p, 0)).z;
    const float tolerance = 0.03 * centreZ + 0.05;
    float3 sum = float3(0.0, 0.0, 0.0);
    float total = 0.0;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x)
        {
            const int3 q = int3(p + int2(x, y), 0);
            const float4 e = rayExtra1.Load(q);
            if (e.w <= 0.0 || abs(rayAccumulation.Load(q).z - centreZ) > tolerance)
                continue;
            // Weighted steeply by how closely the neighbour faces the pixel's way: on a flat floor every neighbour counts in full, on a
            // curved body (where the reflection changes from pixel to pixel with the normal) only the nearest few.
            const float facing = rayFacing(n, normalBuffer.Load(q).xyz);
            if (facing < 0.9)
                continue;
            const float w = ((x == 0 && y == 0) ? 2.0 : 1.0) * pow(saturate(facing), 32.0);
            sum += e.rgb * w;
            total += w;
        }
    return float4(sum / total, 1.0);
}

RayFiltered rayFilteredLight(int2 p, float3 n)
{
    RayFiltered o;
    const float4 centre = rayAccumulation.Load(int3(p, 0));
    o.sun = centre.x;
    o.sky = centre.y;
    // The bounced light: rtdenoise.hlsli's result as it is (it was every second pixel over 9 x 9 here, which spread a firefly into a
    // checkered square), or this frame's blended light where the denoiser did not run.
    o.bounce = rayBounce.Load(int3(p, 0)).rgb;
    if (centre.w <= 0.0)
        return o;
    // The sun: the same surface only.
    const float tolerance = 0.03 * centre.z + 0.05;
    float sun = 0.0, total = 0.0;
    [unroll] for (int y = -2; y <= 2; ++y)
        [unroll] for (int x = -2; x <= 2; ++x)
        {
            const int3 q = int3(p + int2(x, y), 0);
            const float4 a = rayAccumulation.Load(q);
            if (a.w <= 0.0 || abs(a.z - centre.z) > tolerance)
                continue;
            const float facing = rayFacing(n, normalBuffer.Load(q).xyz);
            if (facing < 0.87)
                continue;
            const float w = (x == 0 && y == 0) ? 2.0 : 1.0;
            sun += a.x * w;
            total += w;
        }
    o.sun = sun / total;
    // The sky: the wider neighbourhood.
    const float skyTolerance = 0.1 * centre.z + 0.2;
    float sky = 0.0, skyTotal = 0.0;
    [unroll] for (int v = -4; v <= 4; v += 2)
        [unroll] for (int u = -4; u <= 4; u += 2)
        {
            const int3 q = int3(p + int2(u, v), 0);
            const float4 a = rayAccumulation.Load(q);
            if (a.w <= 0.0 || abs(a.z - centre.z) > skyTolerance)
                continue;
            const float facing = rayFacing(n, normalBuffer.Load(q).xyz);
            const float w = ((u == 0 && v == 0) ? 2.0 : 1.0) * saturate((facing - 0.3) / 0.7);
            if (w <= 0.0)
                continue;
            sky += a.y * w;
            skyTotal += w;
        }
    o.sky = sky / skyTotal;
    return o;
}
