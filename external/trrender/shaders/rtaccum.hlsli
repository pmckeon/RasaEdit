// rtaccum.hlsli - the ray-traced sun shadow, sky occlusion and one-bounce light, blended over frames (OpenRasa's experimental ray
// tracing; deferred path). A second entry point of the patched lighting pass (build_shaders.py appends this to deferred.hlsl), so it
// has the composite's uniforms and resources; VulkanRenderer::recordRayAccumulation draws it full-screen before the composite. Per pixel,
// each frame with new random numbers:
//   sun     kSunRays rays to points of the sun's disc, one per sector (0.53 degrees across): soft edges, the penumbra growing about 1 cm per metre of
//           distance to the caster.
//   sky     kSkyRays cosine-weighted rays over the normal's hemisphere, up to kSkyRange: the share that is open.
//   bounce  where the first sky ray hits something, the hit as a reflection ray shades it (rtreflect.hlsli rayShadeHit: its colour lit by the
//           sun - with a shadow ray -, the sky and the placed lights - without their shadows) - the light it sends back; averaged over
//           cosine-weighted directions that is the bounced light falling on the pixel, in the same units as the hemisphere light.
// Each averaged with what the pixel held over the last frames (up to kMaxFrames), reprojected through the previous frame's
// view-projection and dropped where the surface behind the pixel changed. Not the game's look: retail has fixed-width filtered sun
// map edges, no ambient occlusion and no bounced light.
//
// Targets: 0 = x the sun's occlusion (0 lit .. 1 blocked; the sky's shadow opacity is applied by the composite), y the sky's
// visibility, z the distance from the eye, w frames blended; 1 = rgb the bounced light. The history is bound where the composite reads
// this frame's result (rayAccumulation, rayBounce). rayFrameData [165 .. 168] the previous frame's view-projection rows, [169] xyz its
// eye, w 1 = the history is usable, [170] x frame number, y trace the sun, z trace the sky, w bounce light; [177] x sun rays, y sky rays
// a pixel (4 / 2 at every level, OPENRASA_RTSUNRAYS a diagnostic: with fewer, leaf shadows and the sky under canopies rippled), z the
// quality's reductions (rtshadows.hlsli rayReduction).
//
// Medium and low quality (VulkanRenderer::setRayQuality) draw this entry point twice (viewport.w the pass). First at half size (each
// pixel the full-size pixel at twice its coordinates; their own history pair; target 1's w = the blended sky): 1 = the sky and the
// bounce (low), 4 = the bounce alone (medium: its one ray). Then at full size with the sun: 2 = the sky and the bounce taken from that
// pass's target 1 (bound as rayExtra2) scaled up bilinearly (low), 3 = the sky traced here, the bounce scaled up (medium) - what is
// scaled up is blended once more over up to kScaledFrames frames at full size (rayBounce is the full-size history in every full-size
// pass): without it the scaled-up noise shimmered on foliage. 0 = everything in one pass at full size (high).

static const float kSunAngularRadius = 0.00465;   // half of 0.53 degrees
static const float kSkyRange = 30.0;              // metres a sky ray looks for blockers (and bounce surfaces)
static const float kBounceRange = 120.0;          // ... and the bounce ray for lava (an emitter: VulkanRenderer::buildRayScene, flag 32);
                                                  // 60 at medium quality, 30 at low (rayReduction)
static const float kMaxFrames = 24.0;             // sky and bounce: the history's weight at most 23 / 24 (about 0.4 s at 60 fps)
static const float kSunFrames = 4.0;              // the sun: at most 3 / 4 - a moving character's shadow does not trail or fade
                                                  // (the composite's spatial filter, rtfilter.hlsli, takes the noise out)
static const uint kSunRays = 4u;                  // sun rays a pixel each frame at most (the count is [177].x)
static const uint kSkyRays = 2u;                  // sky rays a pixel each frame at most ([177].y)
static const float kScaledFrames = 8.0;           // medium / low: the full-size blend of the scaled-up sky and bounce (on top of the half-size
                                                  // pass's own; more would make them trail further behind)
static const uint kRayAccumEntries = 165u;
static const float kReflectFrames = 8.0;          // blurred reflections: the history's weight at most 7 / 8 (they slide over the surface
                                                  // as the eye moves, so a long history would smear them)

// Interleaved gradient noise, moved along each frame (the usual offset of 5.588238 pixels a frame), so successive frames sample
// different points and the average converges; two decorrelated values per pixel from two offsets.
float2 frameNoise(float2 pixel, float frame)
{
    const float2 p = pixel + 5.588238 * frame;
    return float2(rayPixelNoise(p), rayPixelNoise(p + float2(47.0, 17.0)));
}

// ReSTIR glow lights (rayFrameData[171]: x / y / z the emitter buffer's address in 24-bit pieces, w the count; [172].x on;
// VulkanRenderer::gatherGlowEmitters).
// Each pixel draws kRestirCandidates emitters from the source distribution (the buffer's CDF: mostly the emitter's light at the camera,
// some chance for every one), keeps one in proportion to its unshadowed light here over its probability (resampled importance
// sampling), merges last frame's kept emitter at the same surface (the reservoir, its sample count capped at kRestirMaxM), and traces one
// shadow ray to the kept one: light = its unshadowed light x the reservoir's weight W x visibility. The reservoir is passed on blocked or
// not: its weight is for the unshadowed light, visibility is tested once, at the end. (Zeroing a blocked one's W counted visibility
// twice - the reservoir chose by it, the ray tested it again: a half-hidden emitter lit a quarter, not half; under Torden Incline's
// caps the glow came out a third of the sum over every emitter - user report: the trees barely lit anything.) Reservoirs keep the emitter's number; the CPU maps last frame's numbers to this frame's, so an emitter
// that is gone is dropped (one kept as a copy - position, colour - lived on, passed from pixel to pixel). The shaded result joins the bounced light (blended and filtered with it). Bright, distant and many emitters at one ray a
// pixel; the composite's earlier sum (rtglow.hlsli) took the 64 strongest at the camera and summed them all. Not the game's look: the
// game's glowing surfaces light nothing.
static const uint kRestirCandidates = 4u;
// Previous-frame neighbours merged (spatiotemporal reuse): none. Merged without testing whether this pixel sees their emitter, they
// spread a lucky visible sample into pixels it does not light: under Torden Incline's cap canopies the glow came out 6 - 10 x the sum
// over every emitter (bright bands on the ground that moved with the camera - user report). With reservoirs passed on blocked or not,
// three neighbours came out 0.6 x the sum there (their samples counted where this pixel's emitters could not come from); per pixel
// (own history + fresh candidates) it is within 25 % of it. 2.6 ms more there than with neighbours (less coherent rays).
static const uint kRestirNeighbours = 0u;
static const float kRestirRadius = 24.0;       // pixels
static const float kRestirMaxM = 20.0;

uint restirHash(uint x)
{
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    x ^= x >> 16;
    return x;
}

float restirRandom(inout uint state)
{
    state = restirHash(state);
    return float(state >> 8) * (1.0 / 16777216.0);
}

struct RestirEmitter
{
    float3 centre;
    float radius;
    float3 power;
    float pdf;
};

uint64_t restirEmitters()
{
    const float4 e = rayFrameData[171];
    return uint64_t(uint(e.x)) | (uint64_t(uint(e.y)) << 24) | (uint64_t(uint(e.z)) << 48);
}

RestirEmitter restirLoad(uint index)
{
    const uint64_t a = restirEmitters() + uint64_t(index) * 48u;
    const float4 a0 = vk::RawBufferLoad<float4>(a, 4);
    const float4 a1 = vk::RawBufferLoad<float4>(a + 16u, 4);
    RestirEmitter e;
    e.centre = a0.xyz;
    e.radius = a0.w;
    e.power = a1.rgb;
    e.pdf = vk::RawBufferLoad<float>(a + 36u, 4);
    return e;
}

// The emitter the CDF gives for u (binary search).
uint restirSearch(float u, uint count)
{
    uint lo = 0u, hi = count - 1u;
    [loop] for (uint step = 0u; step < 24u && lo < hi; ++step)   // at most log2(8192) + 1 steps needed; bounded regardless
    {
        const uint mid = (lo + hi) >> 1;
        if (vk::RawBufferLoad<float>(restirEmitters() + uint64_t(mid) * 48u + 32u, 4) < u)
            lo = mid + 1u;
        else
            hi = mid;
    }
    return lo;
}

// Its unshadowed light at the point (rtglow.hlsli's: power x N.L / (pi max(d^2, r^2)), nothing beyond its reach - where that falls to
// 0.002); the target function is the light's luminance.
float3 restirLight(float3 centre, float radius, float3 power, float3 world, float3 n)
{
    const float3 d = centre - world;
    const float d2 = max(dot(d, d), 1e-6);
    const float luminance = dot(power, float3(0.299, 0.587, 0.114));
    const float reach = max(sqrt(max(luminance, 0.0) / (3.14159265 * 0.002)), radius);
    if (d2 > reach * reach)
        return float3(0.0, 0.0, 0.0);
    return power * (saturate(dot(n, d * rsqrt(d2))) / (3.14159265 * max(d2, radius * radius)));
}

// An area emitter (a glowing piece's cluster of glowing triangles, VulkanRenderer::gatherGlowEmitters): its entry's floats 10 / 11 =
// its record's place in 16-byte units, 1. The record: the piece's world matrix rows (mesh -> world), (first triangle, count, radiance
// scale, 0), (the way it faces, how flat it is), (radiance x area, its area) - world units; each triangle 4 float4 - corner + the
// cluster's running luminance share, edge 1 + area, edge 2, the colour it shows.
// restirAreaSample: one point of the cluster, picked triangle by its share, uniform on it - its light at the point (radiance x |cos| at
// the emitter x N.L / d^2 x area / probability: the cluster's light, one sample), and where to send the shadow ray.
bool restirIsArea(uint index)
{
    return vk::RawBufferLoad<float>(restirEmitters() + uint64_t(index) * 48u + 44u, 4) > 0.5;
}

float3 restirAreaSample(uint index, float3 world, float3 n, inout uint seed, out float3 target, out float3 normal)
{
    const uint64_t base = restirEmitters();
    const uint64_t record = base + uint64_t(vk::RawBufferLoad<float>(base + uint64_t(index) * 48u + 40u, 4) + 0.5) * 16u;
    const float4 r0 = vk::RawBufferLoad<float4>(record, 4);
    const float4 r1 = vk::RawBufferLoad<float4>(record + 16u, 4);
    const float4 r2 = vk::RawBufferLoad<float4>(record + 32u, 4);
    const float4 info = vk::RawBufferLoad<float4>(record + 48u, 4);
    const uint64_t first = base + uint64_t(info.x + 0.5) * 16u;
    const uint count = uint(info.y + 0.5);
    target = world;
    normal = n;
    if (count == 0u)
        return float3(0.0, 0.0, 0.0);
    // The triangle: the first whose running share reaches u.
    const float u = restirRandom(seed);
    uint lo = 0u, hi = count - 1u;
    [loop] for (uint step = 0u; step < 24u && lo < hi; ++step)
    {
        const uint mid = (lo + hi) >> 1;
        if (vk::RawBufferLoad<float>(first + uint64_t(mid) * 64u + 12u, 4) < u)
            lo = mid + 1u;
        else
            hi = mid;
    }
    const uint64_t t = first + uint64_t(lo) * 64u;
    const float4 t0 = vk::RawBufferLoad<float4>(t, 4);
    const float4 t1 = vk::RawBufferLoad<float4>(t + 16u, 4);
    const float4 t2 = vk::RawBufferLoad<float4>(t + 32u, 4);
    const float4 t3 = vk::RawBufferLoad<float4>(t + 48u, 4);
    const float before = lo > 0u ? vk::RawBufferLoad<float>(first + uint64_t(lo - 1u) * 64u + 12u, 4) : 0.0;
    const float share = t0.w - before;
    if (share <= 0.0)
        return float3(0.0, 0.0, 0.0);
    // A uniform point of it, to world space.
    float a = restirRandom(seed), b = restirRandom(seed);
    if (a + b > 1.0)
    {
        a = 1.0 - a;
        b = 1.0 - b;
    }
    const float3 local = t0.xyz + t1.xyz * a + t2.xyz * b;
    const float4 p = float4(local, 1.0);
    target = float3(dot(r0, p), dot(r1, p), dot(r2, p));
    const float3 e1 = float3(dot(r0.xyz, t1.xyz), dot(r1.xyz, t1.xyz), dot(r2.xyz, t1.xyz));
    const float3 e2 = float3(dot(r0.xyz, t2.xyz), dot(r1.xyz, t2.xyz), dot(r2.xyz, t2.xyz));
    const float3 c = cross(e1, e2);
    const float areaWorld = 0.5 * length(c);
    if (areaWorld <= 1e-10)
        return float3(0.0, 0.0, 0.0);
    normal = c / (2.0 * areaWorld);
    const float3 d = target - world;
    // Near the triangle one point stands for all of it badly (1 / d^2 blows up): no closer than its own size - a disc of that
    // radiance seen from its centre gives pi L, the clamped point at most L - and never under 5 cm.
    const float d2 = max(dot(d, d), max(areaWorld, 0.0025));
    const float3 dir = d * rsqrt(max(dot(d, d), 1e-8));
    // Two-sided: a glowing leaf card shows its glow from either side.
    const float cosEmitter = abs(dot(normal, dir));
    const float cosReceiver = saturate(dot(n, dir));
    return t3.rgb * info.z * (cosEmitter * cosReceiver * areaWorld / (d2 * share));
}

// The cluster's unshadowed light at the point, exact per triangle - the polygon irradiance of a constant-radiance triangle (the
// diffuse case of linearly transformed cosines, no table): clipped to the receiver's horizon, E = L / 2 |sum over edges theta_i
// n . normalize(v_i x v_i+1)|, v_i the corners' directions; two-sided. At most kAreaAnalyticTriangles; a larger cluster's sum is
// scaled up by the share of light the triangles read hold.
static const uint kAreaAnalyticTriangles = 16u;   // the brightest (the CPU sorts a cluster's triangles by light)

// The ReSTIR weight of an area emitter: a cheap stand-in for restirAreaAnalytic, the cluster as one emitter of its light (radiance
// x area, record float4 5) facing its triangles' mean way (float4 4: the normal, how flat it is) - E = P cosE cosR / (d^2 + A / pi):
// a flat one by |cos| at the emitter, a curved one between that and a quarter (a closed surface's mean projected share); the
// receiver's cos by the centre, widened by the radius (an emitter half under the horizon still lights it); the A / pi keeps it
// finite beside a big emitter (pi L under an endless plane). The sphere it replaced, its light a quarter of the area from the
// centre, weighted the ground under a glowing cap far from its exact light, and the final exact light divided by that weight
// left bright pools that history spread and dropped as the camera moved (user report: under Torden Incline's caps).
float3 restirAreaProxy(uint index, float3 centre, float radius, float3 world, float3 n)
{
    const uint64_t base = restirEmitters();
    const uint64_t record = base + uint64_t(vk::RawBufferLoad<float>(base + uint64_t(index) * 48u + 40u, 4) + 0.5) * 16u;
    const float4 facing = vk::RawBufferLoad<float4>(record + 64u, 4);
    const float4 light = vk::RawBufferLoad<float4>(record + 80u, 4);
    const float3 d = centre - world;
    const float length2 = max(dot(d, d), 1e-6);
    const float distance = sqrt(length2);
    const float cosReceiver = saturate((dot(n, d) + radius) / (distance + radius));
    const float cosEmitter = max(lerp(0.25, abs(dot(facing.xyz, d)) / distance, facing.w), 0.05);
    return light.rgb * (cosEmitter * cosReceiver / (length2 + light.w * 0.31830989));
}

float3 restirEdgeTerm(float3 a, float3 b)
{
    // theta / sin(theta) without acos: Heitz's fitted rational (the LTC paper's IntegrateEdgeVec), which gives it / (2 pi).

    const float x = clamp(dot(a, b), -1.0, 1.0);
    const float y = abs(x);
    const float fa = 0.8543985 + (0.4965155 + 0.0145206 * y) * y;
    const float fb = 3.4175940 + (4.1616724 + y) * y;
    const float v = fa / fb;
    const float thetaSin = x > 0.0 ? v : 0.5 * rsqrt(max(1.0 - x * x, 1e-7)) - v;
    return cross(a, b) * (thetaSin * 6.2831853);
}

float3 restirAreaAnalytic(uint index, float3 world, float3 n)
{
    const uint64_t base = restirEmitters();
    const uint64_t record = base + uint64_t(vk::RawBufferLoad<float>(base + uint64_t(index) * 48u + 40u, 4) + 0.5) * 16u;
    const float4 r0 = vk::RawBufferLoad<float4>(record, 4);
    const float4 r1 = vk::RawBufferLoad<float4>(record + 16u, 4);
    const float4 r2 = vk::RawBufferLoad<float4>(record + 32u, 4);
    const float4 info = vk::RawBufferLoad<float4>(record + 48u, 4);
    const uint64_t first = base + uint64_t(info.x + 0.5) * 16u;
    const uint count = min(uint(info.y + 0.5), kAreaAnalyticTriangles);
    float3 total = float3(0.0, 0.0, 0.0);
    float covered = 0.0;
    [loop] for (uint i = 0u; i < count; ++i)
    {
        const uint64_t t = first + uint64_t(i) * 64u;
        const float4 t0 = vk::RawBufferLoad<float4>(t, 4);
        const float4 t1 = vk::RawBufferLoad<float4>(t + 16u, 4);
        const float4 t2 = vk::RawBufferLoad<float4>(t + 32u, 4);
        const float4 t3 = vk::RawBufferLoad<float4>(t + 48u, 4);
        covered = t0.w;
        const float4 p = float4(t0.xyz, 1.0);
        const float3 c0 = float3(dot(r0, p), dot(r1, p), dot(r2, p)) - world;
        const float3 c1 = c0 + float3(dot(r0.xyz, t1.xyz), dot(r1.xyz, t1.xyz), dot(r2.xyz, t1.xyz));
        const float3 c2 = c0 + float3(dot(r0.xyz, t2.xyz), dot(r1.xyz, t2.xyz), dot(r2.xyz, t2.xyz));
        // A point on the triangle's own plane (its own surface or one in line with it) takes no light from it: a glowing leaf does not
        // light itself (it shows its glow already) and a grazing one gives none.
        const float3 tn = cross(c1 - c0, c2 - c0);
        if (abs(dot(tn, c0)) <= 0.02 * length(tn))
            continue;
        // Clip to the horizon (n . v > 0): up to four corners.
        float3 v[3] = { c0, c1, c2 };
        float h[3] = { dot(n, c0), dot(n, c1), dot(n, c2) };
        float3 q[4];
        uint m = 0u;
        [unroll] for (uint k = 0u; k < 3u; ++k)
        {
            const uint j = (k + 1u) % 3u;
            if (h[k] > 0.0)
                q[m++] = v[k];
            if ((h[k] > 0.0) != (h[j] > 0.0))
                q[m++] = v[k] + (v[j] - v[k]) * (h[k] / (h[k] - h[j]));
        }
        if (m < 3u)
            continue;
        float3 sum = float3(0.0, 0.0, 0.0);
        [unroll] for (uint e = 0u; e < 4u; ++e)
        {
            if (e < m)
            {
                const float3 a = normalize(q[e]);
                const float3 b = normalize(q[e + 1u < m ? e + 1u : 0u]);
                sum += restirEdgeTerm(a, b);
            }
        }
        total += t3.rgb * (0.5 * abs(dot(sum, n)));
    }
    if (uint(info.y + 0.5) > count && covered > 0.0)
        total *= 1.0 / covered;
    return total * info.z;
}

float restirTarget(float3 light)
{
    return dot(light, float3(0.299, 0.587, 0.114));
}

// The previous frame's emitter numbers to this frame's: after the emitter list, [172].y entries (uint, 0xFFFFFFFF = gone).
uint restirRemap(uint previous)
{
    if (previous >= uint(rayFrameData[172].y))
        return 0xFFFFFFFFu;
    const uint count = uint(rayFrameData[171].w);
    return vk::RawBufferLoad<uint>(restirEmitters() + uint64_t(count) * 48u + uint64_t(previous) * 4u, 4);
}

uint restirStoredIndex(float4 a)
{
    return uint(a.x + 0.5) + (uint(a.y + 0.5) << 11);
}

struct RestirReservoir
{
    float weightSum;
    float m;
    float target;
    uint index;
    float3 light;
};

// Merges a candidate: emitter `index` with resampling weight target x `scale` and sample count `m`.
void restirMerge(inout RestirReservoir r, uint index, float scale, float m, float3 world, float3 n, inout uint seed)
{
    const RestirEmitter e = restirLoad(index);
    // An area emitter within twice its radius is weighed by its exact light (restirAreaAnalytic): there the stand-in's centre
    // direction and A / pi term are far from it, and the final exact / stand-in ratio swung from pixel to pixel - blotches on a body
    // standing against a glowing cap (user report, Torden Incline). Farther, the stand-in (cheaper) is close.
    const float3 toEmitter = e.centre - world;
    const bool close = dot(toEmitter, toEmitter) < 4.0 * e.radius * e.radius;
    const float3 light = !restirIsArea(index) ? restirLight(e.centre, e.radius, e.power, world, n)
                       : close ? restirAreaAnalytic(index, world, n) : restirAreaProxy(index, e.centre, e.radius, world, n);
    const float target = restirTarget(light);
    const float w = target * scale;
    r.weightSum += w;
    r.m += m;
    if (w > 0.0 && restirRandom(seed) * r.weightSum < w)
    {
        r.index = index;
        r.light = light;
        r.target = target;
    }
}

// A unit normal in one half-float channel (rtaccum's spare reservoirA.w): octahedral, 32 x 64 steps, as an integer below 2048 (exact in
// a half float). Coarse (a few degrees), enough to tell that a surface turned.
float packNormal(float3 n)
{
    n /= abs(n.x) + abs(n.y) + abs(n.z);
    float2 e = n.z >= 0.0 ? n.xy : (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    e = saturate(e * 0.5 + 0.5);
    return round(e.x * 31.0) * 64.0 + round(e.y * 63.0);
}

float3 unpackNormal(float v)
{
    const float2 e = float2(floor(v / 64.0) / 31.0, fmod(v, 64.0) / 63.0) * 2.0 - 1.0;
    float3 n = float3(e, 1.0 - abs(e.x) - abs(e.y));
    if (n.z < 0.0)
        n.xy = (1.0 - abs(n.yx)) * float2(n.x >= 0.0 ? 1.0 : -1.0, n.y >= 0.0 ? 1.0 : -1.0);
    return normalize(n);
}

struct RayAccumOutput
{
    float4 light : SV_Target0;
    float4 bounce : SV_Target1;
    float4 reservoirA : SV_Target2;
    float4 reservoirB : SV_Target3;
    float4 glow : SV_Target4;
};

RayAccumOutput psAccumulate(float4 position : SV_Position)
{
    const float pass = viewport.w;              // 0 full, 1 half-size sky and bounce, 2 the sun + scaled-up sky and bounce (low quality)
    const bool halfPass = (pass > 0.5 && pass < 1.5) || pass > 3.5;
    const bool halfBounceOnly = pass > 3.5;
    const bool scaledPass = pass > 1.5 && pass < 2.5;            // sky and bounce scaled up
    const bool scaledBounce = pass > 2.5 && pass < 3.5;          // the bounce scaled up, the sky traced
    RayAccumOutput o;
    o.light = float4(0.0, 1.0, 0.0, 0.0);      // background: nothing to light, no history
    o.bounce = float4(0.0, 0.0, 0.0, halfPass ? 1.0 : 0.0);   // half pass: w the sky, open where nothing is
    o.reservoirA = float4(0.0, 0.0, 0.0, 0.0);
    o.reservoirB = float4(0.0, 0.0, 0.0, 0.0);
    o.glow = float4(0.0, 0.0, 0.0, 0.0);
    const int2 p = int2(position.xy) * (halfPass ? 2 : 1);
    const float depth = depthBuffer.Load(int3(p, 0));
    if (depth >= 1.0)
        return o;
    const float2 uv = (float2(p) + 0.5) * viewport.xy;   // viewport.xy is the full size's in every pass
    const float4 h = mul(inverseViewProjection, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, depth, 1.0));
    const float3 world = h.xyz / h.w;
    // A zero normal (effects that write none, see safeNormalize): the rays sample round straight up.
    float3 n = safeNormalize(normalBuffer.Load(int3(p, 0)).xyz);
    if (dot(n, n) == 0.0) n = float3(0.0, 1.0, 0.0);
    const float distance = length(world - cameraPosition.xyz);
    const float4 flags = rayFrameData[kRayAccumEntries + 5u];
    const float2 r = frameNoise(position.xy, flags.x);
    // Low quality: the blurred reflections and the glow lights on half the pixels a frame, a checkerboard that flips every frame.
    const uint reduction = rayReduction();
    const bool checkerSkip = reduction >= 2u && ((uint(p.x) + uint(p.y) + uint(flags.x)) & 1u) != 0u;
    const float bounceRange = reduction >= 2u ? 30.0 : reduction >= 1u ? 60.0 : kBounceRange;

    // The history at this point's place in the previous frame, if it showed the same surface there (its distance from that frame's
    // eye within 2 % + 5 cm of this point's).
    float4 history = float4(0.0, 1.0, 0.0, 0.0);
    float3 bounceHistory = float3(0.0, 0.0, 0.0);
    float bounceHistoryMoment = 0.0;   // the bounce's luminance squared, blended (rtdenoise.hlsli's variance)
    bool haveHistory = false;
    float2 historyUv = float2(0.0, 0.0);
    bool haveSkyHistory = false;    // sky and bounce: a looser test (10 % + 0.2 m) - they vary slowly, and on foliage (leaf edges, swaying)
                                    // the strict one dropped most pixels' history every frame
    const float4 previousCamera = rayFrameData[kRayAccumEntries + 4u];
    if (previousCamera.w > 0.5)
    {
        const float4x4 previousViewProjection = float4x4(rayFrameData[kRayAccumEntries], rayFrameData[kRayAccumEntries + 1u],
                                                         rayFrameData[kRayAccumEntries + 2u], rayFrameData[kRayAccumEntries + 3u]);
        const float4 c = mul(previousViewProjection, float4(world, 1.0));
        if (c.w > 0.0)
        {
            const float2 previousUv = float2(c.x / c.w * 0.5 + 0.5, 0.5 - c.y / c.w * 0.5);
            if (all(previousUv >= 0.0) && all(previousUv <= 1.0))
            {
                historyUv = previousUv;
                history = rayAccumulation.SampleLevel(rayAccumulationSampler, previousUv, 0);
                const float4 bounceSample = rayBounce.SampleLevel(rayBounceSampler, previousUv, 0);
                bounceHistory = bounceSample.rgb;
                bounceHistoryMoment = bounceSample.w;
                const float expected = length(world - previousCamera.xyz);
                haveHistory = history.w > 0.0 && abs(history.z - expected) < 0.02 * expected + 0.05;
                haveSkyHistory = history.w > 0.0 && abs(history.z - expected) < 0.1 * expected + 0.2;
            }
        }
    }

    // The sun: a point of its disc (uniform over the disc); the origin off the surface by a few centimetres plus a little with distance
    // (the position comes from the depth buffer, whose error grows with distance).
    const float4 rayCounts = rayFrameData[kRayAccumEntries + 12u];
    const uint sunRays = clamp(uint(rayCounts.x), 1u, kSunRays);
    const uint skyRays = clamp(uint(rayCounts.y), 1u, kSkyRays);
    float sun = 0.0;
    if (flags.y > 0.5 && !halfPass)
    {
        const float3 towards = normalize(lightDirection.xyz);
        const float bias = 0.02 + 0.0015 * distance;
        const float3 origin = world + (dot(n, towards) >= 0.0 ? n : -n) * bias + towards * bias;
        const float3 axisX = normalize(abs(towards.y) < 0.99 ? cross(towards, float3(0, 1, 0)) : cross(towards, float3(1, 0, 0)));
        const float3 axisY = cross(towards, axisX);
        // kSunRays rays, one in each of kSunRays equal sectors of the disc (the pixel's noise turns the pattern and places each in its
        // sector), every frame: under a canopy the light through the leaves' gaps varies from point to point of the disc, and with one
        // ray a frame the blend over frames left a ripple like heat haze.
        [loop]
        for (uint k = 0u; k < sunRays; ++k)
        {
            const float u = frac(r.x + float(k) * (1.0 / float(sunRays)));
            const float radius = sqrt(frac(r.y + float(k) * 0.618034)) * kSunAngularRadius, angle = u * 6.2831853;
            const float3 direction = normalize(towards + (axisX * cos(angle) + axisY * sin(angle)) * radius);
            // The sun map's depth bias (lighting.hlsli sunShadow: clamp(0.02 x camera view depth, 0.065, 3) - the distance from the eye here,
            // a little more off the view's axis): blockers that close in front of the receiver do not count, as in the game. Swaying
            // foliage and grass are drawn moved by their vertex shader but stand still in the ray scene, so without it each blade and leaf
            // shadowed itself on and off as it swayed (boiling grass and canopies).
            sun += rayOccluded(origin, direction, clamp(0.02 * distance, 0.065, 3.0), 4000.0, false) * (1.0 / float(sunRays));
        }
    }

    // The sky and the bounce: kSkyRays cosine-weighted directions over the normal's hemisphere (other numbers than the sun's: r swapped,
    // then stepped by the golden ratio), every pixel every frame. The first also finds the bounce surface; the others only test for
    // blockers. With one ray on alternate pixels the sky under a canopy (about two thirds blocked) rippled by a few levels from frame to
    // frame even blended over 16 frames.
    float sky = 1.0;
    float3 bounce = float3(0.0, 0.0, 0.0);
    if ((flags.z > 0.5 || flags.w > 0.5) && scaledPass)
    {
        // Low quality: the half-size pass's result, scaled up (bilinear: across an edge it mixes both sides' values - the low look).
        const float4 scaled = rayExtra2.SampleLevel(rayExtra2Sampler, uv, 0);
        sky = scaled.w;
        bounce = scaled.rgb;
    }
    else if (flags.z > 0.5 || flags.w > 0.5)
    {
        const float3 tangent = normalize(abs(n.y) < 0.99 ? cross(n, float3(0, 1, 0)) : cross(n, float3(1, 0, 0)));
        const float3 bitangent = cross(n, tangent);
        const float bias = 0.02 + 0.0015 * distance;
        const float3 origin = world + n * bias;
        float open = 0.0;
        [loop]
        for (uint k = 0u; k < (halfBounceOnly ? 1u : skyRays); ++k)
        {
            const float ry = frac(r.y + float(k) * 0.618034), rx = frac(r.x + float(k) * 0.754878);
            const float radius = sqrt(ry), angle = rx * 6.2831853;
            const float3 direction = normalize(tangent * (radius * cos(angle)) + bitangent * (radius * sin(angle)) + n * sqrt(max(1.0 - ry, 0.0)));
            if (k == 0u && flags.w > 0.5 && !scaledBounce)
            {
                // Out to kBounceRange, so a lava lake or a lit window lights a cavern's ceiling or a street far off (only hits within
                // kSkyRange block the sky).
                const RayHit hit = rayTraceNearest(origin, direction, bounceRange);
                open += hit.hit && hit.t <= kSkyRange ? 0.0 : 1.0;
                // Emitted light: lava x 8 (the screen shows it at about 1, far dimmer than a light source against a dark scene; at 1 it
                // lit next to nothing). OpenRasa deviation: in the game glowing surfaces light nothing, placed lights stand in for them.
                // Glow maps and additive glow pieces add nothing here: they light only as the glow lights (/rt_glow, rtglow.hlsli), so
                // /rt_glow off means glow lights nothing (user, 2026-12-16 - the bounce used to carry them at x 8 with /rt_glow off,
                // the same skylight-like fill under Torden Incline's raintree canopies).
                const float emissive = rayFrameData[36].z;
                if (hit.hit)
                {
                    rayLocalShadowRays = false;  // placed lights unshadowed at the bounce (one shadow ray each would be too many)
                    rayEmissiveScale = emissive;
                    rayGlowEmissionScale = 0.0;
                    bounce = rayShadeHit(hit, direction, hit.t * rayFrameData[0].z);
                    rayEmissiveScale = 1.0;
                    rayGlowEmissionScale = 1.0;
                    rayLocalShadowRays = true;
                    // More bounces without more rays: where the hit was on screen last frame (and that frame saw the same surface there),
                    // its own gathered bounce light lights it again - each frame adds one more bounce. Albedo held under 0.9 so the loop
                    // loses energy every round (texture x vertex colour x 2 reaches 2).
                    if (rayFrameData[36].w > 0.5 && previousCamera.w > 0.5 && any(rayLastAlbedo > 0.0))
                    {
                        const float3 hitWorld = origin + direction * hit.t;
                        const float4x4 previousViewProjection = float4x4(rayFrameData[kRayAccumEntries], rayFrameData[kRayAccumEntries + 1u],
                                                                         rayFrameData[kRayAccumEntries + 2u], rayFrameData[kRayAccumEntries + 3u]);
                        const float4 hc = mul(previousViewProjection, float4(hitWorld, 1.0));
                        if (hc.w > 0.0)
                        {
                            const float2 hitUv = float2(hc.x / hc.w * 0.5 + 0.5, 0.5 - hc.y / hc.w * 0.5);
                            if (all(hitUv >= 0.0) && all(hitUv <= 1.0))
                            {
                                const float4 hitHistory = rayAccumulation.SampleLevel(rayAccumulationSampler, hitUv, 0);
                                const float expected = length(hitWorld - previousCamera.xyz);
                                if (hitHistory.w > 0.0 && abs(hitHistory.z - expected) < 0.1 * expected + 0.2)
                                    bounce += min(rayLastAlbedo, 0.9) * rayBounce.SampleLevel(rayBounceSampler, hitUv, 0).rgb;
                            }
                        }
                    }
                }
            }
            else
                open += 1.0 - rayOccluded(origin, direction, 0.0, kSkyRange, false);
        }
        sky = open * (1.0 / float(halfBounceOnly ? 1u : skyRays));
        if (scaledBounce)
            bounce = rayExtra2.SampleLevel(rayExtra2Sampler, uv, 0).rgb;
    }

    // /dl_showglowlight with ReSTIR: the glow alone in the bounced light, blended and filtered as the scene gets it.
    if (rayFrameData[172].x > 0.5 && abs(rayFrameData[36].y - 1.0) < 0.5)
        bounce = float3(0.0, 0.0, 0.0);

    // ReSTIR glow lights (see restirLight).
    if (rayFrameData[172].x > 0.5 && !halfPass && checkerSkip && haveSkyHistory)
    {
        // Low quality, this frame's other half: last frame's kept emitter carried on (renumbered, its weight kept), no glow here - the
        // traced half counts twice instead (below). Blended over the bounce's frames and filtered, the average is the same.
        const uint count = min(uint(rayFrameData[171].w), 8192u);
        const float4 a = rayExtra0.SampleLevel(rayExtra0Sampler, historyUv, 0);
        const uint index = restirRemap(restirStoredIndex(a));
        o.reservoirA = float4(float(index & 2047u), float((index >> 11) & 2047u), a.z > 0.0 && index < count ? a.z : 0.0, 0.0);
        o.glow = float4(0.0, 0.0, 0.0, 1.0);
    }
    else if (rayFrameData[172].x > 0.5 && !halfPass)
    {
        const uint count = min(uint(rayFrameData[171].w), 8192u);
        uint seed = restirHash(uint(p.x) * 1973u + uint(p.y) * 9277u + uint(flags.x) * 26699u);
        RestirReservoir r;
        r.weightSum = 0.0;
        r.m = 0.0;
        r.target = 0.0;
        r.index = 0xFFFFFFFFu;
        r.light = float3(0.0, 0.0, 0.0);
        // Candidates and shadow rays: more where this surface has little history (blended over few frames) - thin swaying strands
        // (Torden Incline's tendrils under the glowing caps, user report) lose theirs every frame and are too narrow for the spatial
        // filter to find neighbours, so one pick and one ray showed as shimmer there.
        const float historyFrames = haveSkyHistory ? history.w : 0.0;
        const uint boost = historyFrames < 1.0 ? 4u : historyFrames < 2.0 ? 2u : 1u;
        const uint candidates = kRestirCandidates * boost;
        [loop] for (uint k = 0u; k < candidates && count > 0u; ++k)
        {
            const uint index = restirSearch(restirRandom(seed), count);
            const RestirEmitter e = restirLoad(index);
            restirMerge(r, index, e.pdf > 0.0 ? 1.0 / e.pdf : 0.0, 1.0, world, n, seed);
        }
        // Last frame's reservoir at this surface (the same test as the sky's history): its emitter by last frame's number, through the
        // CPU's table to this frame's (an emitter gone since - an effect that ended, a projectile that hit - is dropped), re-weighted.
        // Its sample count: kRestirCandidates a frame over the frames this surface has had history, capped (not stored).
        if (haveSkyHistory)
        {
            const float4 a = rayExtra0.SampleLevel(rayExtra0Sampler, historyUv, 0);
            const float previousM = min(history.w * float(kRestirCandidates), kRestirMaxM);
            const uint index = restirRemap(restirStoredIndex(a));
            if (a.z > 0.0 && previousM > 0.0 && index < count)
                restirMerge(r, index, a.z * previousM, previousM, world, n, seed);
            else
                r.m += previousM;
        }
        // Neighbours: kRestirNeighbours pixels within kRestirRadius of this point's place in the previous frame - a light one pixel found
        // is tried by its neighbours - but only those on this surface's plane (within 5 % of the distance + 10 cm; their points rebuilt
        // from the history's distance and the previous inverse view-projection, [173 .. 176]), read as whole pixels. Biased (merged
        // without re-testing their visibility here; the kept one's shadow ray tests it), as usual for this shortcut.
        if (previousCamera.w > 0.5 && haveSkyHistory)
        {
            const float4x4 inversePrevious = float4x4(rayFrameData[kRayAccumEntries + 8u], rayFrameData[kRayAccumEntries + 9u],
                                                      rayFrameData[kRayAccumEntries + 10u], rayFrameData[kRayAccumEntries + 11u]);
            const float2 texel = viewport.xy;
            [loop] for (uint s = 0u; s < kRestirNeighbours; ++s)
            {
                const float angle = restirRandom(seed) * 6.2831853;
                const float radius = sqrt(restirRandom(seed)) * kRestirRadius + 1.0;
                const int2 q = int2(floor((historyUv + float2(cos(angle), sin(angle)) * radius * texel) / texel));
                if (any(q < 0) || any(float2(q) >= 1.0 / texel))
                    continue;
                const float2 uv = (float2(q) + 0.5) * texel;
                const float4 h = rayAccumulation.Load(int3(q, 0));
                if (h.w <= 0.0)
                    continue;
                const float4 nearPoint = mul(inversePrevious, float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0));
                const float3 rayDirection = normalize(nearPoint.xyz / nearPoint.w - previousCamera.xyz);
                const float3 neighbourWorld = previousCamera.xyz + rayDirection * h.z;
                if (abs(dot(n, neighbourWorld - world)) > 0.05 * distance + 0.1)
                    continue;
                const float4 a = rayExtra0.Load(int3(q, 0));
                const uint index = restirRemap(restirStoredIndex(a));
                const float neighbourM = min(h.w * float(kRestirCandidates), kRestirMaxM);
                if (a.z > 0.0 && index < count)
                    restirMerge(r, index, a.z * neighbourM, neighbourM, world, n, seed);
                else
                    r.m += neighbourM;
            }
        }
        const float W = r.target > 0.0 ? r.weightSum / (r.m * r.target) : 0.0;
        float3 glow = float3(0.0, 0.0, 0.0);
        float visible = 0.0;
        if (W > 0.0 && r.index < count)
        {
            // Shadow rays to points of the kept emitter (half its radius from the centre, turned per ray); a ray stops at its sphere
            // (what is inside is the emitter).
            const uint shadowRays = historyFrames < 1.0 ? 8u : historyFrames < 2.0 ? 4u : historyFrames < 4.0 ? 2u : 1u;
            const RestirEmitter e = restirLoad(r.index);
            if (restirIsArea(r.index))
            {
                // An area light: its exact unshadowed light (restirAreaAnalytic) x the shadow rays' mean visibility - the ratio
                // estimator. Each ray goes to one of two points of its glowing triangles (restirAreaSample), picked by its share
                // of their light, and stops just short of it (the leaf it is on does not hide it; other leaves do).
                const uint kAimPoints = 2u;
                const float3 areaLight = restirAreaAnalytic(r.index, world, n);
                const float bias = 0.02 + 0.0015 * distance;
                if (any(areaLight > 0.0))
                {
                    [loop] for (uint s = 0u; s < shadowRays; ++s)
                    {
                        float3 areaTarget = world;
                        float pickedSum = 0.0;
                        [loop] for (uint k = 0u; k < kAimPoints; ++k)
                        {
                            float3 pointTarget, pointNormal;
                            const float weight = restirTarget(restirAreaSample(r.index, world, n, seed, pointTarget, pointNormal));
                            pickedSum += weight;
                            if (weight > 0.0 && restirRandom(seed) * pickedSum < weight)
                                areaTarget = pointTarget;
                        }
                        const float3 toArea = areaTarget - world;
                        const float areaLength = length(toArea);
                        // A point closer than the ray's start: touching the emitter, seen (as the sphere's inside) - not dropped,
                        // which made near points come and go with the camera's distance (the bias grows with it).
                        visible += areaLength <= bias + 0.02 ? 1.0
                                 : 1.0 - rayOccluded(world + n * bias, toArea / areaLength, 0.0, areaLength - 0.02, false);
                    }
                    visible /= float(shadowRays);
                }
                // The reservoir's weight is for its stand-in's light (restirAreaProxy); the exact light replaces it.
                glow = r.target > 0.0 ? areaLight * W * visible : float3(0.0, 0.0, 0.0);
                if (reduction >= 2u && haveSkyHistory)
                    glow *= 2.0;
            }
            else
            {
            const float3 toCentre = e.centre - world;
            const float3 axisX = normalize(abs(toCentre.y) < 0.99 * length(toCentre) ? cross(toCentre, float3(0, 1, 0)) : cross(toCentre, float3(1, 0, 0)));
            const float3 axisY = normalize(cross(toCentre, axisX));
            const float bias = 0.02 + 0.0015 * distance;
            [loop] for (uint s = 0u; s < shadowRays; ++s)
            {
                const float angle = restirRandom(seed) * 6.2831853;
                const float3 target = e.centre + (axisX * cos(angle) + axisY * sin(angle)) * (0.5 * e.radius * sqrt(restirRandom(seed)));
                const float3 toTarget = target - world;
                const float length_ = length(toTarget);
                visible += length_ <= e.radius ? 1.0
                         : 1.0 - rayOccluded(world + n * bias, toTarget / length_, 0.0, length_ - e.radius, false);
            }
            visible /= float(shadowRays);
            glow = r.light * W * visible;
            if (reduction >= 2u && haveSkyHistory)
                glow *= 2.0;                        // low quality: for the pixels of the half not traced this frame
            }
        }
        // The kept emitter's number in this frame's list (two 11-bit halves: the target is half floats, exact to 2048) and W.
        o.reservoirA = float4(float(r.index & 2047u), float((r.index >> 11) & 2047u), r.index < count ? W : 0.0, 0.0);
        o.reservoirB = float4(0.0, 0.0, 0.0, 0.0);
        o.glow = float4(glow, 1.0);
        // Into the bounced light, which the composite scales by the albedo as it does the glow light: blended over the bounce's frames
        // and smoothed by its spatial filter (rtfilter.hlsli) - one ray a pixel to one emitter is sparse (most pixels 0, a few bright),
        // which a single frame's 5 x 5 filter could not even out. A moving emitter's light trails by up to the bounce's history.
        bounce += glow;
    }

    // Blurred reflections ([172].w): the cone's rays with this frame's numbers, blended over kReflectFrames frames on the same surface
    // (the sun's strict history test) into target 3 (rgb the reflected radiance, w frames; 0 = none here); the composite filters it
    // (rtfilter.hlsli rayFilteredReflection) and takes it in place of its own two rays.
    if (rayFrameData[kRayAccumEntries + 7u].w > 0.5 && !halfPass)
    {
        const float4 gb = glowBuffer.Load(int3(p, 0));
        if (gb.w >= 0.5)
        {
            const RayReflectSetup s = rayReflectSetup(world, n, saturate(gb.w - 1.0), albedoBuffer.Load(int3(p, 0)).w,
                                                      normalBuffer.Load(int3(p, 0)).w, false, false);
            if (s.active && s.spread >= 0.02)
            {
                // The same surface, facing the same way: an animated body's limb moves a few centimetres from frame to frame and
                // passes the distance test, so its reflection trailed; there the stored normal has turned.
                float4 previous = float4(0.0, 0.0, 0.0, 0.0);
                if (haveHistory)
                {
                    const int3 q = int3(int2(historyUv / viewport.xy), 0);
                    previous = rayExtra1.Load(q);
                    if (dot(unpackNormal(rayExtra0.Load(q).w), n) <= 0.97)
                        previous.w = 0.0;
                }
                float3 radiance;
                float frames = 1.0;
                if (checkerSkip && previous.w > 0.0)
                {
                    radiance = previous.rgb;        // low quality, the half not traced this frame: last frame's, as it was
                    frames = previous.w;
                }
                else
                {
                    radiance = rayBlurredRadiance(s, r.x, r.y);
                    if (previous.w > 0.0)
                    {
                        frames = min(previous.w + 1.0, kReflectFrames);
                        radiance = lerp(previous.rgb, radiance, 1.0 / frames);
                    }
                }
                o.reservoirB = float4(radiance, frames);
                o.reservoirA.w = packNormal(n);
            }
        }
    }

    o.light = float4(sun, sky, distance, 1.0);
    // w: the luminance squared, blended as the light is - with it rtdenoise.hlsli knows each pixel's variance (not in the half pass,
    // whose w is the sky).
    const float bounceLuminance = dot(bounce, float3(0.299, 0.587, 0.114));
    o.bounce = float4(bounce, bounceLuminance * bounceLuminance);
    if (haveSkyHistory)
    {
        // The frame count follows the sky's history; the sun takes its own only where its strict test passed.
        const float frames = min(history.w + 1.0, kMaxFrames);
        if (haveHistory)
            o.light.x = lerp(history.x, o.light.x, 1.0 / min(frames, kSunFrames));
        o.light.w = frames;
        o.light.y = lerp(history.y, o.light.y, 1.0 / (scaledPass ? min(frames, kScaledFrames) : frames));
        const float bounceBlend = 1.0 / (scaledPass || scaledBounce ? min(frames, kScaledFrames) : frames);
        o.bounce.rgb = lerp(bounceHistory, bounce, bounceBlend);
        o.bounce.w = lerp(bounceHistoryMoment, o.bounce.w, bounceBlend);
    }
    if (halfPass)
        o.bounce.w = o.light.y;
    return o;
}
